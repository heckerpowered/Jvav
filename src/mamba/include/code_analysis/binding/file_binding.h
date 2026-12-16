#pragma once

#include <code_analysis/flow/lowering.h>
#include <code_analysis/binding/purity.h>
#include <code_analysis/binding/scope.h>

namespace mamba::detail {
    // One writer per file. A completed member can refer to earlier globals,
    // itself, or a function whose declaration has not arrived yet.
    struct file_binding {
        file_binding(file_semantics semantics, file_effects& effects) : semantics(semantics), effects(effects) {}

        file_semantics semantics;
        file_effects& effects;
        scope globals;
        std::vector<symbol_id> functions;
        std::unordered_map<std::string_view, std::vector<node_id>> pending_calls;
        std::size_t next_member_start = 0;
        std::vector<member_range> deferred_members;

        void bind_member(std::size_t index, node_id member, std::span<const syntax_node> nodes);
        void finish();

        void analyze_member(std::span<const syntax_node> nodes, member_range member) {
            const auto* function = std::get_if<function_declaration>(&nodes[member.root.index].value);
            if (function && function->external()) return;

            semantics.bind(nodes, member);
            if (!function) return;

            lower_function(semantics.file, nodes, member.root);
            effects.collect(semantics.file, nodes, member);
        }

        void bind_deferred_members(std::span<const syntax_node> nodes) {
            for (const auto member : deferred_members) {
                analyze_member(nodes, member);
            }
            deferred_members.clear();
        }
    };

    void publish_functions(compilation_context& context, std::span<const symbol_id> functions, bool diagnose_duplicates = true);
} // namespace mamba::detail
