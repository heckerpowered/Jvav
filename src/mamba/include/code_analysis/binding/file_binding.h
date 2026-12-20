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
        std::map<std::string, std::vector<node_id>, std::less<>> pending_calls;
        std::size_t next_member_start = 0;
        std::vector<member_range> deferred_members;
        std::vector<member_range> machine_members;
        std::vector<member_range> template_members;
        std::vector<symbol_id> functions_with_defaults;
        void bind_default_bodies(symbol_id function, const substitutions* bindings);

        symbol_id declare_instance(symbol_id origin, std::string name, const substitutions& bindings);
        void bind_instance(symbol_id instance, member_range member, const substitutions& bindings);
        void resolve_calls();

        bool waiting_for_types = false;
        bool waiting_for_global_lookup = false;
        void bind_parsed_member(std::size_t index, node_id member, std::span<const syntax_node> nodes);
        void bind_remaining(std::size_t index);
        void finish();
        void bind_machine_members() {
            for (const auto member : machine_members) analyze_member(semantics.file.syntax.tree.nodes, member);
        }

        void analyze_member(std::span<const syntax_node> nodes, member_range member) {
            const auto* function = std::get_if<function_declaration>(&nodes[member.root.index].value);
            if (function && !function->body()) return;

            semantics.bind(nodes, member);
            if (function) lower_member(nodes, member);
        }

        void lower_member(std::span<const syntax_node> nodes, member_range member) {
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

    void infer_receivers(compilation_context& context);
    void bind_heap_provider(compilation_context& context);
    void bind_loop_specializations(compilation_context& context, const std::function<std::string_view(std::size_t)>& source);
    void finish_bindings(std::span<file_binding*> files);
    void publish_constants(compilation_context& context, std::size_t index, bool diagnose_duplicates = true);
    void publish_functions(compilation_context& context, std::span<const symbol_id> functions, bool diagnose_duplicates = true);
} // namespace mamba::detail
