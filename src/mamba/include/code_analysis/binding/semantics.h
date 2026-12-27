#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // Qualifiers of the selected storage, independent of the mutability of
    // a pointer used to reach it. No value means the expression has no place.
    std::optional<unsigned> storage_qualifiers(const symbol& binding, std::span<const syntax_node> nodes);
    std::optional<unsigned> storage_qualifiers(const compilation_context& context, const compilation_unit_result& file, std::span<const syntax_node> nodes, node_id node, bool writing_bits = false);

    argument_origin forwarding_origin(const compilation_context& context, const compilation_unit_result& file, node_id node);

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

    // Source reads for which every incoming path proves the binding present.
    struct file_semantics;
    std::set<std::size_t> present_reads(const file_semantics& target, std::span<const syntax_node> nodes, std::size_t first, node_id through, std::map<std::size_t, node_id>& type_tests);

    // A descriptor refers to compiler declarations. Only ordinary properties
    // and operations selected from it can enter a run-time expression.
    struct reflection_value {
        using kind = reflection_kind;
        kind category = kind::type;
        type_symbol owner = type_symbol::error;
        std::size_t index = 0;
        symbol_id function{};
        std::vector<reflection_value> items{};
        bool implicit_constructor = false;
        constant_value constant{};
        lifetime_operation operation = lifetime_operation::copy;
    };

    inline const native_type_declaration* annotation_definition(const compilation_context& context, type_symbol type) {
        if (!is_struct_type(type)) return nullptr;
        const auto& record = context.declarations.native_definition(type);
        const auto& node = context.files[record.file_index].syntax.tree[node_id{ record.node_index }];
        const auto* declaration = std::get_if<native_type_declaration>(&node.value);
        return declaration && declaration->is_annotation ? declaration : nullptr;
    }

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
        enum class binding_mode { normal, requirement, constraint, alias };
        binding_mode mode = binding_mode::normal;
        bool probing() const { return mode == binding_mode::requirement; }
        // A constexpr branch can bind a prefix of a function before the
        // rest of its body is available. Retain only selected return sites.
        std::unordered_map<std::size_t, std::vector<node_id>> pending_returns{};
        // An ambiguous path or subscript resolved as a type has no value nodes to bind.
        std::unordered_map<std::size_t, std::size_t> layout_type_ranges{};
        // A local with inferred type might be a receiver function at a dot call.
        std::unordered_map<std::size_t, symbol_id> receiver_candidates{};
        // Include failed lookups so a newly visible overload invalidates its callers.
        std::set<std::string> operator_lookups{};
        std::unordered_map<std::size_t, reflection_value> reflections{};

        void record_reflection(node_id id, reflection_value value) {
            file.reflection_kinds.insert_or_assign(id.index, value.category);
            reflections.insert_or_assign(id.index, std::move(value));
        }

        bound_expression common_return_type(std::span<const bound_expression> values) const;
        type_symbol bind_initializer(std::optional<type_symbol> owner, const substitutions& values);
        void bind_defaults(symbol_id function);
        bool argument_order(const call_expression& call, symbol_id id, std::vector<std::size_t>& order, bool diagnose);
        bool try_bind_integer_constant(std::span<const syntax_node> nodes, member_range member);
        void bind(std::span<const syntax_node> nodes, member_range member, const substitutions* bindings = nullptr,
                  std::optional<node_id> through = {});
    };
} // namespace mamba::detail
