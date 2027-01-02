#pragma once

#include <code_analysis/compilation.h>

#include <functional>

namespace mamba::detail {
    // A val fixes the handle, but aliases can change elements after initialization.
    // Keep length facts separately from the initializer's element values.
    inline bool mutable_contents(const declaration_index& declarations, type_symbol type) {
        type = optional_base(type);
        while (is_array_type(type)) {
            type = optional_base(element_type(type));
            if (scalar_array_element(type)) return true;
        }
        return declarations.has_mutable_fields(type);
    }

    // An indirect call has no single declaration describing which input
    // supplies a returned reference field. Account for every possible source.
    inline void visit_indirect_sources(const declaration_index& declarations, const indirect_call& target, const call_expression& call, auto visit) {
        const auto type = declarations.callable_type(target.type);
        if (type == type_symbol::error) return;
        const auto& signature = declarations.signature(type);
        const auto offset = target.binding ? 0u : 1u;
        for (std::size_t i = 0; i < signature.parameters.size() && i + offset < call.arguments.size(); ++i) {
            const auto input = signature.parameters[i];
            if (is_class_type(input) || declarations.contains_reference(input))
                visit(call.arguments[i + offset], input);
        }
    }

    // A returned span or record of spans can refer to its input storage.
    inline bool span_view(const declaration_index& declarations, type_symbol type) {
        if (!is_struct_type(type) || !declarations.contains_pointer(type)) return false;
        if (declarations.span_pointer(type) != type_symbol::error) return true;
        const auto& record = declarations.native_definition(type);
        if (record.base != type_symbol::error || record.fields.empty()) return false;
        bool has_span = false;
        for (std::size_t i = 0; i < record.fields.size(); ++i) {
            const auto field = record.storage_type(i);
            if (!declarations.contains_pointer(field)) continue;
            if (!span_view(declarations, field)) return false;
            has_span = true;
        }
        return has_span;
    }

    // A val field keeps its original handle as long as the containing object
    // lives. A writable field or a computed result needs its own retained handle.
    inline std::optional<symbol_id> span_storage_owner(const compilation_context& context, const function_body& file, node_id node) {
        for (;;) {
            const auto& syntax = file.syntax.tree[node].value;
            if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                node = group->expression;
                continue;
            }
            if (std::holds_alternative<name_expression>(syntax)) {
                const auto id = file.symbol_for(node);
                if (!id) return {};
                // A view of a materialized constant refers to a temporary, even for a global name.
                const auto& binding = context[*id].value;
                if (const auto* param = std::get_if<parameter_symbol>(&binding); param && param->requires_constant) return {};
                if (const auto* var = std::get_if<variable_symbol>(&binding)) {
                    const auto& tree = context.files[id->file_index].syntax.tree;
                    const auto* decl = std::get_if<variable_declaration>(&tree[var->declaration].value);
                    if (decl && decl->requires_constant) return {};
                }
                return id;
            }
            const auto* member = std::get_if<unary_expression>(&syntax);
            if (member && (member->operation == token_kind::unwrap || member->operation == token_kind::safe_unwrap)) {
                node = member->operand;
                continue;
            }
            const auto* value = file.expression_for(node);
            if (!value || !value->operation || value->operation->operation != token_kind::dot) return {};
            const auto& field = *value->operation;
            if (!is_class_type(field.operand_type) ||
                context.declarations.native_definition(field.operand_type).access.at(field.field_index) != field_access::val) return {};
            if (std::holds_alternative<qualified_name_expression>(syntax)) return file.symbol_for(node);
            if (!member) return {};
            node = member->operand;
        }
    }

    // Only a reference or a transfer involving local storage needs to distinguish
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
