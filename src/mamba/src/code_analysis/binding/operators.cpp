#include <code_analysis/binding/operators.h>

namespace mamba::detail {
    using enum token_kind;
    using enum type_symbol;

    std::optional<implicit_conversion> conversion_to(type_symbol from, type_symbol to) noexcept {
        if (from == to) return implicit_conversion::identity;
        if (from == integer && to == real) return implicit_conversion::integer_to_double;
        return std::nullopt;
    }

    std::optional<bound_operator> bind_unary(token_kind operation, type_symbol operand) noexcept {
        switch (operation) {
            case plus:
            case minus:
                if (operand == integer || operand == real) return bound_operator{ operation, operand, operand };
                break;
            case tilde:
                if (operand == integer) return bound_operator{ operation, integer, integer };
                break;
            case bang:
                if (operand == boolean) return bound_operator{ operation, boolean, boolean };
                break;
            default: break;
        }
        return std::nullopt;
    }

    std::optional<bound_operator> bind_binary(token_kind operation, type_symbol left, type_symbol right) noexcept {
        // The only mixed pair with a common operand type is int and double.
        if (left == error || right == error || left == void_type || right == void_type) {
            return std::nullopt;
        }
        auto operand = left;
        if (conversion_to(left, right)) {
            operand = right;
        } else if (!conversion_to(right, left)) {
            return std::nullopt;
        }

        const bool numeric = operand == integer || operand == real;
        switch (operation) {
            case plus:
                if (operand == string) return bound_operator{ plus, string, string };
                [[fallthrough]];
            case minus:
            case star:
            case slash:
                if (numeric) return bound_operator{ operation, operand, operand };
                break;

            case ampersand:
            case token_kind::pipe:
            case hat:
                if (operand == integer || operand == boolean) return bound_operator{ operation, operand, operand };
                break;
            case double_ampersand:
            case double_pipe:
                if (operand == boolean) return bound_operator{ operation, boolean, boolean };
                break;

            case double_equals:
            case bang_equals:
                return bound_operator{ operation, operand, boolean };
            case less:
            case less_equals:
            case greater:
            case greater_equals:
                if (numeric) return bound_operator{ operation, operand, boolean };
                break;
            default: break;
        }
        return std::nullopt;
    }

    token_kind compound_operation(token_kind assignment) noexcept {
        switch (assignment) {
            case plus_equals: return plus;
            case minus_equals: return minus;
            case star_equals: return star;
            case slash_equals: return slash;
            case ampersand_equals: return ampersand;
            case pipe_equals: return token_kind::pipe;
            case hat_equals: return hat;
            default: return bad_token;
        }
    }
} // namespace mamba::detail
