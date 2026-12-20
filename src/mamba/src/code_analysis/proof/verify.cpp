#include "model.h"

#include <messages.h>

namespace mamba::proof {
    namespace {
        bool polynomial_postcondition(const function& fn, node_id site, const comparison_contract& clause) {
            const bool first = std::holds_alternative<result_operand>(clause.left);
            if (!first && !std::holds_alternative<result_operand>(clause.right)) return false;
            const auto* term = std::get_if<contract_call>(first ? &clause.right : &clause.left);
            if (!term) return polynomial_bound(fn, site, clause, nullptr);
            const auto* call = std::get_if<call_expression>(&fn.file.syntax.tree[term->expression].value);
            const auto id = fn.file.symbol_for(term->expression);
            if (!id || !call || call->defaults_used || call->arguments.size() != fn.arity()) return false;
            const function helper(fn.context, *id);
            if (helper.syntax.evaluation != evaluation_policy::constant_capable || !helper.effect_free() ||
                !helper.well_formed() || helper.arity() != fn.arity()) return false;
            for (std::size_t i = 0; i < fn.arity(); ++i) {
                const auto arg = call->arguments[i];
                if (fn.type(i) != helper.type(i) || !std::holds_alternative<name_expression>(fn.file.syntax.tree[arg].value) ||
                    fn.file.symbol_for(arg) != fn.signature.parameters[i]) return false;
            }
            if (!(clause.operation == token_kind::double_equals && same_polynomial(fn, helper)) &&
                !polynomial_bound(fn, site, clause, &helper)) return false;
            if (helper.unrestricted_integer_parameters()) return true;
            integers math(60000);
            execution caller(math, fn);
            const auto inputs = caller.parameters();
            const auto admitted = caller.domain(fn, inputs);
            if (!admitted) return false;
            execution query(math, helper);
            return !math.both(admitted, invert(query.domain(helper, inputs, true, admitted)));
        }

        void explain(const function& fn, node_id site, obligation goal, const failure& example,
                     const diagram::model& model, binding_diagnostic& diagnostic) {
            const auto& language = fn.language();
            auto span = diagnostic.span;
            std::string reason;
            switch (goal.kind) {
                case check::postcondition:
                    if (goal.condition->span.length) span = goal.condition->span;
                    reason = language(msg::proof_result, display(*example.value, model, fn.signature.return_type),
                                      describe_contract(fn.context, fn.id, *goal.condition));
                    break;
                case check::precondition:
                    if (const auto target = fn.file.symbol_for(site))
                        reason = language(msg::proof_call, describe_contract(fn.context, *target, *goal.condition));
                    break;
                case check::divisor: reason = language(msg::proof_zero); break;
                case check::range: reason = language(msg::proof_outside, example.value->show(model), goal.range->name); break;
                case check::none: break;
            }
            if (!reason.empty()) diagnostic.notes.push_back({ span, std::move(reason) });
        }

        // Commit the trace only if the concrete input reaches this exact
        // obligation and fails it. An interrupted replay proves nothing.
        bool reproduce(const function& fn, node_id site, obligation goal, const arguments& inputs,
                       binding_diagnostic& diagnostic) {
            integers math(60000);
            std::vector<binding_note> trace;
            execution query(math, fn, goal, site, &trace);
            try {
                const auto domain = query.domain(fn, inputs);
                if (domain) query.run(inputs, domain);
            } catch (const failure& example) {
                const auto model = math.witness(example.predicate);
                const auto args = format_arguments(inputs_for(fn, inputs, model));
                if (fn.syntax.contracts.accepts_all && (goal.kind == check::divisor || goal.kind == check::precondition))
                    diagnostic.message = fn.language()(msg::requires_all_counterexample, fn.name());
                diagnostic.notes.push_back({ fn.context[fn.id].name_span, fn.language()(msg::proof_example, fn.name(), args) });
                for (auto& step : trace) diagnostic.notes.push_back(std::move(step));
                explain(fn, site, goal, example, model, diagnostic);
                return true;
            } catch (incomplete) {
                return false;
            }
            return false;
        }
    }

    bool defined_preconditions(const compilation_context& context, symbol_id id) {
        try {
            const function fn(context, id);
            integers math(60000);
            execution query(math, fn);
            query.domain(fn, query.parameters(), false);
            return true;
        } catch (incomplete) {
            return false;
        }
    }

    bool accepts_constants(const compilation_context& context, symbol_id id, std::span<const decimal_bound> values) {
        try {
            const function fn(context, id);
            if (values.size() != fn.arity()) return false;
            arguments inputs;
            for (const auto value : values)
                inputs.push_back(constant(fn.type(inputs.size()), value.negative ? -value.magnitude : value.magnitude));
            integers math(60000);
            return execution(math, fn).domain(fn, inputs) == 1;
        } catch (incomplete) {
            return false;
        }
    }

    bool implied(const compilation_context& context, symbol_id id, node_id site, obligation goal) {
        try {
            const function fn(context, id);
            integers math(30000);
            execution query(math, fn, goal, site);
            const auto inputs = query.parameters();
            query.run(inputs, query.domain(fn, inputs, false));
            return query.observed;
        } catch (incomplete) {
            return false;
        } catch (const failure&) {
            return false;
        }
    }

    bool verify(const compilation_context& context, symbol_id id, node_id site, obligation goal, binding_diagnostic& diagnostic) {
        try {
            const function fn(context, id);
            if (goal.kind == check::postcondition) {
                if (polynomial_postcondition(fn, site, *goal.condition)) return true;
                const auto check = linear_postcondition(fn, site, *goal.condition);
                if (check.proved) return true;
                if (!check.candidate.empty() && reproduce(fn, site, goal, check.candidate, diagnostic)) return false;
            }
            integers math(60000);
            execution query(math, fn, goal, site);
            auto inputs = query.parameters();
            const auto domain = query.domain(fn, inputs);
            try {
                query.run(inputs, domain);
                return query.observed;
            } catch (const failure& example) {
                const auto concrete = concrete_inputs(std::move(inputs), math.witness(example.predicate));
                reproduce(fn, site, goal, concrete, diagnostic);
            }
        } catch (incomplete reason) {
            if (reason != incomplete::budget) return false;
            const function fn(context, id);
            for (const auto& inputs : boundary_inputs(fn))
                if (reproduce(fn, site, goal, inputs, diagnostic)) break;
        }
        return false;
    }
} // namespace mamba::proof
