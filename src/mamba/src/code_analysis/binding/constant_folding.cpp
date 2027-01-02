#include <code_analysis/binding/operators.h>
#include <code_analysis/binding/namespaces.h>

#include <cmath>
#include <cstring>

namespace mamba::detail {
    namespace {
        std::uint32_t unit_at(const std::string& bytes, std::size_t index, std::size_t width) {
            const auto* data = bytes.data() + index * width;
            if (width == 1) return static_cast<unsigned char>(*data);
            if (width == 2) {
                std::uint16_t unit;
                std::memcpy(&unit, data, sizeof(unit));
                return unit;
            }
            std::uint32_t unit;
            std::memcpy(&unit, data, sizeof(unit));
            return unit;
        }
    }

    constant_value fold_text_unit(type_symbol text, const constant_value& value, const constant_value& index) {
        const auto* bytes = std::get_if<constant_string>(&value);
        const auto* pos = std::get_if<sized_integer>(&index);
        const auto type = text_unit(text);
        const auto width = stride(type);
        if (!bytes || !pos || pos->low_bits() >= (*bytes)->size() / width) return {};
        return sized_integer{ type, std::to_string(unit_at(**bytes, pos->low_bits(), width)) };
    }

    constant_value fold_text(instruction_kind op, type_symbol source, const constant_value& text,
                             const constant_value& first, const constant_value& end) {
        using enum instruction_kind;
        const auto* bytes = std::get_if<constant_string>(&text);
        if (!bytes) return {};
        const auto width = stride(text_unit(source));
        const auto size = (*bytes)->size() / width;
        if (op == text_construct || op == text_units) return text;
        if (op == text_empty) return size == 0;
        if (op == text_size || op == text_bytes)
            return sized_integer{ usize_type, std::to_string(op == text_bytes ? (*bytes)->size() : size) };
        const auto boundary = [&](std::uint64_t index) {
            if (index >= size) return index == size;
            const auto unit = unit_at(**bytes, index, width);
            if (width == 1) return (unit & 0xc0) != 0x80;
            return width != 2 || (unit & 0xfc00) != 0xdc00;
        };
        const auto* a = std::get_if<sized_integer>(&first);
        if (!a) return {};
        const auto begin = a->low_bits();
        if (op == text_boundary) return boundary(begin);
        const auto* b = std::get_if<sized_integer>(&end);
        if (!b) return {};
        const auto last = b->low_bits();
        if (begin > last || !boundary(begin) || !boundary(last)) return {};
        return std::make_shared<const std::string>(**bytes, begin * width, (last - begin) * width);
    }

    constant_value fold_length(const constant_value& array) {
        if (const auto* value = std::get_if<constant_array>(&array)) return static_cast<std::int32_t>((*value)->elements.size());
        return {};
    }

    constant_value fold_subscript(const constant_value& array, const constant_value& index) {
        const auto* value = std::get_if<constant_array>(&array);
        const auto* position = std::get_if<std::int32_t>(&index);
        if (!value || !position || *position < 0 || static_cast<std::size_t>(*position) >= (*value)->elements.size()) return {};
        return (*value)->elements[*position];
    }

    namespace {
        using enum token_kind;

        // Compute in 64 bits before reducing to the low 32 bits.
        constant_value wrap_integer(std::int64_t value) {
            return static_cast<std::int32_t>(value);
        }

        template<typename T>
        constant_value checked_real(T value) {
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
                case plus: return wrap_integer(wide + right);
                case minus: return wrap_integer(wide - right);
                case star: return wrap_integer(wide * right);
                case slash:
                    if (right == 0) return {};
                    return wrap_integer(wide / right);
                case percent:
                    if (right == 0) return {};
                    return wrap_integer(wide % right);
                case ampersand: return left & right;
                case token_kind::pipe: return left | right;
                case hat: return left ^ right;
                default: return compare(operation, left, right);
            }
        }

