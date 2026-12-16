#pragma once

#include <mamba/code_analysis/parser/syntax_tree.h>

#include <string_view>

namespace mamba {
    // error propagates a failed type lookup. It is never a source-level type.
    enum class type_symbol { integer, boolean, string, real, void_type, error };

    struct builtin_type {
        std::string_view name;
        type_symbol type;
    };

    inline constexpr builtin_type builtin_types[] = {
        { "int", type_symbol::integer },
        { "bool", type_symbol::boolean },
        { "string", type_symbol::string },
        { "double", type_symbol::real },
        { "void", type_symbol::void_type }
    };

    [[nodiscard]] constexpr type_symbol lookup_type(std::string_view name) noexcept {
        for (const auto& builtin : builtin_types) {
            if (builtin.name == name) {
                return builtin.type;
            }
        }
        return type_symbol::error;
    }

    [[nodiscard]] inline type_symbol type_of(const literal_expression& literal) noexcept {
        if (std::holds_alternative<std::uint64_t>(literal.value)) return type_symbol::integer;
        if (std::holds_alternative<bool>(literal.value)) return type_symbol::boolean;
        return type_symbol::string;
    }
} // namespace mamba
