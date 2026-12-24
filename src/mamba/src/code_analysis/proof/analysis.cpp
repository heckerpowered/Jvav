#include <code_analysis/binding/allocation.h>
#include "discovery.h"
#include "induction.h"
#include "model.h"

#include <messages.h>

#include <algorithm>

namespace mamba::proof {
    namespace {
        using enum token_kind;

        bool numerical(const comparison_contract& test) {
            return test.postcondition && !test.guard && !test.when_result_true &&
                   std::holds_alternative<result_operand>(test.left) &&
                   std::holds_alternative<decimal_bound>(test.right);
        }

        // Use the bound expression only to choose inexpensive proof goals.
        // All proposed equalities still have to hold on the full domain.
        const binary_expression* expression_body(const function& fn) {
            const auto& tree = fn.file.syntax.tree;
            if (!fn.syntax.body()) return nullptr;
            const auto* body = std::get_if<block_statement>(&tree[*fn.syntax.body()].value);
            if (!body || body->statements.size() != 1) return nullptr;
            const auto* exit = std::get_if<return_statement>(&tree[body->statements.front()].value);
            if (!exit || !exit->expression) return nullptr;
            auto node = *exit->expression;
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
            return std::get_if<binary_expression>(&tree[node].value);
        }

        bool positive_quotient(const function& fn) {
            if (fn.arity() != 1 || fn.type(0) != fn.signature.return_type || !is_integer(fn.type(0))) return false;
            const auto* expr = expression_body(fn);
            if (!expr || expr->operation != slash || fn.file.symbol_for(expr->left) != fn.signature.parameters[0] ||
                !std::holds_alternative<name_expression>(fn.file.syntax.tree[expr->left].value) ||
                !fn.is_literal(expr->right)) return false;
            const auto* right = fn.file.expression_for(expr->right);
            if (!right) return false;
            const auto value = right->converted_constant();
            if (const auto* n = std::get_if<std::int32_t>(&value)) return *n > 1;
            const auto* n = std::get_if<sized_integer>(&value);
            return n && !n->decimal.starts_with('-') && n->low_bits() > 1;
        }

        constexpr std::size_t max_relation_parameters = 4;

        // Compare mathematical values after each operation has taken place
        // at its actual width. One extra sign bit covers unsigned 64-bit inputs.
        std::optional<comparison_contract> parameter_relation(integers& math, bit domain, const word& result, const word& input, std::size_t index) {
            const auto value = result.cast(65, true);
            const auto arg = input.cast(65, true);
            const bool can_be_less = math.both(domain, math.compare(less, value, arg));
            const bool can_be_greater = math.both(domain, math.compare(greater, value, arg));
            if (can_be_less && can_be_greater) return {};
            const auto op = can_be_less ? less_equals : can_be_greater ? greater_equals : double_equals;
            return comparison_contract{ true, result_operand{}, op, index };
        }

        struct result_facts {
            integers& math;
            const function& fn;
            const arguments& inputs;
            bit domain;
            const word& result;
            report& output;
            std::optional<std::uint64_t> endpoint_distance{};

            bool always(bit property) const { return !math.both(domain, invert(property)); }

            void add(std::string relation) {
                auto already_known = [&](const comparison_contract& test) {
                    return test.postcondition && describe_condition(fn.context, fn.id, test) == relation;
                };
                if (std::ranges::any_of(fn.syntax.contracts.conditions, already_known) ||
                    std::ranges::any_of(fn.signature.inferred.conditions, already_known) ||
                    std::ranges::contains(output.ensures, relation)) return;
                output.ensures.push_back(std::move(relation));
            }

            void bounds() {
                const auto low = math.extremum(domain, result, false);
                const auto high = math.extremum(domain, result, true);
                // Unsigned subtraction also gives the exact distance across
                // zero, up to and including the full 64-bit interval.
                auto bits = [](decimal_bound n) { return n.negative ? 0 - n.magnitude : n.magnitude; };
                endpoint_distance = bits(high) - bits(low);
                const auto sign = result.signed_type;
                const auto width = result.width();
                const auto min = sign ? decimal_bound{ std::uint64_t{1} << (width - 1), true } : decimal_bound{};
                const auto max = sign ? min.magnitude - 1 : ~std::uint64_t{} >> (64 - width);
                std::erase_if(output.conditions, [](const auto& clause) {
                    return numerical(clause) && clause.operation != bang_equals;
                });
                auto append = [&](token_kind op, decimal_bound limit) {
                    comparison_contract clause{ true, result_operand{}, op, limit };
                    if (!std::ranges::contains(fn.syntax.contracts.conditions, clause))
                        output.conditions.push_back(clause);
                };
                if (low == high) append(double_equals, low);
                else {
                    if (low != min) append(greater_equals, low);
                    if (high != decimal_bound{ max, false }) append(less_equals, high);
                }
            }