        template<typename T>
        constant_value fold(token_kind operation, T left, T right) {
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

    constant_value fold_unary(const bound_operator& op, const constant_value& operand, const declaration_index& declarations) {
        if (op.operation != enum_member_name) return fold_unary(op, operand);
        if (const auto* ordinal = std::get_if<std::int32_t>(&operand))
            return std::make_shared<const std::string>(declarations.enumerator_name(op.operand_type, *ordinal));
        if (declarations.is_variant(op.operand_type) && std::holds_alternative<constant_array>(operand))
            return std::make_shared<const std::string>(declarations.enumerator_name(op.operand_type, 0));
        return {};
    }

    constant_value fold_unary(const bound_operator& op, const constant_value& operand) {
        const auto operation = op.operation;
        if (operation == dot) {
            if (is_optional(op.operand_type)) {
                if (const auto* value = std::get_if<constant_array>(&operand)) return !(*value)->elements.empty();
                return {};
            }
            if (is_machine_record(op.operand_type) || is_native_type(op.operand_type)) {
                const auto* record = std::get_if<constant_array>(&operand);
                if (!record || op.field_index >= (*record)->elements.size()) return {};
                const auto* field = &(*record)->elements[op.field_index];
                if (op.storage_path) {
                    for (const auto& step : *op.storage_path) {
                        const auto* nested = std::get_if<constant_array>(field);
                        if (!nested || step.index >= (*nested)->elements.size()) return {};
                        field = &(*nested)->elements[step.index];
                    }
                }
                return op.bit_projection() ? fold_integer_cast(*field, op.result_type, op.bit_offset) : *field;
            }
            if (const auto* reg = std::get_if<register_literal>(&operand); reg && reg->encoding) {
                return sized_integer{ op.result_type, std::to_string(*reg->encoding) };
            }
            if (is_array_type(op.operand_type) && op.result_type == usize_type) {
                if (const auto* array = std::get_if<constant_array>(&operand)) return sized_integer{usize_type, std::to_string((*array)->elements.size())};
                return {};
            }
            return fold_length(operand);
        }
        if (operation == unwrap) {
            const auto* array = std::get_if<constant_array>(&operand);
            return array && !(*array)->elements.empty() ? (*array)->elements.front() : constant_value{};
        }
        if (operation == open_parenthesis && op.checked) return fold_checked_cast(operand, element_type(op.result_type));
        if (operation == open_parenthesis && (is_floating(op.operand_type) || is_floating(op.result_type)))
            return fold_floating_cast(operand, op.result_type);
        if (operation == open_parenthesis || operation == open_bracket) {
            return fold_integer_cast(operand, op.result_type, op.bit_offset);
        }
        if (operation == plus) return operand;
        if (const auto* value = std::get_if<sized_integer>(&operand)) return fold_integer(operation, *value);
        if (const auto* value = std::get_if<std::int32_t>(&operand)) {
            if (operation == less) return *value == 0;
            if (operation == greater) return *value == 2;
            if (operation == less_equals) return *value == 0 || *value == 1;
            if (operation == greater_equals) return *value == 1 || *value == 2;
            if (operation == minus) return wrap_integer(-static_cast<std::int64_t>(*value));
            if (operation == tilde) return ~*value;
        }
        if (const auto* value = std::get_if<float>(&operand)) {
            if (operation == minus) return -*value;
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
        if (operation == coalesce) {
            const auto take = needs_fallback(left);
            if (!take) return {};
            if (*take) return right;
            if (const auto* array = std::get_if<constant_array>(&left)) return (*array)->elements.front();
            return left;
        }
        // Only a known left operand can skip an effectful right operand.
        // In particular, f() && false must still call f().
        if (const auto* condition = std::get_if<bool>(&left)) {
            if (operation == double_ampersand && !*condition) return false;
            if (operation == double_pipe && *condition) return true;
        }
        if (is_shift(operation)) {
            if (std::holds_alternative<std::monostate>(left) || std::holds_alternative<std::monostate>(right)) return {};
            return fold_shift(operation, left, right);
        }
        if ((operation == double_equals || operation == bang_equals) &&
            (std::holds_alternative<constant_pointer>(left) || std::holds_alternative<constant_pointer>(right))) {
            auto address = [](const constant_value& value) {
                return std::holds_alternative<constant_pointer>(value) || std::holds_alternative<static_address>(value);
            };
            if (!address(left) || !address(right)) return {};
            return (left == right) == (operation == double_equals);
        }
        if (left.index() != right.index()) return {};
        if (operation == double_equals || operation == bang_equals) {
            // Comparable optional constants have zero or one element per layer.
            if (const auto* a = std::get_if<constant_array>(&left)) {
                if ((*a)->descriptor || std::get<constant_array>(right)->descriptor) return {};
                if (is_class_type((*a)->allocation)) return (left == right) == (operation == double_equals);
                const auto& b = std::get<constant_array>(right)->elements;
                const auto& items = (*a)->elements;
                if (items.size() > 1 || b.size() > 1) return {};
                if (items.empty() || b.empty()) return (items.empty() == b.empty()) == (operation == double_equals);
                return fold_binary(operation, items.front(), b.front(), remaining_concat_bytes);
            }
            if (const auto* a = std::get_if<static_address>(&left))
                return (*a == std::get<static_address>(right)) == (operation == double_equals);
        }
        if (const auto* id = std::get_if<operand_reference>(&left)) return compare(operation, id->index, std::get<operand_reference>(right).index);
        if (const auto* reg = std::get_if<register_literal>(&left)) return compare(operation, reg->index, std::get<register_literal>(right).index);
        if (const auto* value = std::get_if<sized_integer>(&left)) return fold_integer(operation, *value, std::get<sized_integer>(right));

        if (const auto* value = std::get_if<std::int32_t>(&left)) return fold(operation, *value, std::get<std::int32_t>(right));
        if (const auto* value = std::get_if<float>(&left)) return fold(operation, *value, std::get<float>(right));
        if (const auto* value = std::get_if<double>(&left)) return fold(operation, *value, std::get<double>(right));
        if (const auto* value = std::get_if<bool>(&left)) return fold(operation, *value, std::get<bool>(right));
        if (const auto* value = std::get_if<constant_string>(&left)) {
            return fold(operation, **value, *std::get<constant_string>(right), remaining_concat_bytes);
        }
        return {};
    }
} // namespace mamba::detail
