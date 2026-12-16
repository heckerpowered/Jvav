#include <code_analysis/binding/operators.h>

#include <cmath>
#include <limits>

namespace mamba::detail {
    namespace {
        using enum token_kind;

        // Keep an operation for runtime evaluation when its result cannot be
        // represented. Widen before arithmetic, including negation of INT_MIN.
        constant_value checked_integer(std::int64_t value) {
            if (value < std::numeric_limits<std::int32_t>::min() || value > std::numeric_limits<std::int32_t>::max()) {
                return {};
            }
            return static_cast<std::int32_t>(value);
        }

        constant_value checked_real(double value) {
            if (!std::isfinite(value)) {
                return {};
            }
            return value;
        }

        template<typename T>
        constant_value compare(token_kind operation, const T& left, const T& right) {
            switch (operation) {
                case double_equals: return left == right;
                case bang_equals: return left != right;
                case less: return left < right;
                case less_equals: return left <= right;
                case greater: return left > right;
                case greater_equals: return left >= right;
                default: return {};
            }
        }

        constant_value fold(token_kind operation, std::int32_t left, std::int32_t right) {
            const auto wide = static_cast<std::int64_t>(left);
            switch (operation) {
                case plus: return checked_integer(wide + right);
                case minus: return checked_integer(wide - right);
                case star: return checked_integer(wide * right);
                case slash:
                    if (right == 0) return {};
                    return checked_integer(wide / right);
                case ampersand: return left & right;
                case token_kind::pipe: return left | right;
                case hat: return left ^ right;
                default: return compare(operation, left, right);
            }
        }

        constant_value fold(token_kind operation, double left, double right) {
            switch (operation) {
                case plus: return checked_real(left + right);
                case minus: return checked_real(left - right);
                case star: return checked_real(left * right);
                case slash:
                    if (right == 0.0) return {};
                    return checked_real(left / right);
                default: return compare(operation, left, right);
            }
        }

        constant_value fold(token_kind operation, bool left, bool right) {
            switch (operation) {
                case ampersand:
                case double_ampersand: return left && right;
                case token_kind::pipe:
                case double_pipe: return left || right;
                case hat: return left != right;
                default: return compare(operation, left, right);
            }
        }

        constant_value fold(token_kind operation, const std::string& left, const std::string& right,
                            std::size_t& remaining_concat_bytes) {
            if (operation != plus) return compare(operation, left, right);
            if (left.size() > remaining_concat_bytes || right.size() > remaining_concat_bytes - left.size()) {
                return {};
            }
            auto result = std::make_shared<const std::string>(left + right);
            remaining_concat_bytes -= result->size();
            return result;
        }
    } // namespace

    constant_value fold_unary(token_kind operation, const constant_value& operand) {
        if (operation == plus) return operand;
        if (const auto* value = std::get_if<std::int32_t>(&operand)) {
            if (operation == minus) return checked_integer(-static_cast<std::int64_t>(*value));
            if (operation == tilde) return ~*value;
        }
        if (const auto* value = std::get_if<double>(&operand)) {
            if (operation == minus) return -*value;
        }
        if (const auto* value = std::get_if<bool>(&operand)) {
            if (operation == bang) return !*value;
        }
        return {};
    }

    constant_value fold_binary(token_kind operation, const constant_value& left, const constant_value& right,
                               std::size_t& remaining_concat_bytes) {
        // Only a known left operand can skip an effectful right operand.
        // In particular, f() && false must still call f().
        if (const auto* condition = std::get_if<bool>(&left)) {
            if (operation == double_ampersand && !*condition) return false;
            if (operation == double_pipe && *condition) return true;
        }
        if (left.index() != right.index()) return {};

        if (const auto* value = std::get_if<std::int32_t>(&left)) return fold(operation, *value, std::get<std::int32_t>(right));
        if (const auto* value = std::get_if<double>(&left)) return fold(operation, *value, std::get<double>(right));
        if (const auto* value = std::get_if<bool>(&left)) return fold(operation, *value, std::get<bool>(right));
        if (const auto* value = std::get_if<constant_string>(&left)) {
            return fold(operation, **value, *std::get<constant_string>(right), remaining_concat_bytes);
        }
        return {};
    }
} // namespace mamba::detail
