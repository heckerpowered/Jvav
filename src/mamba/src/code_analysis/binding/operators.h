#pragma once

#include <mamba/code_analysis/binding/expressions.h>

namespace mamba::detail {
    [[nodiscard]] std::optional<implicit_conversion> conversion_to(type_symbol from, type_symbol to) noexcept;

    [[nodiscard]] std::optional<bound_operator> bind_unary(token_kind operation, type_symbol operand) noexcept;
    [[nodiscard]] std::optional<bound_operator> bind_binary(token_kind operation, type_symbol left, type_symbol right) noexcept;
    [[nodiscard]] token_kind compound_operation(token_kind assignment) noexcept;

    [[nodiscard]] constant_value fold_unary(token_kind operation, const constant_value& operand);
    [[nodiscard]] constant_value fold_binary(token_kind operation, const constant_value& left,
                                             const constant_value& right, std::size_t& remaining_concat_bytes);
} // namespace mamba::detail
