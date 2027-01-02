#include "model.h"

#include <messages.h>

#include <algorithm>
#include <utility>

namespace mamba::proof {
    using enum token_kind;

    namespace {
        const function_symbol& signature_of(const compilation_context& context, symbol_id id) {
            const auto* result = std::get_if<function_symbol>(&context[id].value);
            if (!result) throw incomplete::invalid;
            return *result;
        }

        bit boolean_value(const word& value) {
            if (value.width() != 1) throw incomplete::invalid;
            return value.digits.front();
        }

        word value_of(const bound_expression& expression) {
            const auto& c = expression.constant;
            if (auto n = std::get_if<bool>(&c)) return flag(*n);
            if (auto n = std::get_if<std::int32_t>(&c)) return constant(expression.type, *n);
            if (auto n = std::get_if<sized_integer>(&c)) return constant(expression.type, n->low_bits());
            throw incomplete::unsupported;
        }

        // A signed 65-bit value includes every supported signed or unsigned
        // operand and both signs of every decimal contract bound.
        word mathematical(integers& math, decimal_bound n) {
            auto result = literal_bits(65, true, n.magnitude);
            return n.negative ? math.negate(result).value : result;
        }

        std::size_t local_id(const function& fn, node_id node) {
            const auto& tree = fn.file.syntax.tree;
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
            const auto id = fn.file.symbol_for(node);
            if (!id || id->file_index != fn.id.file_index) throw incomplete::unsupported;
            if (!std::holds_alternative<variable_symbol>(fn.context[*id].value) &&
                !std::holds_alternative<parameter_symbol>(fn.context[*id].value)) throw incomplete::unsupported;
            return id->index;
        }
    }

    function::function(const compilation_context& compilation, symbol_id symbol)
        : context(compilation), id(symbol), signature(signature_of(context, id)),
          syntax(context.function_syntax(id)), file(context.files[id.file_index]) {}

    const named_scalar* function::scalar(const symbol& item) const {
        return item.scalar ? &context.declarations.scalars.at(*item.scalar) : nullptr;
    }

    bool function::is_literal(node_id node) const {
        const auto& value = file.syntax.tree[node].value;
        if (std::holds_alternative<literal_expression>(value)) return true;
        const auto* bound = file.expression_for(node);
        if (!bound || !is_integer(bound->type) || std::holds_alternative<std::monostate>(bound->constant)) return false;
        // A type limit has no receiver to evaluate. Do not skip a field
        // access or a call merely because it has a known result.
        if (std::holds_alternative<qualified_name_expression>(value)) return !file.symbol_for(node) && !bound->operation;
        // The magnitude in -2147483648 is not a positive int literal.
        const auto* unary = std::get_if<unary_expression>(&value);
        return unary && unary->operation == minus && std::holds_alternative<literal_expression>(file.syntax.tree[unary->operand].value);
    }

    bool function::well_formed() const {
        // Editors can contain unrelated incomplete modules. Check each
        // participating source, including every callee we actually evaluate.
        auto error = [](const auto& item) { return item.severity == diagnostic_severity::error; };
        return file.syntax.lexical.diagnostics.empty() && !std::ranges::any_of(file.syntax.syntax_diagnostics, error) &&
               !std::ranges::any_of(file.binding_diagnostics, error);
    }

    bool function::effect_free() const {
        return signature.inferred_pure && signature.inferred_isolated && signature.inferred_noalloc &&
               signature.is_noexcept() && signature.allocation == allocation_effect::none &&
               !syntax.unsafe_call && syntax.contracts.ownership.empty() && syntax.contracts.memory.empty();
    }

    bool function::concrete() const {
        // Analyze the bound specialization, never an open template or a
        // partially expanded copy awaiting its argument bindings.
        return syntax.patterns.empty() && (!syntax.template_origin || file.function_arguments.contains(id.index));
    }

