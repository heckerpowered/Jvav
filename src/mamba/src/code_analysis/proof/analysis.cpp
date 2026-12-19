#include "model.h"

#include <messages.h>

#include <algorithm>

namespace mamba::proof {
    namespace {
        using enum token_kind;

        struct result_facts {
            integers& math;
            const function& fn;
            const arguments& inputs;
            bit domain;
            const word& result;
            report& output;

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

            void relations() {
                if (!is_integer(fn.signature.return_type)) return;
                if (result.signed_type && always(invert(result.sign()))) add("result >= 0");
                if (inputs.size() > 4) return;
                // Compare in a widened mathematical domain. Two unsigned
                // 64-bit addends need 65 value bits and a separate sign.
                const auto value = result.cast(66, true);
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                    if (!is_integer(fn.type(i))) continue;
                    const auto arg = inputs[i].cast(66, true);
                    const auto& name = fn.parameter(i).name;
                    if (always(math.same(value, arg))) {
                        add("result == " + name);
                        continue;
                    }
                    if (always(math.compare(greater_equals, value, arg))) add("result >= " + name);
                    if (always(math.compare(less_equals, value, arg))) add("result <= " + name);
                    if (inputs.size() != 2 || !is_integer(fn.type(1 - i))) continue;
                    const auto other = inputs[1 - i].cast(66, true);
                    const auto& other_name = fn.parameter(1 - i).name;
                    if (always(math.same(math.binary(plus, value, arg).value, other)))
                        add("result + " + name + " == " + other_name);
                    if (i == 0 && always(math.same(math.binary(plus, arg, other).value, value)))
                        add("result == " + name + " + " + other_name);
                }
            }

            // Partition the admitted domain by the result. Never publish a
            // partial enumeration. Four values can induce at most seven
            // distinct nonconstant bit predicates up to complementation.
            void alternatives(const std::vector<predicate>& tests) {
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
                    add("result == " + display(result, math.witness(domain), fn.signature.return_type));
                    return;
                }
                const bool boolean = fn.signature.return_type == type_symbol::boolean;
                if (!boolean) {
                    std::string choices;
                    for (bit part : groups) {
                        if (!choices.empty()) choices += " || ";
                        choices += "result == " + result.show(math.witness(part));
                    }
                    add(std::move(choices));
                }
                for (const auto& test : tests) {
                    const auto selected = math.both(domain, test.value);
                    for (auto part : groups) {
                        if (part != selected) continue;
                        if (boolean) {
                            const auto value = part == groups.back() ? "result" : "!result";
                            add(std::string(value) + " == (" + test.text + ")");
                        } else {
                            add("(result == " + result.show(math.witness(part)) + ") == (" + test.text + ")");
                        }
                        return;
                    }
                }
            }
        };

        void monotonicity(const function& fn, report& output) {
            integers math(150000);
            execution a(math, fn), b(math, fn);
            const auto x = a.parameters(2, 0), y = b.parameters(2, 1);
            const auto dx = a.domain(fn, x), dy = b.domain(fn, y);
            const auto increasing = math.both(math.both(dx, dy), math.compare(less, x.front(), y.front()));
            if (!increasing) return;
            const auto first = a.run(x, dx);
            const auto second = b.run(y, dy);
            if (!math.both(increasing, math.compare(greater, first, second)))
                output.properties.emplace_back(fn.language()(msg::proof_nondecreasing));
            else if (!math.both(increasing, math.compare(less, first, second)))
                output.properties.emplace_back(fn.language()(msg::proof_nonincreasing));
        }

        void associative(const function& fn, report& output) {
            integers math(150000);
            execution query(math, fn);
            const auto pair = query.parameters(2, 0);
            const auto z = query.parameters(2, 1).front();
            if (query.domain(fn, pair) != 1) return;
            const auto xy = query.run(pair, 1);
            const auto yz = query.run({ pair[1], z }, 1);
            const auto left = query.run({ xy, z }, 1);
            const auto right = query.run({ pair[0], yz }, 1);
            if (math.same(left, right)) output.properties.emplace_back(fn.language()(msg::proof_associative));
        }

        void algebra(integers& math, const function& fn, const arguments& inputs, bit domain, const word& result, report& output) {
            if (!result.width() || !fn.effect_free()) return;
            if (inputs.size() == 1 && is_integer(fn.type(0)) && is_integer(fn.signature.return_type)) {
                if (fn.type(0) == fn.signature.return_type) {
                    execution second(math, fn);
                    if (!math.both(domain, invert(second.domain(fn, { result })))) {
                        const auto twice = second.run({ result }, domain);
                        if (!math.both(domain, invert(math.same(result, twice))))
                            output.properties.emplace_back(fn.language()(msg::proof_idempotent));
                    }
                }
                monotonicity(fn, output);
            }
            if (inputs.size() == 2 && fn.type(0) == fn.type(1)) {
                const arguments reversed{ inputs[1], inputs[0] };
                execution second(math, fn);
                if (second.domain(fn, reversed) == domain) {
                    const auto swapped = second.run(reversed, domain);
                    if (!math.both(domain, invert(math.same(result, swapped))))
                        output.properties.emplace_back(fn.language()(msg::proof_commutative));
                }
                if (fn.type(0) == fn.signature.return_type && domain == 1) associative(fn, output);
            }
        }
    }

    report analyze(const compilation_context& context, symbol_id id, detail_level level) {
        report output;
        const auto& language = context.files.at(id.file_index).syntax.language;
        try {
            const function fn(context, id);
            integers math(level == detail_level::full ? 150000 : 30000);
            execution query(math, fn);
            const auto inputs = query.parameters();
            const auto domain = query.domain(fn, inputs);
            if (!domain) {
                output.limitation = language(msg::proof_empty);
                return output;
            }
            const auto result = query.run(inputs, domain);
            output.properties.emplace_back(language(msg::proof_defined));
            if (query.has_arithmetic && !query.may_wrap) output.properties.emplace_back(language(msg::proof_no_wrap));
            if (!query.wraps.empty()) {
                const auto& step = query.wraps.front();
                const auto model = math.witness(step.predicate);
                output.observations.push_back(language(msg::proof_overflow_example, fn.name(), format_arguments(inputs_for(fn, inputs, model)),
                                                       language(msg::proof_wrap, step.describe(model), step.result.show(model))));
            }
            if (result.width()) {
                result_facts facts{ math, fn, inputs, domain, result, output };
                facts.alternatives(query.predicates);
                facts.relations();
            }
            if (level == detail_level::full) algebra(math, fn, inputs, domain, result, output);
        } catch (incomplete cause) {
            output.limitation = cause == incomplete::budget && !output.properties.empty()
                ? language(msg::proof_extra_limit) : limitation(language, cause);
        }
        return output;
    }
} // namespace mamba::proof