            void relations() {
                if (!is_integer(fn.signature.return_type)) return;
                const auto* formula = expression_body(fn);
                if (inputs.size() > max_relation_parameters) return;
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                    if (!is_integer(fn.type(i))) continue;
                    if (const auto relation = parameter_relation(math, domain, result, inputs[i], i)) {
                        add(describe_condition(fn.context, fn.id, *relation));
                        if (relation->operation == double_equals) continue;
                    }
                    if (inputs.size() != 2 || !is_integer(fn.type(1 - i)) || !formula) continue;
                    // Two unsigned 64-bit addends need 65 value bits and a separate sign.
                    const auto value = result.cast(66, true);
                    const auto arg = inputs[i].cast(66, true);
                    const auto& name = fn.parameter(i).name;
                    const auto other = inputs[1 - i].cast(66, true);
                    const auto& other_name = fn.parameter(1 - i).name;
                    if (formula->operation == minus && fn.file.symbol_for(formula->right) == fn.signature.parameters[i] &&
                        always(math.same(math.binary(plus, value, arg).value, other)))
                        add("result + " + name + " == " + other_name);
                    if (i == 0 && formula->operation == plus && always(math.same(math.binary(plus, arg, other).value, value)))
                        add("result == " + name + " + " + other_name);
                }
            }

            // Partition the admitted domain by the result. Never publish a
            // partial enumeration. Four values can induce at most seven
            // distinct nonconstant bit predicates up to complementation.
            void alternatives(const std::vector<predicate>& tests, detail_level level) {
                std::vector<bit> functions;
                for (const auto digit : result.digits) {
                    const bit positive = digit & ~bit{1};
                    if (positive && !std::ranges::contains(functions, positive)) functions.push_back(positive);
                    if (functions.size() > 7) return;
                }
                std::vector<bit> groups{ domain };
                for (auto i = result.width(); i > 0; --i) {
                    const auto high = result.digits[i - 1] ^ (i == result.width() && result.signed_type);
                    std::vector<bit> next;
                    for (bit part : groups) {
                        if (bit low = math.both(part, invert(high))) next.push_back(low);
                        if (bit upper = math.both(part, high)) next.push_back(upper);
                        if (next.size() > 4) return;
                    }
                    groups = std::move(next);
                }
                if (groups.size() == 1) {
                    if (fn.signature.return_type == type_symbol::boolean)
                        add("result == " + display(result, math.witness(domain), fn.signature.return_type));
                    return;
                }
                const bool boolean = fn.signature.return_type == type_symbol::boolean;
                auto value_of = [&](bit group) { return result.show(math.witness(group)); };
                std::string equivalence;
                for (const auto& test : tests) {
                    const auto selected = math.both(domain, test.value);
                    if (!std::ranges::contains(groups, selected)) continue;
                    if (boolean) {
                        const auto value = selected == groups.back() ? "result" : "!result";
                        add(std::string(value) + " == (" + test.text + ")");
                        return;
                    }
                    // The predicate selects exactly one complete result group.
                    // Only a two-way partition makes the other value unique.
                    if (level == detail_level::hover && groups.size() == 2) {
                        const auto other = selected == groups.front() ? groups.back() : groups.front();
                        std::erase_if(output.conditions, numerical);
                        add("result == (" + test.text + " ? " + value_of(selected) + " : " + value_of(other) + ")");
                        return;
                    }
                    equivalence = "(result == " + value_of(selected) + ") == (" + test.text + ")";
                    break;
                }
                if (!boolean && endpoint_distance != groups.size() - 1) {
                    // A contiguous set already has a shorter exact interval.
                    std::string choices;
                    for (bit part : groups) {
                        if (!choices.empty()) choices += " || ";
                        choices += "result == " + value_of(part);
                    }
                    std::erase_if(output.conditions, numerical);
                    add(std::move(choices));
                }
                if (!equivalence.empty()) add(std::move(equivalence));
            }
        };

        void record_wrap(const function& fn, const arguments& inputs, const wrap& step, const diagram::model& model, report& output) {
            const auto& language = fn.language();
            const auto args = format_arguments(inputs_for(fn, inputs, model));
            output.observations.push_back(language(msg::proof_overflow_example, fn.name(), args, language(msg::proof_wrap, step.describe(model), step.result.show(model))));
        }

        void polynomial_properties(const function& fn, polynomial_result result, report& output) {
            output.properties.emplace_back(fn.language()(msg::proof_defined));
            if (result == polynomial_result::exact) {
                output.properties.emplace_back(fn.language()(msg::proof_no_wrap));
                return;
            }
            // Interval overestimation is possible. Show only an actual wrap
            // reached by replaying the original operations on admitted inputs.
            for (const auto& inputs : boundary_inputs(fn)) {
                integers math(30000);
                execution query(math, fn);
                if (!query.domain(fn, inputs)) continue;
                query.run(inputs, 1);
                if (query.wraps.empty()) continue;
                record_wrap(fn, inputs, query.wraps.front(), math.witness(1), output);
                break;
            }
        }

