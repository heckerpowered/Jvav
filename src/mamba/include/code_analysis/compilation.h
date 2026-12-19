#pragma once

#include <code_analysis/binding/expressions.h>
#include <code_analysis/binding/namespaces.h>
#include <code_analysis/binding/symbols.h>
#include <code_analysis/control_flow.h>
#include <code_analysis/parser/parser.h>

#include <functional>
#include <map>
#include <unordered_map>

namespace mamba {
    enum class diagnostic_severity { error, warning };

    struct binding_diagnostic {
        source_span span;
        std::string message;
        diagnostic_severity severity = diagnostic_severity::error;
    };

    struct compilation_unit_result {
        parse_result syntax;
        std::vector<symbol> symbols;
        std::vector<binding_diagnostic> binding_diagnostics;

        // Declaration, name and call nodes map to the same symbol identity.
        // A missing entry denotes an unresolved name or a node without a symbol.
        std::unordered_map<std::size_t, symbol_id> bindings;

        namespace_scope scope;

        void warn_qualified_name(source_span span, std::string_view name);

        // Indexed by syntax node. Statements have no expression entry.
        // Expressions with no known result type use type_symbol::error.
        std::vector<std::optional<bound_expression>> expressions;

        // A valid break or continue maps to the innermost enclosing loop.
        std::unordered_map<std::size_t, node_id> loop_targets;

        // Only functions with bodies have graphs. The compilation unit root owns the
        // graph of top-level statements when the file has any.
        std::unordered_map<std::size_t, control_flow_graph> control_flow;

        [[nodiscard]] const control_flow_graph* flow_for(node_id owner) const {
            const auto found = control_flow.find(owner.index);
            return found == control_flow.end() ? nullptr : &found->second;
        }

        [[nodiscard]] const bound_expression* expression_for(node_id node) const {
            if (node.index >= expressions.size() || !expressions[node.index]) {
                return nullptr;
            }
            return &*expressions[node.index];
        }

        [[nodiscard]] std::optional<symbol_id> symbol_for(node_id node) const {
            const auto found = bindings.find(node.index);
            if (found == bindings.end()) {
                return std::nullopt;
            }
            return found->second;
        }
    };

    struct diagnostic_view {
        source_span span;
        std::string_view description;
        diagnostic_severity severity = diagnostic_severity::error;
    };

    // Ordered by byte offset, then phase. Descriptions borrow the unmodified result.
    [[nodiscard]] std::vector<diagnostic_view> diagnostics_for(const compilation_unit_result& result);

    struct compilation_context {
        // Callees precede callers. A recursive edge to a later entry keeps its call.
        std::vector<symbol_id> inline_order;
        declaration_index declarations;
        std::vector<compilation_unit_result> files;
        std::map<std::string, symbol_id, std::less<>> functions;

        [[nodiscard]] const symbol& operator[](symbol_id id) const {
            return files.at(id.file_index).symbols.at(id.index);
        }

        // Recognize a transparent one-argument forwarder by its resolved body.
        // No library function name implies permission to bypass user code.
        [[nodiscard]] bool is_fence_call(symbol_id id) const;

        // The declaration lives in the defining file, even for a cross-file call.
        [[nodiscard]] const function_declaration& function_syntax(symbol_id id) const {
            const auto& function = std::get<function_symbol>((*this)[id].value);
            return std::get<function_declaration>(files[id.file_index].syntax.tree[function.declaration].value);
        }

        [[nodiscard]] std::optional<symbol_id> find_function(std::string_view name) const {
            const auto found = functions.find(name);
            if (found == functions.end()) {
                return std::nullopt;
            }
            return found->second;
        }
    };

    // Borrow immutable files until return. The context owns symbols, syntax and
    // diagnostics in input order. Source spans still refer to the original bytes.
    // Functions participate in compilation-wide lookup. Variables are file-local.
    [[nodiscard]] compilation_context analyze_sources(
        std::span<const std::string_view> sources, lexer_options options = {});
    [[nodiscard]] compilation_context analyze_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language);
} // namespace mamba
