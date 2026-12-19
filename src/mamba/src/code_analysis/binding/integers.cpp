#include <code_analysis/binding/operators.h>

#include <boost/multiprecision/cpp_int.hpp>

namespace mamba {
    namespace {
        using boost::multiprecision::cpp_int;

        std::optional<cpp_int> integer_value(const constant_value& value) {
            if (const auto* n = std::get_if<std::int32_t>(&value)) return cpp_int(*n);
            if (const auto* n = std::get_if<sized_integer>(&value)) return cpp_int(n->decimal);
            return std::nullopt;
        }

        constant_value represent(cpp_int value, type_symbol type, bool arithmetic = false) {
            const auto bits = integer_width(type);
            const cpp_int modulus = cpp_int(1) << bits;
            const cpp_int limit = is_unsigned_integer(type) ? modulus : modulus >> 1;
            if (arithmetic) {
                value %= modulus;
                if (value < 0) value += modulus;
                if (value >= limit) value -= modulus;
            } else if (value < limit - modulus || value >= limit) {
                return {};
            }
            if (type == type_symbol::integer) return value.convert_to<std::int32_t>();
            return sized_integer{ type, value.str() };
        }
    }

    std::uint64_t sized_integer::low_bits() const {
        const cpp_int value(decimal);
        return (value & UINT64_MAX).convert_to<std::uint64_t>();
    }

    constant_value resize_integer(const constant_value& value, type_symbol target) {
        const auto n = integer_value(value);
        return n ? represent(*n, target) : constant_value{};
    }

    constant_value bound_expression::convert(const constant_value& value) const {
        if (conversion == implicit_conversion::integer_width_change) return resize_integer(value, integer_target);
        if (conversion == implicit_conversion::integer_to_double) {
            if (const auto* n = std::get_if<std::int32_t>(&value)) return static_cast<double>(*n);
            if (const auto* n = std::get_if<sized_integer>(&value)) return cpp_int(n->decimal).convert_to<double>();
        }
        return value;
    }

    namespace detail {
        bound_expression bind_large_integer(std::string_view spelling) {
            unsigned base = 10;
            if (spelling.starts_with("0x") || spelling.starts_with("0X")) base = 16;
            else if (spelling.starts_with("0b") || spelling.starts_with("0B")) base = 2;
            else if (spelling.size() > 1 && spelling.front() == '0' && spelling[1] <= '7') base = 8;
            if (base == 2 || base == 16) spelling.remove_prefix(2);

            cpp_int value = 0;
            for (char digit : spelling) {
                value *= base;
                value += digit <= '9' ? digit - '0' : (digit | 32) - 'a' + 10;
                if (value && boost::multiprecision::msb(value) >= max_integer_width) return {};
            }
            const unsigned bits = value ? boost::multiprecision::msb(value) + 1 : 1;
            const auto type = bits < 64 ? integer_type(64) : integer_type(bits + 1);
            if (type == type_symbol::error) {
                const auto widest = integer_type(bits, true);
                return { widest, value_category::prvalue, represent(value, widest) };
            }
            return { type, value_category::prvalue, represent(value, type) };
        }

        constant_value fold_integer_cast(const constant_value& value, type_symbol type, unsigned offset) {
            if (const auto* flag = std::get_if<bool>(&value)) return represent(*flag ? 1 : 0, type, true);
            const auto n = integer_value(value);
            if (!n) return {};
            return represent(*n >> offset, type, true);
        }

        constant_value fold_shift(token_kind op, const constant_value& left, const constant_value& right) {
            auto value = integer_value(left);
            const auto count = integer_value(right);
            if (!value || !count) return {};
            const auto* sized = std::get_if<sized_integer>(&left);
            const auto type = sized ? sized->type : type_symbol::integer;
            const auto width = static_cast<int>(integer_width(type));
            auto distance = (*count % width).convert_to<int>();
            if (distance < 0) distance += width;
            if (op == token_kind::shift_left) *value <<= distance;
            else *value >>= distance;
            return represent(*value, type, true);
        }

        constant_value fold_integer(token_kind op, const sized_integer& operand) {
            const cpp_int n(operand.decimal);
            if (op == token_kind::minus) return represent(-n, operand.type, true);
            if (op == token_kind::tilde) return represent(-n - 1, operand.type, true);
            return {};
        }

        constant_value fold_integer(token_kind op, const sized_integer& left, const sized_integer& right) {
            using enum token_kind;
            if (left.type != right.type) return {};
            const cpp_int a(left.decimal), b(right.decimal);
            const auto type = left.type;
            switch (op) {
                case plus: return represent(a + b, type, true);
                case minus: return represent(a - b, type, true);
                case star: return represent(a * b, type, true);
                case slash:
                    if (!b) return {};
                    return represent(a / b, type, true);
                case percent:
                    if (!b) return {};
                    return represent(a % b, type, true);
                case ampersand: return represent(a & b, type, true);
                case token_kind::pipe: return represent(a | b, type, true);
                case hat: return represent(a ^ b, type, true);
                case double_equals: return a == b;
                case bang_equals: return a != b;
                case less: return a < b;
                case less_equals: return a <= b;
                case greater: return a > b;
                case greater_equals: return a >= b;
                default: return {};
            }
        }
    }
}
