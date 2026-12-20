#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // Check the extent separately from folding the elements. An initializer
    // can have observable side effects even when its length is known.
    std::optional<std::size_t> known_length(const compilation_context& context, const function_body& file, std::span<const syntax_node> nodes, node_id array);
    std::optional<binding_diagnostic> array_bounds_error(const compilation_context& context, const function_body& file, std::span<const syntax_node> nodes, const subscript_expression& item);

    // A completed member occupies consecutive postorder nodes, ending at root.
    struct member_range {
        std::size_t first;
        node_id root;
    };

    class template_registry;
    struct substitutions;

    struct file_semantics {
        compilation_context& context;
        compilation_unit_result& file;
        std::string_view source;

        // Limit retained concatenations to one extra copy of the input.
        // Repeated uses of a val can otherwise double the length at each step.
        std::size_t remaining_concat_bytes = source.size();

        // Only unshadowed names can reach instruction overload resolution.
        std::unordered_map<std::size_t, std::span<const machine::instruction_form>> instruction_candidates;

        template_registry* templates = nullptr;
        enum class binding_mode { normal, requirement, constraint };
        binding_mode mode = binding_mode::normal;
        bool probing() const { return mode == binding_mode::requirement; }
        // A constexpr branch can bind a prefix of a function before the
        // rest of its body is available. Retain only selected return sites.
        std::unordered_map<std::size_t, std::vector<node_id>> pending_returns{};
        // An ambiguous path or subscript resolved as a type has no value nodes to bind.
        std::unordered_map<std::size_t, std::size_t> layout_type_ranges{};
        void bind_defaults(symbol_id function);
        void bind(std::span<const syntax_node> nodes, member_range member, const substitutions* bindings = nullptr,
                  std::optional<node_id> through = {});
    };
} // namespace mamba::detail
