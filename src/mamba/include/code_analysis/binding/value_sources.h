#pragma once

#include <code_analysis/compilation.h>

#include <functional>

namespace mamba::detail {
    // Only a loan or a transfer involving local storage needs to distinguish
    // global variables. Symbol indices are dense and stable during these passes.
    class global_variables {
        mutable std::vector<bool> members;

    public:
        bool contains(const compilation_unit_result& file, std::size_t index) const {
            if (members.empty()) {
                members.resize(file.symbols.size());
                const auto& tree = file.syntax.tree;
                for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                    if (!std::holds_alternative<variable_declaration>(tree[node].value)) continue;
                    if (auto id = file.symbol_for(node)) members[id->index] = true;
                }
            }
            return members[index];
        }
    };

    // Route a transfer at the point it occurs. Later operands in the
    // containing expression do not contribute to the state at the exit.
    template<class State>
    struct transfer_frame {
        const control_flow_graph& graph;
        const transfer_frame* outer;
        std::function<void(block_id, const State&)> enqueue;

        void send(node_id statement, const State& path) const {
            for (auto* current = this; current; current = current->outer) {
                if (const auto* exit = current->graph.transfer(statement)) {
                    current->enqueue(*exit->target, path);
                    return;
                }
            }
        }
    };

    // Follow only the values that can reach the result. Tests, guards and
    // intermediate statements can read unrelated objects on the same path.
    template<typename Visit>
    bool visit_alternatives(const compilation_unit_result& file, node_id node, const syntax_value& syntax, Visit visit) {
        if (const auto* select = std::get_if<match_statement>(&syntax)) {
            for (const auto& arm : select->arms) visit(arm.body);
            if (select->fallback) visit(*select->fallback);
        } else if (std::holds_alternative<control_expression>(syntax)) {
            if (const auto* graph = file.flow_for(node))
                for (const auto& block : graph->blocks)
                    if (block.reachable) block.for_each_result(visit);
        } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
            visit(attempt->body);
            for (const auto& arm : attempt->handlers) visit(arm.body);
        } else if (const auto* op = std::get_if<binary_expression>(&syntax); op && op->operation == token_kind::coalesce) {
            visit(op->left);
            visit(op->right);
        } else return false;
        return true;
    }
}