    bool function::unrestricted_integer_parameters() const {
        if (signature.variadic || syntax.has_receiver() || syntax.has_constant_parameters() ||
            !concrete() || !syntax.machine_target.empty() ||
            syntax.contracts.constrains_inputs() || syntax.contracts.declares_safety() ||
            std::ranges::any_of(signature.inferred.conditions, [](const auto& c) { return !c.postcondition; })) return false;
        for (std::size_t i = 0; i < arity(); ++i) {
            const auto& param = std::get<parameter_symbol>(parameter(i).value);
            if (param.borrow != borrow_kind::none || param.view_type || param.default_function || scalar(parameter(i)) ||
                !is_integer(param.type) || integer_width(param.type) > 64) return false;
        }
        return true;
    }

    word constant(type_symbol type, std::uint64_t bits) {
        if (type == type_symbol::boolean) return flag(bits != 0);
        const auto width = integer_width(type);
        if (!width || width > 64) throw incomplete::unsupported;
        return literal_bits(width, !is_unsigned_integer(type), bits);
    }

    word convert(const word& value, type_symbol type) {
        if (type == type_symbol::boolean) return flag(boolean_value(value));
        if (type == type_symbol::void_type && !value.width()) return {};
        const auto width = integer_width(type);
        if (!value.width() || !width || width > 64) throw incomplete::unsupported;
        return value.cast(width, !is_unsigned_integer(type));
    }

    std::string display(const word& value, const diagram::model& model, type_symbol type) {
        if (type == type_symbol::boolean) return model[boolean_value(value)] ? "true" : "false";
        if (type == type_symbol::void_type) return "void";
        return value.show(model);
    }

    arguments concrete_inputs(arguments inputs, const diagram::model& model) {
        for (auto& input : inputs)
            for (auto& digit : input.digits) digit = model[digit];
        return inputs;
    }

    std::vector<argument> inputs_for(const function& fn, const arguments& inputs, const diagram::model& model) {
        std::vector<argument> result;
        for (std::size_t i = 0; i < inputs.size(); ++i)
            result.push_back({ fn.parameter(i).name, display(inputs[i], model, fn.type(i)) });
        return result;
    }

    std::string_view function_name(const compilation_context& context, symbol_id id) {
        const auto& syntax = context.function_syntax(id);
        std::string_view name = context[id].name;
        if (syntax.contracts.file_private) name = name.substr(0, name.rfind("$private"));
        if (syntax.extension || syntax.owner.length) name = name.substr(name.rfind('$') + 1);
        return short_name(name.substr(0, name.find('$')));
    }

    std::string format_arguments(const std::vector<argument>& inputs) {
        std::string result;
        for (const auto& input : inputs) {
            if (!result.empty()) result += ", ";
            result += input.name + " = " + input.value;
        }
        return result;
    }

    std::vector<arguments> boundary_inputs(const function& fn) {
        if (fn.arity() > 8) return {};
        std::vector<arguments> cases;
        arguments small, high, low;
        for (std::size_t i = 0; i < fn.arity(); ++i) {
            const auto type = fn.type(i);
            if (type != type_symbol::boolean && (!is_integer(type) || integer_width(type) > 64)) return {};
            const auto one = constant(type, 1);
            const auto top = std::uint64_t{1} << (one.width() - 1);
            small.push_back(one);
            low.push_back(constant(type, one.signed_type ? top : 0));
            high.push_back(constant(type, one.signed_type ? top - 1 : top | (top - 1)));
        }
        cases.push_back(small);
        for (std::size_t i = 0; i < fn.arity(); ++i) {
            for (auto value : {std::uint64_t{0}, ~std::uint64_t{0}}) {
                auto test = small;
                test[i] = constant(fn.type(i), value);
                cases.push_back(std::move(test));
            }
        }
        cases.push_back(low);
        cases.push_back(high);
        for (std::size_t i = 0; i < fn.arity(); ++i) {
            auto test = small;
            test[i] = high[i];
            cases.push_back(std::move(test));
            test = small;
            test[i] = low[i];
            cases.push_back(std::move(test));
        }
        return cases;
    }

