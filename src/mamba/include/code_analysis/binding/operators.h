#pragma once

#include <code_analysis/binding/expressions.h>

namespace mamba {
    struct declaration_index;
}

namespace mamba::detail {
    // Stable linkage names also delimit the overloadable subset of the grammar.
    constexpr std::string_view operator_name(token_kind op, std::size_t arity) {
        using enum token_kind;
        if (op == index_get && arity >= 2) return "get";
        if (op == index_set && arity >= 3) return "set";
        if (op == call_operator && arity >= 1) return "call";
        if (arity == 1) {
            switch (op) {
                case await_expression: return "await";
                case conversion_operator: return "convert";
                case increment_operator: return "inc";
                case decrement_operator: return "dec";
                case star: return "deref";
                case plus: return "positive";
                case minus: return "negative";
                case tilde: return "complement";
                case bang: return "not";
                default: return {};
            }
        }
        if (arity != 2) return {};
        switch (op) {
            case plus: return "add";
            case minus: return "sub";
            case star: return "mul";
            case slash: return "div";
            case percent: return "rem";
            case ampersand: return "and";
            case token_kind::pipe: return "or";
            case hat: return "xor";
            case shift_left: return "shl";
            case shift_right: return "shr";
            case double_equals: return "eq";
            case bang_equals: return "ne";
            case less: return "lt";
            case less_equals: return "le";
            case greater: return "gt";
            case greater_equals: return "ge";
            case three_way: return "cmp";
            case plus_equals: return "add_assign";
            case minus_equals: return "sub_assign";
            case star_equals: return "mul_assign";
            case slash_equals: return "div_assign";
            case percent_equals: return "rem_assign";
            case ampersand_equals: return "and_assign";
            case pipe_equals: return "or_assign";
            case hat_equals: return "xor_assign";
            case shift_left_equals: return "shl_assign";
            case shift_right_equals: return "shr_assign";
            default: return {};
        }
    }

    inline std::string operator_key(token_kind op, std::size_t arity) {
        return std::string("$operator_").append(operator_name(op, arity));
    }

    [[nodiscard]] std::optional<implicit_conversion> conversion_to(type_symbol from, type_symbol to) noexcept;
    [[nodiscard]] std::optional<implicit_conversion> value_conversion(const declaration_index& types, type_symbol from, type_symbol to);

    [[nodiscard]] std::optional<bound_operator> bind_unary(token_kind operation, type_symbol operand) noexcept;
    [[nodiscard]] std::optional<bound_operator> bind_binary(token_kind operation, type_symbol left, type_symbol right) noexcept;
    [[nodiscard]] token_kind compound_operation(token_kind assignment) noexcept;

    bool expand_integer_range(const bound_expression& first, const bound_expression& last, bool inclusive, const std::function<bool(bound_expression)>& visit);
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
    [[nodiscard]] constant_value fold_checked_cast(const constant_value& value, type_symbol type);
    [[nodiscard]] constant_value fold_floating_cast(const constant_value& value, type_symbol type);
    [[nodiscard]] constant_value fold_bit_update(const bound_operator& field, const constant_value& storage, const constant_value& replacement);
    [[nodiscard]] constant_value fold_integer_cast(const constant_value& value, type_symbol type, unsigned offset);
    [[nodiscard]] constant_value fold_unary(const bound_operator& op, const constant_value& operand);
    [[nodiscard]] constant_value fold_unary(const bound_operator& op, const constant_value& operand, const declaration_index& declarations);
    [[nodiscard]] constant_value fold_binary(token_kind operation, const constant_value& left,
                                             const constant_value& right, std::size_t& remaining_concat_bytes);
} // namespace mamba::detail
