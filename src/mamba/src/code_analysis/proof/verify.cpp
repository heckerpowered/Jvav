#include "model.h"

#include <messages.h>

namespace mamba::proof {
    namespace {
        void explain(const function& fn, node_id site, obligation goal, const failure& example,
                     const execution& query, const arguments& inputs, const diagram::model& model,
                     binding_diagnostic& diagnostic) {
            const auto& language = fn.language();
            const auto args = format_arguments(inputs_for(fn, inputs, model));
            diagnostic.notes.push_back({ fn.context[fn.id].name_span, language(msg::proof_example, fn.name(), args) });
            for (const auto& step : query.wraps) {
                if (!model[step.predicate]) continue;
                diagnostic.notes.push_back({ step.span, language(msg::proof_wrap, step.describe(model), step.result.show(model)) });
                break;
            }
            std::string reason;
            switch (goal.kind) {
                case check::postcondition:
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
            if (!reason.empty()) diagnostic.notes.push_back({ diagnostic.span, std::move(reason) });
        }
    }

    bool verify(const compilation_context& context, symbol_id id, node_id site, obligation goal, binding_diagnostic& diagnostic) {
        try {
            const function fn(context, id);
            integers math(60000);
            execution query(math, fn, goal, site);
            const auto inputs = query.parameters();
            const auto domain = query.domain(fn, inputs);
            try {
                query.run(inputs, domain);
                return query.observed;
            } catch (const failure& example) {
                explain(fn, site, goal, example, query, inputs, math.witness(example.predicate), diagnostic);
            }
        } catch (incomplete) {
            // An incomplete proof must leave the ordinary diagnostic in place.
        }
        return false;
    }
} // namespace mamba::proof