    std::string_view spelling(token_kind operation) {
        switch (operation) {
            case plus: return "+";
            case minus: return "-";
            case star: return "*";
            case slash: return "/";
            case percent: return "%";
            case shift_left: return "<<";
            case shift_right: return ">>";
            case greater: return ">";
            case greater_equals: return ">=";
            case less: return "<";
            case less_equals: return "<=";
            case double_equals: return "==";
            case bang_equals: return "!=";
            default: throw incomplete::unsupported;
        }
    }

    std::string limitation(const language_pack& language, incomplete cause) {
        switch (cause) {
            case incomplete::budget: return language(msg::proof_budget);
            case incomplete::cycle: return language(msg::proof_loop);
            case incomplete::invalid: return language(msg::proof_invalid);
            case incomplete::partial: return language(msg::proof_partial);
            default: return language(msg::proof_unsupported);
        }
    }

    std::string wrap::describe(const diagram::model& model) const {
        return left.show(model) + " " + std::string(spelling(operation)) + " " + right.show(model);
    }

    execution::execution(integers& math, const function& fn, obligation goal, node_id site,
                         std::vector<binding_note>* trace)
        : math(math), root(fn), goal(goal), site(site), trace(trace) {}

    arguments execution::parameters(unsigned copies, unsigned copy) {
        if (root.arity() > 32 || !copies || copy >= copies) throw incomplete::budget;
        arguments inputs;
        // Interleaving corresponding bits keeps carries and comparisons local.
        for (unsigned i = 0; i < root.arity(); ++i) {
            auto value = constant(root.type(i), 0);
            for (unsigned j = 0; j < value.width(); ++j)
                value.digits[j] = math.input((j * root.arity() + i) * copies + copy);
            inputs.push_back(std::move(value));
        }
        return inputs;
    }

    bit execution::condition(const function& owner, const comparison_contract& clause, const arguments& inputs, bit active, const word* result) {
        bit skip = 0;
        if (clause.guard) {
            if (clause.guard->parameter >= inputs.size()) throw incomplete::invalid;
            skip = boolean_value(inputs[clause.guard->parameter]) ^ clause.guard->when_true;
        }
        if (clause.when_result_true) {
            if (!result) throw incomplete::invalid;
            skip = math.either(skip, invert(boolean_value(*result)));
        }
        active = math.both(active, invert(skip));
        if (!active) return 1;
        auto operand = [&](const contract_operand& term) {
            if (const auto* n = std::get_if<decimal_bound>(&term)) return mathematical(math, *n);
            if (const auto* i = std::get_if<std::size_t>(&term)) {
                if (*i >= inputs.size()) throw incomplete::invalid;
                return inputs[*i].cast(65, true);
            }
            if (const auto* call = std::get_if<contract_call>(&term)) {
                // Resolve names in the declaration's file and read the original
                // parameters, even if the body has since assigned to them.
                if (++contract_depth > 12) throw incomplete::cycle;
                path entry{ {}, active, {} };
                for (std::size_t i = 0; i < inputs.size(); ++i)
                    entry.locals.emplace(owner.signature.parameters.at(i).index, inputs[i]);
                const auto value = evaluate({ owner, inputs, 1, result }, entry, call->expression, 0);
                --contract_depth;
                if (!value.width()) throw incomplete::invalid;
                return value.cast(65, true);
            }
            if (!result || !result->width()) throw incomplete::invalid;
            return result->cast(65, true);
        };
        return math.either(skip, math.compare(clause.operation, operand(clause.left), operand(clause.right)));
    }

    bit execution::in_range(const named_scalar& range, const word& value) {
        if (range.distinct()) throw incomplete::unsupported;
        const auto n = value.cast(65, true);
        bit valid = 1;
        if (range.lower) valid = math.compare(greater_equals, n, mathematical(math, *range.lower));
        if (range.upper) valid = math.both(valid, math.compare(less_equals, n, mathematical(math, *range.upper)));
        return valid;
    }

