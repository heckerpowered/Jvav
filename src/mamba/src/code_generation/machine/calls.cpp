#include <code_analysis/compilation.h>
#include <code_generation/machine/calls.h>
#include <messages.h>

#include <bit>
#include <limits>
#include <stdexcept>

namespace mamba::machine {
    type_symbol register_type(type_symbol type) {
        if (type == type_symbol::real) return type;
        if (type == type_symbol::boolean || is_enum_type(type)) return integer_type(32, true);
        if (is_pointer(type) || is_function_pointer(type) || type == type_symbol::null_pointer) return usize_type;
        switch (integer_width(type)) {
            case 8: case 16: return integer_type(32, is_unsigned_integer(type));
            case 32: case 64: return type;
            default: return type_symbol::error;
        }
    }

    std::vector<type_symbol> value_components(const compilation_context& context, type_symbol type) {
        // This calling convention is private to the generated object. Text
        // backed by a literal or a non-owning range travels as address + bytes.
        if (is_text(type)) return { usize_type, usize_type };
        if (!is_struct_type(type)) {
            const auto scalar = register_type(context.declarations.representation(type));
            if (scalar == type_symbol::error) return {};
            return { scalar };
        }
        // Inline records contribute their scalar leaves in declaration order.
        // Union views alias each other and must stay in memory.
        const auto& record = context.declarations.native_definition(type);
        if (record.is_union) return {};
        std::vector<type_symbol> components;
        for (const auto& [name, field] : record.fields) {
            if (is_fixed_array(field)) return {};
            if (is_struct_type(field)) {
                const auto nested = value_components(context, field);
                // Bound expansion of repeated nested types by the frame limit.
                if (nested.empty() || components.size() + nested.size() > 256) return {};
                components.insert(components.end(), nested.begin(), nested.end());
                continue;
            }
            const auto scalar = register_type(context.declarations.representation(field));
            if (scalar == type_symbol::error) return {};
            // The private record convention returns every component through
            // a general register. Preserve the bits of a floating field.
            components.push_back(scalar == type_symbol::real ? integer_type(64, true) : scalar);
        }
        return components;
    }

    argument_layout classify_arguments(const encoder& metadata, const language_pack& language, std::span<const type_symbol> types) {
        auto align = [&](unsigned bytes, unsigned alignment) {
            if (!std::has_single_bit(alignment) || bytes > std::numeric_limits<unsigned>::max() - (alignment - 1)) {
                throw std::invalid_argument(language(msg::machine_call_layout, "alignment"));
            }
            return (bytes + alignment - 1) & ~(alignment - 1);
        };
        const unsigned limits[] = { metadata.property("argument_register_count", { 0 }), metadata.property("argument_register_count", { 1 }) };
        unsigned next[] = { 0, 0 };
        argument_layout layout;
        for (const auto type : types) {
            const bool floating = type == type_symbol::real;
            const auto bits = floating ? 64u : integer_width(type);
            const auto position = next[floating]++;
            auto& argument = layout.locations.emplace_back(position, bits, 0u, floating);
            if (position < limits[floating]) continue;
            const auto bytes = metadata.property("argument_size", { bits });
            const auto alignment = metadata.property("argument_alignment", { bits });
            argument.stack_offset = align(layout.stack_bytes, alignment);
            if (bytes < (bits + 7) / 8 || bytes > std::numeric_limits<unsigned>::max() - argument.stack_offset) {
                throw std::invalid_argument(language(msg::machine_call_layout, "argument_size"));
            }
            layout.stack_bytes = argument.stack_offset + bytes;
        }
        layout.stack_bytes = align(layout.stack_bytes, metadata.property("stack_alignment"));
        return layout;
    }

    object_builder::object_builder(const compilation_context& context) : context(context) {
        for (const auto id : context.inline_order) inline_order.emplace(context.linkage_name(id), inline_order.size());
    }

    bool object_builder::inline_call(symbol_id caller, symbol_id callee) const {
        const auto policy = context.function_syntax(callee).inlining;
        if (policy != inline_policy::preferred) return policy == inline_policy::required;
        // Recursive groups are ordered with required edges first. Leave the
        // preferred back edge as a call regardless of the chosen entry point.
        const auto child = inline_order.find(context.linkage_name(callee));
        if (child == inline_order.end()) return false;
        const auto parent = inline_order.find(context.linkage_name(caller));
        return parent == inline_order.end() || child->second < parent->second;
    }

    std::string object_builder::reference(symbol_id function, std::size_t instance) {
        if (context.function_syntax(function).external()) return std::string(context.external_name(function));
        if (requested.emplace(context.linkage_name(function), instance).second) pending.push_back({ function, instance });
        if (function == wrapped_body && instance == 0) return ".jvav.entry.body";
        return context.runtime_name(function, instance);
    }

    void object_builder::discard_references_since(std::size_t first) {
        while (pending.size() > first) {
            const auto [function, instance] = pending.back();
            requested.erase({ context.linkage_name(function), instance });
            pending.pop_back();
        }
    }
}
