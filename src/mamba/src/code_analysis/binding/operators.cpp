#include <code_analysis/binding/operators.h>

namespace mamba::detail {
    using enum token_kind;
    using enum type_symbol;

    std::optional<implicit_conversion> conversion_to(type_symbol from, type_symbol to) noexcept {
        if (from == to) return implicit_conversion::identity;
        if (is_optional(to) && (from == null_pointer || from == element_type(to))) return implicit_conversion::optional_wrap;
        if (from == null_pointer && is_function_pointer(to)) return implicit_conversion::identity;
        if (is_text(from) && text_view(from) == to) return implicit_conversion::borrow_text;
        if (is_pointer(to) && (from == null_pointer ||
            (is_pointer(from) && !(qualifiers(from) & ~qualifiers(to)) &&
             (pointee(to) == pointee(from) || (pointee(to) == void_type && pointee(from) != object_type))))) return implicit_conversion::identity;
        if (from == single && to == real) return implicit_conversion::float_to_double;
        if (is_integer(from) && to == single && integer_width(from) <= 24u + !is_unsigned_integer(from)) return implicit_conversion::integer_to_float;
        if (is_integer(from) && to == real && integer_width(from) <= 53u + !is_unsigned_integer(from)) return implicit_conversion::integer_to_double;
        if (is_integer(from) && is_integer(to)) {
            if (is_unsigned_integer(to) && !is_unsigned_integer(from)) return std::nullopt;
            const auto sign_bit = is_unsigned_integer(from) != is_unsigned_integer(to);
            if (integer_width(from) + sign_bit <= integer_width(to)) return implicit_conversion::integer_width_change;
        }
        return std::nullopt;
    }

    std::optional<bound_operator> bind_unary(token_kind operation, type_symbol operand) noexcept {
        switch (operation) {
            case plus:
            case minus:
                if (is_integer(operand) || is_floating(operand)) return bound_operator{ operation, operand, operand };
                break;
            case tilde:
                if (is_integer(operand)) return bound_operator{ operation, operand, operand };
                break;
            case bang:
                if (operand == boolean) return bound_operator{ operation, boolean, boolean };
                break;
            default: break;
        }
        return std::nullopt;
    }

    std::optional<bound_operator> bind_binary(token_kind operation, type_symbol left, type_symbol right) noexcept {
        if (left == error || right == error || left == void_type || right == void_type || has_array_storage(left) || has_array_storage(right)) {
            return std::nullopt;
        }
        if (is_struct_type(left) || is_struct_type(right)) return std::nullopt;
        if (is_fixed_array(left) || is_fixed_array(right)) return std::nullopt;
        if (is_class_type(left) || is_class_type(right)) {
            if (operation != double_equals && operation != bang_equals) return std::nullopt;
            if (left == right)
                return bound_operator{ operation, left, boolean };
            return std::nullopt;
        }
        if (native_memory(left) || native_memory(right)) {
            const auto ptr = is_pointer(left) || is_function_pointer(left) ? left : right;
            const auto offset = is_pointer(left) ? right : left;
            if (is_pointer(ptr) && pointee(ptr) != void_type && is_integer(offset) &&
                (operation == plus || (operation == minus && ptr == left))) {
                return bound_operator{ operation, ptr, ptr, offset };
            }
            if (!conversion_to(left, right) && !conversion_to(right, left)) return std::nullopt;
            if (operation == double_equals || operation == bang_equals) return bound_operator{ operation, ptr, boolean };
            if (!is_pointer(left) || !is_pointer(right) || pointee(left) != pointee(right) || pointee(left) == void_type) return std::nullopt;
            if (operation == minus) return bound_operator{ operation, left, isize_type };
            if (operation == less || operation == less_equals || operation == greater || operation == greater_equals)
                return bound_operator{ operation, left, boolean };
            return std::nullopt;
        }
        if (is_machine_record(left) || is_machine_record(right)) return std::nullopt;
        if (is_shift(operation)) {
            if (!is_integer(left) || !is_integer(right)) return std::nullopt;
            return bound_operator{ operation, left, left, right };
        }
        auto operand = left;
        if (conversion_to(left, right)) {
            operand = right;
        } else if (!conversion_to(right, left)) {
            return std::nullopt;
        }

        const bool numeric = is_integer(operand) || is_floating(operand);
        switch (operation) {
            case plus:
                if (is_text(operand)) return bound_operator{ plus, operand, owning_string(operand) };
                [[fallthrough]];
            case minus:
            case star:
            case slash:
                if (numeric) return bound_operator{ operation, operand, operand };
                break;

            case percent:
                if (is_integer(operand)) return bound_operator{ operation, operand, operand };
                break;
            case ampersand:
            case token_kind::pipe:
            case hat:
                if (is_integer(operand) || operand == boolean) return bound_operator{ operation, operand, operand };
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
            case percent_equals: return percent;
            case shift_left_equals: return shift_left;
            case shift_right_equals: return shift_right;
            case ampersand_equals: return ampersand;
            case pipe_equals: return token_kind::pipe;
            case hat_equals: return hat;
            default: return bad_token;
        }
    }
} // namespace mamba::detail
