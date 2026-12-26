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
        std::vector<symbol_id> constants;
        std::map<std::string, std::vector<node_id>, std::less<>> pending_calls;
        // A dotted call may start with a constant from a later import.
        struct qualified_receiver {
            node_id root;
            node_id receiver;
            source_span prefix;
            source_span member;
            instruction_kind instruction;
        };
        std::unordered_map<std::size_t, qualified_receiver> qualified_receivers;
        std::unordered_map<std::size_t, node_id> lambda_lookups;
        std::size_t next_member_start = 0;
        std::vector<member_range> deferred_members;
        std::set<std::size_t> constant_bodies;
        void expand_body(member_range member);
        std::unordered_map<std::size_t, member_range> pending_results;
        std::vector<member_range> machine_members;
        std::vector<member_range> template_members;
        std::vector<symbol_id> functions_with_defaults;
        void bind_default_bodies(symbol_id function, const substitutions* bindings);

        symbol_id declare_instance(symbol_id origin, std::string name, const substitutions& bindings);
        void bind_instance(symbol_id instance, member_range member, const substitutions& bindings);
        void resolve_calls();

        bool waiting_for_types = false;
        // In completion dependencies the caller needs signatures. Bodies
        // with inferred results or compile-time evaluation are still needed.
        bool signatures_only = false;
        void bind_parsed_member(std::size_t index, node_id member, std::span<const syntax_node> nodes);
        void declare_for_alias(member_range member);
        void bind_remaining(std::size_t index, const std::function<bool(member_range)>& reuse_body = {});
        void finish();
        void bind_machine_members() {
            for (const auto member : machine_members) analyze_member(semantics.file.syntax.tree.nodes, member);
        }

        void analyze_member(std::span<const syntax_node> nodes, member_range member) {
            const auto* function = std::get_if<function_declaration>(&nodes[member.root.index].value);
            if (function && !function->body()) return;
            if (!pending_results.empty())
                if (const auto id = semantics.file.symbol_for(member.root)) pending_results.erase(id->index);

            if (constant_bodies.erase(member.root.index)) {
                expand_body(member);
                return;
            }
            const bool lower = function != nullptr;
            semantics.bind(nodes, member);
            // An inferred callee can append template instances to the file.
            // A streaming binder still uses the parser's original span.
            if (lower) {
                if (!semantics.file.syntax.tree.nodes.empty()) nodes = semantics.file.syntax.tree.nodes;
                lower_member(nodes, member);
            }
        }

        void lower_member(std::span<const syntax_node> nodes, member_range member) {
            lower_function(semantics.file, nodes, member.root);
            effects.collect(semantics.context, semantics.file, nodes, member);
        }
    };

    void infer_receivers(compilation_context& context);
    void bind_heap_provider(compilation_context& context);
    void bind_native_imports(compilation_context& context, const std::set<std::size_t>& index_only = {});
    void bind_loop_specializations(compilation_context& context, const std::function<std::string_view(std::size_t)>& source, std::span<const symbol_id> batches);
    // Null slots are reused incremental files. Publish each completed batch before the next barrier.
    void bind_files(std::span<file_binding*> files, std::size_t worker_count, const std::function<void(std::span<file_binding*>)>& publish = {});
    void finish_bindings(std::span<file_binding*> files, template_registry& templates, std::size_t worker_count = 0);
    void append_overload_type(std::string& name, const declaration_index& declarations, type_symbol type);
    void publish_symbols(compilation_context& context, std::span<file_binding*> files, std::size_t worker_count);
    void publish_constants(compilation_context& context, std::span<const symbol_id> constants, bool diagnose_duplicates = true);
    void publish_functions(compilation_context& context, std::span<const symbol_id> functions, std::string_view source, bool diagnose_duplicates = true);
} // namespace mamba::detail