        void algebra(integers& math, const function& fn, const arguments& inputs, bit domain, const word& result, detail_level level, report& output) {
            if (!result.width() || !fn.effect_free()) return;
            if (inputs.size() == 1 && is_integer(fn.type(0)) && is_integer(fn.signature.return_type)) {
                // Truncation toward zero preserves order for a positive
                // constant divisor, including at the signed minimum.
                if (positive_quotient(fn)) {
                    output.properties.emplace_back(fn.language()(msg::proof_nondecreasing));
                    return;
                }
                if (level == detail_level::full && fn.type(0) == fn.signature.return_type) {
                    execution second(math, fn);
                    if (!math.both(domain, invert(second.domain(fn, { result })))) {
                        const auto twice = second.run({ result }, domain);
                        if (!math.both(domain, invert(math.same(result, twice))))
                            output.properties.emplace_back(fn.language()(msg::proof_idempotent));
                    }
                }
            }
            discover(math, fn, inputs, domain, result, level, output);
        }
    }

    std::vector<comparison_contract> result_relations(const compilation_context& context, symbol_id id) {
        const function fn(context, id);
        const auto type = fn.signature.return_type;
        if (!is_integer(type) || integer_width(type) > 64 || !fn.arity() || fn.arity() > max_relation_parameters || !fn.effect_free()) return {};
        const auto* scalar = fn.scalar(context[id]);
        if (scalar && scalar->distinct()) return {};
        // Spend a symbolic execution during binding only for constrained
        // integer domains. Unrestricted functions still use flow inference.
        if (!scalar && !fn.syntax.contracts.constrains_inputs() &&
            std::ranges::none_of(fn.signature.parameters, [&](symbol_id param) { return context[param].scalar.has_value(); })) return {};
        if (!fn.well_formed()) return {};
        std::vector<comparison_contract> proved;
        try {
            integers math(60000);
            execution query(math, fn);
            const auto inputs = query.parameters();
            const auto domain = query.domain(fn, inputs, false);
            if (!domain) return {};
            const auto result = query.run(inputs, domain);
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                if (!is_integer(fn.type(i))) continue;
                if (auto relation = parameter_relation(math, domain, result, inputs[i], i))
                    proved.push_back(*relation);
            }
        } catch (incomplete) {
            // Keep only comparisons completed over every admitted input.
        }
        return proved;
    }

    report analyze(const compilation_context& context, symbol_id id, detail_level level) {
        report output;
        const auto& language = context.files.at(id.file_index).syntax.language;
        try {
            const function fn(context, id);
            output.conditions = fn.signature.inferred.conditions;
            if (!fn.well_formed()) throw incomplete::invalid;
            if (!fn.syntax.external() && fn.syntax.body() && fn.file.flow_for(fn.signature.declaration))
                output.complexity = analyze_complexity(fn, level);
            for (auto& effect : detail::describe_allocations(context, id)) output.properties.push_back(std::move(effect));
            if (describe_state(fn, output)) return output;
            if (induction(context, id, output)) {
                if (!output.ensures.empty()) {
                    std::erase_if(output.conditions, [](const auto& clause) {
                        return numerical(clause) && clause.operation == less_equals;
                    });
                }
                return output;
            }
            auto polynomial = polynomial_result::unavailable;
            const bool unrestricted = fn.unrestricted_integer_parameters();
            if (unrestricted) polynomial = infer_polynomial(fn, output);
            const bool bounded_pair = fn.arity() == 2 && (fn.parameter(0).scalar || fn.parameter(1).scalar);
            integers math(level == detail_level::full ? 150000 : bounded_pair ? 70000 : 30000);
            execution query(math, fn);
            arguments inputs;
            bit domain;
            word result;
            try {
                inputs = query.parameters();
                domain = query.domain(fn, inputs);
                if (!domain) {
                    output.complexity.reset();
                    output.limitation = language(msg::proof_empty);
                    return output;
                }
                if (!unrestricted) polynomial = infer_polynomial(fn, output);
                if (polynomial != polynomial_result::unavailable && level == detail_level::hover) return output;
                result = query.run(inputs, domain);
            } catch (incomplete cause) {
                if (cause != incomplete::budget || polynomial == polynomial_result::unavailable) throw;
                polynomial_properties(fn, polynomial, output);
                return output;
            }
            output.properties.emplace_back(language(msg::proof_defined));
            if (query.has_arithmetic && !query.may_wrap) output.properties.emplace_back(language(msg::proof_no_wrap));
            if (!query.wraps.empty()) record_wrap(fn, inputs, query.wraps.front(), math.witness(query.wraps.front().predicate), output);
            if (result.width()) {
                result_facts facts{ math, fn, inputs, domain, result, output };
                if (is_integer(fn.signature.return_type) && !positive_quotient(fn)) facts.bounds();
                facts.alternatives(query.predicates, level);
                facts.relations();
            }
            algebra(math, fn, inputs, domain, result, level, output);
        } catch (incomplete cause) {
            if (cause == incomplete::invalid || cause == incomplete::partial) output.complexity.reset();
            output.limitation = cause == incomplete::budget && !output.properties.empty()
                ? language(msg::proof_extra_limit) : limitation(language, cause);
        }
        return output;
    }
} // namespace mamba::proof
