#pragma once

#include <code_analysis/binding/purity.h>
#include <unordered_set>

namespace mamba::detail {
    // A lambda or overloaded function address can depend on its destination.
    // Nested lambda bodies receive their own context when the parent is bound.
    struct callable_range {
        std::size_t first;
        node_id expression;
        std::optional<node_id> destination;
        std::size_t argument = 0;
    };

    // The enclosing scope sees the capture sources of a nested lambda,
    // while the nested body itself refers to its own parameters.
    void visit_closure_bindings(compilation_unit_result& file, std::span<const syntax_node> nodes,
                                const lambda_expression& lambda, auto visit) {
        const auto first = lambda.body.index + 1 - lambda.body_nodes;
        for (auto i = lambda.body.index + 1; i > first;) {
            --i;
            if (const auto* inner = std::get_if<lambda_expression>(&nodes[i].value)) {
                for (auto& capture : file.closures.at(i).captures) visit(capture.source);
                i = inner->body.index + 1 - inner->body_nodes;
                continue;
            }
            if (auto ref = file.bindings.find(i); ref != file.bindings.end()) visit(ref->second);
            if (auto call = file.indirect_calls.find(i); call != file.indirect_calls.end() && call->second.binding)
                visit(*call->second.binding);
        }
    }

    // In a short method block the parser reserves an unnamed argument
    // for iteration. A receiver-only callback can use that slot for this.
    inline bool implicit_receiver_slot(const function_declaration& fn, const function_signature& signature) {
        return signature.receiver && signature.parameters.size() == 1 && fn.parameters.size() == 1 && !fn.parameters.front().name.length;
    }

    struct value_destination {
        node_id parent;
        std::size_t argument = 0;
        std::size_t array_depth = 0;
    };

    // Parents occur later in the syntax tree. Record only destinations that
    // can supply context to a call, closure, branch result or array literal.
    struct expression_contexts {
        std::vector<callable_range> callables;
        std::size_t first = 0;
        std::vector<std::optional<value_destination>> values;
        std::unordered_set<std::size_t> discarded_expressions;

        const value_destination* destination(node_id node) const {
            if (node.index < first || node.index - first >= values.size()) return nullptr;
            const auto& slot = values[node.index - first];
            return slot ? &*slot : nullptr;
        }
    };
    void diagnose_unresolved_names(file_semantics& owner, const closure_info& closure);
    expression_contexts collect_destinations(const file_semantics& owner, std::span<const syntax_node> nodes, std::size_t first, node_id last,
                                             std::optional<node_id> discarded_return);
    type_symbol destination_type(const file_semantics& owner, std::span<const syntax_node> nodes, node_id parent, std::size_t argument, type_symbol result);
    bool closure_value_type(const declaration_index& declarations, type_symbol type, bool concrete);
    function_signature bind_lambda_parameters(file_semantics& owner, node_id node, std::optional<function_signature> expected, bool concrete);
    type_symbol concrete_lambda_type(file_semantics& owner, node_id node, type_symbol signature);
    void publish_closures(compilation_context& context, std::span<file_effects> effects);
}
