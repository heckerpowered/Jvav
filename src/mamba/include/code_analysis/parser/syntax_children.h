#pragma once

#include <code_analysis/parser/syntax_tree.h>

#include <type_traits>

namespace mamba::detail {
    // Inspect or remap child IDs without changing spans or declaration metadata.
    void visit_children(auto& syntax, auto move) {
        auto optional = [&](auto& id) { if (id) move(*id); };
        std::visit([&]<class Node>(Node& node) {
            using T = std::remove_const_t<Node>;
            if constexpr (std::is_same_v<T, function_declaration>) {
                for (auto& parameter : node.parameters) optional(parameter.default_value);
                for (auto& condition : node.contracts.conditions)
                    for (auto* term : { &condition.left, &condition.right })
                        if (auto* call = std::get_if<contract_call>(term)) move(call->expression);
                if constexpr (std::is_const_v<Node>) {
                    // An external declaration may have a read-only fallback body.
                    if (const auto* body = node.body()) move(*body);
                } else {
                    move(std::get<node_id>(node.implementation));
                }
            } else if constexpr (std::is_same_v<T, scalar_declaration>) {
                for (auto& id : node.reflected_operands) move(id);
            } else if constexpr (std::is_same_v<T, lambda_expression>) {
                move(node.declaration);
                move(node.body);
            } else if constexpr (std::is_same_v<T, block_statement>) {
                for (auto& id : node.statements) move(id);
            } else if constexpr (std::is_same_v<T, variable_declaration>) {
                move(node.initializer);
            } else if constexpr (std::is_same_v<T, match_statement>) {
                optional(node.subject);
                for (auto& arm : node.arms) {
                    for (auto& test : arm.tests) move(test);
                    for (auto& binding : arm.bindings) move(binding);
                    optional(arm.guard);
                    move(arm.body);
                }
                optional(node.fallback);
            } else if constexpr (std::is_same_v<T, if_statement>) {
                move(node.condition);
                move(node.then_branch);
                optional(node.else_branch);
            } else if constexpr (std::is_same_v<T, while_statement>) {
                move(node.condition);
                move(node.body);
            } else if constexpr (std::is_same_v<T, do_while_statement>) {
                move(node.body);
                move(node.condition);
            } else if constexpr (std::is_same_v<T, pack_iteration>) {
                optional(node.input);
                optional(node.limit);
                move(node.body);
            } else if constexpr (std::is_same_v<T, range_initializer>) {
                move(node.counter);
                move(node.limit);
            } else if constexpr (std::is_same_v<T, for_statement>) {
                move(node.initializer);
                move(node.condition);
                optional(node.last_iteration);
                move(node.update);
                move(node.body);
            } else if constexpr (std::is_same_v<T, control_expression>) {
                move(node.statement);
            } else if constexpr (std::is_same_v<T, return_statement> || std::is_same_v<T, break_statement>) {
                optional(node.expression);
            } else if constexpr (std::is_same_v<T, throw_statement> || std::is_same_v<T, expression_statement> ||
                                 std::is_same_v<T, parenthesized_expression>) {
                move(node.expression);
            } else if constexpr (std::is_same_v<T, try_expression>) {
                move(node.body);
                for (auto& handler : node.handlers) {
                    optional(handler.pattern);
                    for (auto& member : handler.alternatives) move(member);
                    optional(handler.binding);
                    optional(handler.saved);
                    optional(handler.guard);
                    optional(handler.resume);
                    move(handler.body);
                }
            } else if constexpr (std::is_same_v<T, unevaluated_expression>) {
                move(node.operand);
                optional(node.message);
            } else if constexpr (std::is_same_v<T, layout_expression>) {
                optional(node.operand);
            } else if constexpr (std::is_same_v<T, array_expression>) {
                for (auto& id : node.elements) move(id);
            } else if constexpr (std::is_same_v<T, subscript_expression>) {
                move(node.array);
                move(node.index);
                for (auto& index : node.additional) move(index);
            } else if constexpr (std::is_same_v<T, call_expression>) {
                for (auto& id : node.template_arguments) move(id);
                if (node.implicit_receiver) move(*node.implicit_receiver);
                for (auto& id : node.arguments) move(id);
            } else if constexpr (std::is_same_v<T, unary_expression>) {
                move(node.operand);
                if (node.interval) {
                    move(node.interval->begin);
                    move(node.interval->end);
                }
            } else if constexpr (std::is_same_v<T, binary_expression>) {
                move(node.left);
                move(node.right);
            } else if constexpr (std::is_same_v<T, assignment_expression>) {
                move(node.target);
                move(node.value);
                optional(node.compound_call);
            }
        }, syntax);
    }
} // namespace mamba::detail