    bit execution::domain(const function& fn, const arguments& inputs, bool inferred, bit active) {
        // A call to an instantiated template already has a concrete body and
        // parameter types. Check that body just like any other direct callee.
        if (fn.arity() != inputs.size() || fn.signature.variadic || (fn.syntax.has_receiver() && !fn.syntax.extension) ||
            fn.syntax.has_constant_parameters() || !fn.concrete() ||
            !fn.syntax.machine_target.empty() || !fn.syntax.contracts.ownership.empty() ||
            !fn.syntax.contracts.memory.empty()) throw incomplete::unsupported;
        bit valid = 1;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto& param = std::get<parameter_symbol>(fn.parameter(i).value);
            if (param.borrow != borrow_kind::none || param.view_type || param.default_function) throw incomplete::unsupported;
            const auto& value = inputs[i];
            const auto expected = constant(param.type, 0);
            if (value.width() != expected.width() || value.signed_type != expected.signed_type) throw incomplete::invalid;
            if (const auto* range = fn.scalar(fn.parameter(i))) valid = math.both(valid, in_range(*range, value));
        }
        auto require = [&](const auto& clauses) {
            for (const auto& clause : clauses) {
                if (!clause.postcondition) valid = math.both(valid, condition(fn, clause, inputs, math.both(active, valid)));
            }
        };
        require(fn.syntax.contracts.conditions);
        if (inferred) require(fn.signature.inferred.conditions);
        return valid;
    }

    bool execution::at(const frame& scope, node_id node, check kind) const {
        return scope.depth == 0 && goal.kind == kind && node.index == site.index;
    }

    void execution::check_range(const frame& scope, node_id node, bit active, const word& result) {
        if (!at(scope, node, check::range)) return;
        observed = true;
        if (auto bad = math.both(active, invert(in_range(*goal.range, result)))) throw failure{ bad, result };
    }

    void execution::remember_comparison(const frame& scope, token_kind op, const word& left, const word& right, bit result) {
        if (scope.depth || goal.kind != check::none || predicates.size() >= 12 || result < 2) return;
        if (op != greater && op != greater_equals && op != less && op != less_equals && op != double_equals && op != bang_equals) return;
        if (!std::ranges::all_of(right.digits, [](bit digit) { return digit < 2; })) return;
        for (std::size_t i = 0; i < scope.inputs.size(); ++i) {
            if (scope.inputs[i].width() > left.width() || root.type(i) == type_symbol::boolean) continue;
            if (scope.inputs[i].cast(65, true).digits != left.cast(65, true).digits) continue;
            const auto text = root.parameter(i).name + " " + std::string(spelling(op)) + " " + right.show({ { 0 } });
            predicates.push_back({ result, text });
            return;
        }
    }

    word execution::operate(const frame& scope, node_id node, node_id rhs, bit active, token_kind op,
                            const word& left, const word& right) {
        if (op == slash || op == percent) {
            const auto bad = math.both(active, math.zero(right));
            if (at(scope, rhs, check::divisor)) {
                observed = true;
                if (bad) throw failure{ bad, {} };
            }
            if (bad) throw incomplete::partial;
        }
        if (!divisions.empty() && (op == slash || op == percent || op == star)) {
            auto same = [](const word& a, const word& b) { return a.signed_type == b.signed_type && a.digits == b.digits; };
            for (const auto& d : divisions) {
                if (op != star && same(left, d.dividend) && same(right, d.divisor))
                    return op == slash ? d.quotient : d.remainder;
                if (op == star && ((same(left, d.quotient) && same(right, d.divisor)) ||
                                   (same(left, d.divisor) && same(right, d.quotient))))
                    return math.binary(minus, d.dividend, d.remainder).value;
            }
        }
        // Zero/one bits implied by the active path need no multiplier or
        // division logic. Keep the original path predicate on every exit.
        auto constrained = [&](const word& value) {
            auto simplified = value;
            for (auto& digit : simplified.digits) {
                if (digit < 2) continue;
                const auto possible = math.both(active, digit);
                if (!possible || possible == active) digit = possible != 0;
            }
            return simplified;
        };
        const bool specialize = active != 1 && (op == star || op == slash || op == percent);
        auto result = specialize ? math.binary(op, constrained(left), constrained(right)) : math.binary(op, left, right);
        if (result.value.width() == 1)
            remember_comparison(scope, op, left, right, result.value.digits.front());
        has_arithmetic |= op == plus || op == minus || op == star || op == slash || op == shift_left;
        if (result.overflow) {
            if (auto event = math.both(active, result.overflow)) {
                may_wrap = true;
                if (!scope.depth && wraps.empty()) {
                    const auto& step = wraps.emplace_back(scope.fn.file.syntax.tree[node].span, event, op, left, right, result.value);
                    if (trace) {
                        const auto model = math.witness(event);
                        trace->push_back({ step.span, root.language()(msg::proof_wrap, step.describe(model), step.result.show(model)) });
                    }
                }
            }
        }
        return std::move(result.value);
    }

    word execution::invoke(const frame& scope, path& state, node_id node, const call_expression& call, unsigned depth) {
        const auto& fn = scope.fn;
        if (call.instruction != instruction_kind::none || call.invoke_value || call.defaults_used ||
            fn.file.indirect_calls.contains(node.index) || call.arguments.size() > 32) throw incomplete::unsupported;
        const auto id = fn.file.symbol_for(node);
        if (!id) throw incomplete::unsupported;
        const function callee(fn.context, *id);
        if (bounded_calls && (callee.syntax.external() || !callee.effect_free() || !constant_cost_without_heap(callee)))
            throw incomplete::unsupported;
        if (call.contract && (callee.syntax.evaluation != evaluation_policy::constant_capable || !callee.effect_free()))
            throw incomplete::unsupported;
        if (goal.kind == check::none && !callee.well_formed()) throw incomplete::invalid;
        arguments actual(call.arguments.size());
        for (std::size_t step = 0; step < actual.size(); ++step) {
            const auto i = call.parameter_at(step);
            if (i >= actual.size() || i >= callee.arity()) throw incomplete::invalid;
            const auto arg = call.arguments[i];
            actual[i] = convert(evaluate(scope, state, arg, depth + 1), callee.type(i));
            check_range(scope, arg, state.active, actual[i]);
        }
        if (at(scope, node, check::precondition)) {
            observed = true;
            if (auto bad = math.both(state.active, invert(condition(callee, *goal.condition, actual, state.active))))
                throw failure{ bad, {} };
        }
        if (math.both(state.active, invert(domain(callee, actual, true, state.active)))) throw incomplete::partial;
        // Never assume a callee's postconditions or purity in place of its body.
        if (scope.depth >= 12) throw incomplete::cycle;
        if (dependencies && !std::ranges::contains(*dependencies, *id)) dependencies->push_back(*id);
        auto result = execute({ callee, actual, scope.depth + 1 }, state.active);
        if (trace && !scope.depth && result.width() && trace->size() < 6) {
            const auto value = display(result, math.witness(state.active), callee.signature.return_type);
            trace->push_back({ fn.file.syntax.tree[node].span, root.language()(msg::proof_returned, callee.name(), value) });
        }
        return result;
    }

    word execution::evaluate(const frame& scope, path& state, node_id node, unsigned depth) {
        if (!remaining_expressions || depth >= 96) throw incomplete::budget;
        --remaining_expressions;
        const auto& fn = scope.fn;
        const auto& syntax = fn.file.syntax.tree[node].value;
        auto read = [&](node_id child) { return evaluate(scope, state, child, depth + 1); };
        if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
            const auto slot = local_id(fn, node);
            const auto* variable = std::get_if<variable_symbol>(&fn.file.symbols[slot].value);
            if (!variable || !variable->type || var->iteration_parameter) throw incomplete::unsupported;
            auto result = convert(read(var->initializer), *variable->type);
            check_range(scope, var->initializer, state.active, result);
            state.locals[slot] = std::move(result);
            return {};
        }
        const auto* bound = fn.file.expression_for(node);
        if (!bound || bound->type == type_symbol::error) throw incomplete::invalid;
        auto finish = [&](const word& value) {
            return convert(convert(value, bound->type), bound->converted_type());
        };
        if (scope.fields && std::holds_alternative<qualified_name_expression>(syntax) &&
            fn.file.symbol_for(node) == fn.signature.parameters.front() && bound->operation &&
            bound->operation->operation == dot && bound->operation->operand_type == fn.type(0)) {
            if (bound->operation->storage_path) throw incomplete::unsupported;
            const auto index = bound->operation->field_index;
            if (index >= scope.fields->size()) throw incomplete::unsupported;
            auto value = (*scope.fields)[index];
            if (bound->operation->bit_projection()) {
                const auto offset = bound->operation->bit_offset;
                if (offset >= value.width()) throw incomplete::unsupported;
                if (bound->type == type_symbol::boolean) return finish(flag(value.digits[offset]));
                value.digits.erase(value.digits.begin(), value.digits.begin() + offset);
            }
            return finish(value);
        }
        if (fn.is_literal(node) || std::holds_alternative<layout_expression>(syntax) || std::holds_alternative<unevaluated_expression>(syntax))
            return finish(value_of(*bound));
        if (const auto* name = std::get_if<name_expression>(&syntax)) {
            if (name->contract_result) {
                if (!scope.contract_result) throw incomplete::invalid;
                return finish(*scope.contract_result);
            }
            const auto slot = local_id(fn, node);
            const auto value = state.locals.find(slot);
            if (value == state.locals.end()) throw incomplete::unsupported;
            return finish(value->second);
        }
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return finish(read(group->expression));
        if (const auto* call = std::get_if<call_expression>(&syntax)) return finish(invoke(scope, state, node, *call, depth));
        if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
            if (!bound->operation || bound->operation->property) throw incomplete::unsupported;
            auto value = read(unary->operand);
            switch (unary->operation) {
                case plus: return finish(value);
                case minus:
                    return finish(operate(scope, node, unary->operand, state.active, minus,
                                          literal_bits(value.width(), value.signed_type, 0), value));
                case tilde: case bang: return finish(complement(std::move(value)));
                case open_parenthesis: case open_bracket: {
                    const auto offset = bound->operation->bit_offset;
                    if (offset >= value.width()) throw incomplete::unsupported;
                    if (bound->operation->bit_projection() && bound->type == type_symbol::boolean) return finish(flag(value.digits[offset]));
                    if (!is_integer(bound->type)) throw incomplete::unsupported;
                    value.digits.erase(value.digits.begin(), value.digits.begin() + offset);
                    return finish(value);
                }
                default: throw incomplete::unsupported;
            }
        }
        if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
            if (!bound->operation || binary->field_placement || binary->expanded_fold || bound->operation->property)
                throw incomplete::unsupported;
            const auto op = binary->operation;
            const auto left = read(binary->left);
            if (op == double_ampersand || op == double_pipe) {
                // Only evaluate the right side on paths where it is needed.
                const auto take = boolean_value(left) ^ (op == double_pipe);
                const auto active = math.both(state.active, take);
                if (!active) return finish(left);
                path branch = state;
                branch.active = active;
                const auto right = evaluate(scope, branch, binary->right, depth + 1);
                for (auto& [slot, value] : state.locals) {
                    const auto& updated = branch.locals.at(slot);
                    if (updated.digits != value.digits) value = math.select(take, updated, value);
                }
                return finish(math.select(take, right, left));
            }
            const auto right = read(binary->right);
            return finish(operate(scope, node, binary->right, state.active, op, left, right));
        }
        if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
            const auto& target = fn.file.expression_for(assign->target)->operation;
            const bool bits = target && target->bit_projection();
            auto storage = assign->target;
            if (bits) {
                if (target->operation != open_bracket) throw incomplete::unsupported;
                storage = std::get<unary_expression>(fn.file.syntax.tree[storage].value).operand;
                if (!std::holds_alternative<name_expression>(fn.file.syntax.tree[storage].value)) throw incomplete::unsupported;
            }
            auto value = read(assign->value);
            const auto slot = local_id(fn, storage);
            const auto old = state.locals.find(slot);
            if (old == state.locals.end()) throw incomplete::unsupported;
            const auto before = bits ? read(assign->target) : old->second;
            if (assign->operation != equals) {
                if (!bound->operation) throw incomplete::invalid;
                value = operate(scope, node, assign->value, state.active, bound->operation->operation, before, value);
            }
            value = convert(value, bound->type);
            check_range(scope, assign->value, state.active, value);
            if (bits) {
                auto& word = state.locals.at(slot);
                if (target->bit_offset + value.width() > word.width()) throw incomplete::unsupported;
                std::copy(value.digits.begin(), value.digits.end(), word.digits.begin() + target->bit_offset);
            } else state.locals[slot] = value;
            return finish(assign->postfix ? before : value);
        }
        throw incomplete::unsupported;
    }

    word execution::execute(const frame& scope, bit domain) {
        const auto& fn = scope.fn;
        const auto* graph = fn.file.flow_for(fn.signature.declaration);
        if (!graph || !fn.syntax.body() || fn.signature.noreturn || fn.syntax.contracts.constant_time ||
            fn.signature.allocation != allocation_effect::none) throw incomplete::unsupported;
        path start{ graph->entry, domain, {} };
        for (std::size_t i = 0; i < scope.inputs.size(); ++i)
            start.locals.emplace(fn.signature.parameters[i].index, scope.inputs[i]);
        std::vector<path> pending;
        pending.push_back(std::move(start));
        word output;
        bit returned = 0;
        while (!pending.empty()) {
            auto current = std::move(pending.back());
            pending.pop_back();
            if (!remaining_blocks) throw incomplete::cycle;
            --remaining_blocks;
            const auto& block = graph->blocks.at(current.block.index);
            if (!block.handlers.empty() || !block.release_on_entry.empty()) throw incomplete::unsupported;
            for (const auto node : block.operations) evaluate(scope, current, node, 0);
            if (auto edge = std::get_if<jump>(&block.terminator)) {
                current.block = edge->target;
                pending.push_back(std::move(current));
                continue;
            }
            if (auto branch = std::get_if<conditional_jump>(&block.terminator)) {
                const auto test = boolean_value(evaluate(scope, current, branch->condition, 0));
                if (trace && !scope.depth && trace->size() < 6) {
                    const auto condition = test ? "true" : "false";
                    trace->push_back({ fn.file.syntax.tree[branch->condition].span, root.language()(msg::proof_branch, condition) });
                }
                const auto yes = math.both(current.active, test);
                const auto no = math.both(current.active, invert(test));
                if (no && yes) pending.push_back({ branch->if_false, no, current.locals });
                if (no || yes) {
                    current.active = yes ? yes : no;
                    current.block = yes ? branch->if_true : branch->if_false;
                    pending.push_back(std::move(current));
                }
                continue;
            }

            const auto* exit = std::get_if<return_terminator>(&block.terminator);
            if (!exit && !std::holds_alternative<end_of_body>(block.terminator)) throw incomplete::unsupported;
            const auto type = fn.signature.return_type;
            word value;
            const auto expr = exit ? std::get<return_statement>(fn.file.syntax.tree[exit->statement].value).expression : std::nullopt;
            if (expr) {
                value = convert(evaluate(scope, current, *expr, 0), type);
                check_range(scope, *expr, current.active, value);
                if (at(scope, *expr, check::postcondition)) {
                    observed = true;
                    const auto valid = condition(fn, *goal.condition, scope.inputs, current.active, &value);
                    if (auto bad = math.both(current.active, invert(valid))) throw failure{ bad, value };
                }
            } else if (type != type_symbol::void_type) {
                throw incomplete::unsupported;
            }
            if (math.both(returned, current.active)) throw incomplete::invalid;
            output = returned ? math.select(current.active, value, output) : value;
            returned = math.either(returned, current.active);
        }
        if (returned != domain) throw incomplete::partial;
        return output;
    }

    // Replay only the prefix that can reach the question. In particular, an
    // unsupported operation after it cannot invalidate a proof at the site.
    proof_result execution::explain_at(const control_flow_graph& graph, const control_flow_graph::query_point& point, binding_diagnostic& diagnostic) {
        const auto& tree = root.file.syntax.tree;
        const auto& language = root.language();
        const auto operand = std::get<unevaluated_expression>(tree[point.expression].value).operand;
        std::vector<bool> reaches(graph.blocks.size());
        std::vector<block_id> work{point.block};
        reaches[point.block.index] = true;
        while (!work.empty()) {
            const auto id = work.back();
            work.pop_back();
            for (const auto previous : graph.blocks[id.index].predecessors) {
                // Stopping at the first visit would miss later iterations.
                if (previous == point.block) throw incomplete::cycle;
                if (reaches[previous.index]) continue;
                reaches[previous.index] = true;
                work.push_back(previous);
            }
        }
        const auto inputs = parameters();
        const auto admitted = domain(root, inputs);
        if (!admitted) return {false, language(msg::proof_empty)};
        const frame scope{root, inputs, 0};
        path start{graph.entry, admitted, {}};
        for (std::size_t i = 0; i < inputs.size(); ++i) start.locals.emplace(root.signature.parameters[i].index, inputs[i]);
        std::vector<path> pending{std::move(start)};
        bit reached = 0, bad = 0;
        auto note = [&](node_id node, const char* reason) {
            const auto span = tree[node].span;
            if (diagnostic.notes.size() < 12 && std::ranges::none_of(diagnostic.notes, [&](const auto& n) { return n.span.offset == span.offset; }))
                diagnostic.notes.push_back({span, reason});
        };
        while (!pending.empty()) {
            auto current = std::move(pending.back());
            pending.pop_back();
            if (!reaches[current.block.index] || !current.active) continue;
            if (!remaining_blocks) throw incomplete::cycle;
            --remaining_blocks;
            const auto& block = graph.blocks[current.block.index];
            if (!block.handlers.empty() || !block.release_on_entry.empty() || !block.expression_exits.empty()) throw incomplete::unsupported;
            const auto count = current.block == point.block ? point.position : block.operations.size();
            if (count > block.operations.size()) throw incomplete::invalid;
            for (std::size_t i = 0; i < count && current.active; ++i) {
                const auto node = block.operations[i];
                const auto* call = std::get_if<call_expression>(&tree[node].value);
                if (call && call->instruction == instruction_kind::assume && call->arguments.size() == 1) {
                    const auto condition = boolean_value(evaluate(scope, current, call->arguments.front(), 0));
                    current.active = math.both(current.active, condition);
                    note(node, language(msg::sayswho_assumption));
                } else evaluate(scope, current, node, 0);
            }
            if (!current.active) continue;
            if (current.block == point.block) {
                const auto test = boolean_value(evaluate(scope, current, operand, 0));
                reached = math.either(reached, current.active);
                bad = math.either(bad, math.both(current.active, invert(test)));
            } else if (const auto* edge = std::get_if<jump>(&block.terminator)) {
                current.block = edge->target;
                pending.push_back(std::move(current));
            } else if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                const auto test = boolean_value(evaluate(scope, current, branch->condition, 0));
                const auto yes = reaches[branch->if_true.index], no = reaches[branch->if_false.index];
                if (yes != no) note(branch->condition, language(yes ? msg::sayswho_true_branch : msg::sayswho_false_branch));
                if (yes) pending.push_back({branch->if_true, math.both(current.active, test), current.locals});
                if (no) pending.push_back({branch->if_false, math.both(current.active, invert(test)), std::move(current.locals)});
            } else throw incomplete::unsupported;
        }
        if (!reached) return {false, language(msg::sayswho_unreachable)};
        if (!bad) return {true, language(msg::sayswho_proved)};
        const auto args = format_arguments(inputs_for(root, inputs, math.witness(bad)));
        return {false, language(msg::proof_example, root.name(), args)};
    }

    word execution::run(const arguments& inputs, bit admitted) {
        if (!admitted) throw incomplete::partial;
        return execute({ root, inputs, 0 }, admitted);
    }
} // namespace mamba::proof
