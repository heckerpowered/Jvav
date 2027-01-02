#include "queries.h"
#include "discovery.h"

#include <code_analysis/binding/exceptions.h>
#include <messages.h>

namespace mamba::proof {
    namespace {
        void describe_inputs(const function& fn, binding_diagnostic& diagnostic, bool local) {
            const auto& language = fn.language();
            for (std::size_t i = 0; i < fn.arity(); ++i) {
                if (const auto* scalar = fn.scalar(fn.parameter(i)))
                    diagnostic.message += "\n" + language(msg::sayswho_domain, fn.parameter(i).name, scalar->name);
            }
            for (const auto& clause : fn.syntax.contracts.conditions) {
                if (clause.postcondition) continue;
                const auto text = language(msg::sayswho_contract, describe_contract(fn.context, fn.id, clause));
                diagnostic.message += "\n" + text;
                if (local && clause.span.length) diagnostic.notes.push_back({clause.span, text});
            }
            for (const auto& clause : fn.signature.inferred.conditions) {
                if (!clause.postcondition) diagnostic.message += "\n" + language(msg::sayswho_requirement, describe_contract(fn.context, fn.id, clause));
            }
        }

        void describe_dependencies(const function& fn, binding_diagnostic& diagnostic, const std::vector<symbol_id>& dependencies, const compilation_unit_result& site) {
            describe_inputs(fn, diagnostic, &site == &fn.file);
            for (const auto id : dependencies) {
                const function callee(fn.context, id);
                diagnostic.message += "\n" + fn.language()(msg::sayswho_body, callee.name());
                describe_inputs(callee, diagnostic, &site == &callee.file);
            }
        }

        bool explain(const compilation_context& context, const compilation_unit_result& file, node_id owner, const control_flow_graph& graph, const control_flow_graph::query_point& point, binding_diagnostic& diagnostic) {
            const auto& tree = file.syntax.tree;
            const auto& language = file.syntax.language;
            const auto& query = std::get<unevaluated_expression>(tree[point.expression].value);
            auto operand = query.operand;
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[operand].value)) operand = group->expression;
            const auto* value = file.expression_for(operand);
            if (!value || value->type == type_symbol::error) throw incomplete::invalid;
            std::vector<symbol_id> dependencies;
            if (query.property.length) {
                // A call selects an overload. Its actual arguments do not
                // restrict the domain quantified by the ordering proof.
                std::optional<symbol_id> target;
                if (std::holds_alternative<call_expression>(tree[operand].value)) target = file.symbol_for(operand);
                else if (const auto it = file.function_addresses.find(operand.index); it != file.function_addresses.end()) target = it->second;
                if (!target || !std::holds_alternative<function_symbol>(context[*target].value)) throw incomplete::unsupported;
                const function fn(context, *target);
                const auto result = explain_order(fn, dependencies);
                diagnostic.message = language(msg::sayswho_order, fn.name(), result.explanation);
                describe_dependencies(fn, diagnostic, dependencies, file);
                return result.established;
            }
            if (const auto* known = std::get_if<bool>(&value->constant)) {
                if (const auto* test = std::get_if<unevaluated_expression>(&tree[operand].value); test && test->query == unevaluated_expression::nonthrowing)
                    diagnostic.message = detail::explain_noexcept(context, file, test->operand, *known);
                else diagnostic.message = language(msg::sayswho_constant, *known ? "true" : "false");
                return *known;
            }
            const auto id = file.symbol_for(owner);
            if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) throw incomplete::unsupported;
            const function fn(context, *id);
            if (!fn.well_formed()) throw incomplete::invalid;
            integers math(70000);
            execution replay(math, fn);
            replay.record_dependencies(dependencies);
            auto result = replay.explain_at(graph, point, diagnostic);
            diagnostic.message = std::move(result.explanation);
            describe_dependencies(fn, diagnostic, dependencies, file);
            return result.established;
        }
    }

    void explain_queries(compilation_context& context) {
        for (auto& file : context.files) {
            file.explanations.clear();
            for (const auto& [owner, graph] : file.control_flow) {
                for (const auto& point : graph.queries) {
                    const auto& node = file.syntax.tree[point.expression];
                    const auto& query = std::get<unevaluated_expression>(node.value);
                    binding_diagnostic diagnostic{node.span, {}, diagnostic_severity::information};
                    bool established = false;
                    try {
                        established = explain(context, file, {owner}, graph, point, diagnostic);
                    } catch (incomplete cause) {
                        diagnostic.message = file.syntax.language(msg::sayswho_unknown, limitation(file.syntax.language, cause));
                    } catch (const failure&) {
                        diagnostic.message = file.syntax.language(msg::sayswho_unknown, file.syntax.language(msg::proof_partial));
                    }
                    if (query.query == unevaluated_expression::prove) {
                        if (established) continue;
                        diagnostic.severity = diagnostic_severity::error;
                        diagnostic.reason = {msg::proveit_failed.first};
                        const auto custom = file.assertion_messages.find(point.expression.index);
                        const std::string title = custom == file.assertion_messages.end() ?
                            file.syntax.language(msg::proveit_failed) : *custom->second.text;
                        diagnostic.message = title + "\n" + diagnostic.message;
                    }
                    file.explanations.push_back(std::move(diagnostic));
                }
            }
        }
    }
}
