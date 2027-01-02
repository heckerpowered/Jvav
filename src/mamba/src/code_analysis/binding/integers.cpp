#include <code_analysis/binding/operators.h>

#include <boost/charconv/from_chars.hpp>
#include <boost/multiprecision/cpp_int.hpp>
#include <cmath>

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
        if (conversion == implicit_conversion::optional_wrap) {
            if (std::holds_alternative<std::monostate>(value)) return {};
            auto result = std::make_shared<array_value>();
            result->elements.push_back(value);
            return result;
        }
        if (conversion == implicit_conversion::variant_wrap || conversion == implicit_conversion::interface_wrap || conversion == implicit_conversion::borrow_erased || conversion == implicit_conversion::upcast) return {};
        if (conversion == implicit_conversion::integer_width_change) return resize_integer(value, conversion_target);
        if (conversion == implicit_conversion::integer_to_double || conversion == implicit_conversion::integer_to_float ||
            conversion == implicit_conversion::float_to_double) return detail::fold_floating_cast(value, converted_type());
        return value;
    }

    namespace detail {
        bool expand_integer_range(const bound_expression& first, const bound_expression& last, bool inclusive, const std::function<bool(bound_expression)>& visit) {
            if (!is_integer(first.type) || !is_integer(last.type)) return false;
            auto value = integer_value(first.constant);
            const auto limit = integer_value(last.constant);
            if (!value || !limit) return false;
            auto type = first.type;
            if (type == type_symbol::integer && last.type != type && !std::holds_alternative<std::monostate>(represent(*value, last.type)))
                type = last.type;
            if (std::holds_alternative<std::monostate>(represent(*limit, type))) return false;
            // Work at arbitrary precision so a closed range ending at the
            // largest value of its type can never wrap on the last step.
            while (*value < *limit || (inclusive && *value == *limit)) {
                if (!visit({ type, value_category::prvalue, represent(*value, type) })) break;
                ++*value;
            }
            return true;
        }

        bound_expression bind_large_integer(std::string_view spelling) {
            unsigned base = 10;
            if (spelling.starts_with("0x") || spelling.starts_with("0X")) base = 16;
            else if (spelling.starts_with("0b") || spelling.starts_with("0B")) base = 2;
            else if (spelling.starts_with("0o") || spelling.starts_with("0O")) base = 8;
            if (base != 10) spelling.remove_prefix(2);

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

        // Match LLVM's saturating conversions. In particular the largest uint64
        // rounds up in double, so compare after truncation in arbitrary precision.
        constant_value fold_floating_cast(const constant_value& value, type_symbol type) {
            if (is_integer(type)) {
                double source;
                if (const auto* n = std::get_if<float>(&value)) source = *n;
                else if (const auto* n = std::get_if<double>(&value)) source = *n;
                else return {};
                const auto magnitude_bits = integer_width(type) - (is_unsigned_integer(type) ? 0 : 1);
                const cpp_int bound = cpp_int(1) << magnitude_bits;
                const cpp_int low = is_unsigned_integer(type) ? cpp_int(0) : -bound;
                if (std::isnan(source)) return represent(0, type);
                if (std::isinf(source)) return source < 0 ? represent(low, type) : represent(bound - 1, type);
                cpp_int result(source);
                if (result < low) result = low;
                if (result >= bound) result = bound - 1;
                return represent(result, type);
            }

            auto convert = [&](auto result) -> constant_value {
                using T = decltype(result);
                if (const auto* n = std::get_if<float>(&value)) return static_cast<T>(*n);
                if (const auto* n = std::get_if<double>(&value)) return static_cast<T>(*n);
                if (const auto* n = std::get_if<std::int32_t>(&value)) return static_cast<T>(*n);
                if (const auto* n = std::get_if<sized_integer>(&value)) {
                    // Round once at the destination precision even for wide integers.
                    const auto end = n->decimal.data() + n->decimal.size();
                    const auto parsed = boost::charconv::from_chars_erange(n->decimal.data(), end, result);
                    if (parsed.ptr == end) return result;
                }
                return {};
            };
            return type == type_symbol::single ? convert(0.0f) : convert(0.0);
        }

        constant_value fold_checked_cast(const constant_value& value, type_symbol type) {
            if (std::holds_alternative<std::monostate>(value)) return {};
            auto result = std::make_shared<array_value>();
            auto real_value = [](const constant_value& v) -> double {
                if (const auto* n = std::get_if<float>(&v)) return *n;
                return std::get<double>(v);
            };
            auto integer = integer_value(value);
            if (const auto* flag = std::get_if<bool>(&value)) integer = *flag ? 1 : 0;
            if (is_integer(type)) {
                if (!integer) {
                    const auto source = real_value(value);
                    if (!std::isfinite(source) || std::trunc(source) != source) return result;
                    integer = cpp_int(source);
                }
                auto converted = represent(*integer, type);
                if (!std::holds_alternative<std::monostate>(converted)) result->elements.push_back(std::move(converted));
            } else if (is_floating(type)) {
                auto converted = fold_floating_cast(value, type);
                if (std::holds_alternative<std::monostate>(converted)) return {};
                const auto n = real_value(converted);
                if (integer ? std::isfinite(n) && cpp_int(n) == *integer : std::isnan(n) || n == real_value(value))
                    result->elements.push_back(std::move(converted));
            } else return {};
            return result;
        }

        constant_value fold_bit_update(const bound_operator& field, const constant_value& storage, const constant_value& replacement) {
            const auto word = integer_value(storage);
            auto part = integer_value(replacement);
            if (const auto* flag = std::get_if<bool>(&replacement)) part = *flag ? 1 : 0;
            if (!word || !part) return {};
            const unsigned width = field.result_type == type_symbol::boolean ? 1 : integer_width(field.result_type);
            const cpp_int mask = (cpp_int(1) << width) - 1;
            const cpp_int updated = (*word & ~(mask << field.bit_offset)) | ((*part & mask) << field.bit_offset);
            return represent(updated, field.bit_storage, true);
        }

        constant_value fold_integer_cast(const constant_value& value, type_symbol type, unsigned offset) {
            // A numeric address has no constant-heap provenance. Leave the
            // conversion to runtime instead of truncating it to integer_width(pointer).
            if (is_pointer(type) || is_function_pointer(type)) return {};
            if (const auto* flag = std::get_if<bool>(&value)) return represent(*flag ? 1 : 0, type, true);
            const auto n = integer_value(value);
            if (!n) return {};
            if (type == type_symbol::boolean) return static_cast<bool>((*n >> offset) & 1);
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
