#pragma once

#include <code_analysis/parser/syntax_tree.h>

#include <cstdint>
#include <string_view>

namespace mamba {
    // error propagates a failed type lookup. It is never a source-level type.
    enum class type_symbol : std::size_t { integer, boolean, string, real, void_type, error };

    // Values after the built-in range index the compilation's enum declarations.
    constexpr bool is_enum_type(type_symbol type) { return type > type_symbol::error; }
    constexpr std::size_t first_enum_type = static_cast<std::size_t>(type_symbol::error) + 1;

    // Operand encoding of the portable fence instruction.
    enum class fence_order : std::int32_t { relaxed, acquire, release, acquire_release, sequentially_consistent };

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
