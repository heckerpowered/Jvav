#pragma once

#include <code_analysis/binding/expressions.h>

namespace mamba::detail {
    [[nodiscard]] std::optional<implicit_conversion> conversion_to(type_symbol from, type_symbol to) noexcept;

    [[nodiscard]] std::optional<bound_operator> bind_unary(token_kind operation, type_symbol operand) noexcept;
    [[nodiscard]] std::optional<bound_operator> bind_binary(token_kind operation, type_symbol left, type_symbol right) noexcept;
    [[nodiscard]] token_kind compound_operation(token_kind assignment) noexcept;

    [[nodiscard]] bound_expression bind_large_integer(std::string_view spelling);
    [[nodiscard]] constant_value fold_integer(token_kind op, const sized_integer& left, const sized_integer& right);
    [[nodiscard]] constant_value fold_integer(token_kind op, const sized_integer& operand);
    constexpr bool is_shift(token_kind op) { return op == token_kind::shift_left || op == token_kind::shift_right; }

    [[nodiscard]] constant_value fold_shift(token_kind op, const constant_value& left, const constant_value& right);
    [[nodiscard]] constant_value fold_text(instruction_kind op, type_symbol source, const constant_value& text,
                                           const constant_value& first = {}, const constant_value& end = {});
    [[nodiscard]] constant_value fold_text_unit(type_symbol text, const constant_value& value, const constant_value& index);
    [[nodiscard]] constant_value fold_length(const constant_value& array);
    [[nodiscard]] constant_value fold_subscript(const constant_value& array, const constant_value& index);
    [[nodiscard]] constant_value fold_integer_cast(const constant_value& value, type_symbol type, unsigned offset);
    [[nodiscard]] constant_value fold_unary(const bound_operator& op, const constant_value& operand);
    [[nodiscard]] constant_value fold_binary(token_kind operation, const constant_value& left,
                                             const constant_value& right, std::size_t& remaining_concat_bytes);
} // namespace mamba::detail
