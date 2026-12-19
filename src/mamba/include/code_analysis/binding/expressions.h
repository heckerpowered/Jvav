#pragma once

#include <code_analysis/binding/types.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace mamba {
    enum class value_category { lvalue, xvalue, prvalue };
    enum class implicit_conversion { identity, integer_to_double, integer_width_change, borrow_text };
    enum class operand_property { bit_width, is_signed, is_constant, constant, operation, left, right };

    // A compound assignment records its underlying binary operation.
    // Shifts and pointer offsets retain their independent integer type.
    struct bound_operator {
        token_kind operation;
        type_symbol operand_type;
        type_symbol result_type;
        type_symbol shift_count_type = type_symbol::error;
        // A bit slice and an architecture field selection are distinct projections.
        union {
            unsigned bit_offset = 0;
            std::size_t field_index;
        };
        std::optional<operand_property> property;
    };

    // monostate means that evaluation is still required. Strings are owned
    // independently of the input mapping and shared by references to a val.
    using constant_string = std::shared_ptr<const std::string>;
    // Keep the common int and enum cases unboxed. Other integers carry
    // their type so constant arithmetic can respect width and signedness.
    struct sized_integer {
        type_symbol type;
        std::string decimal;
        bool operator==(const sized_integer&) const = default;
        [[nodiscard]] std::uint64_t low_bits() const;
    };
    struct array_value;
    using constant_array = std::shared_ptr<const array_value>;

    // A handle into the function being selected. It never carries a register
    // encoding, even when the represented value is a known integer.
    struct operand_reference {
        std::size_t index;
        bool is_signed = false;
        std::string_view register_request{};
        bool operator==(const operand_reference&) const = default;
    };
    struct static_address {
        std::optional<std::size_t> file;
        std::size_t symbol = 0;
        bool operator==(const static_address&) const = default;
    };
    using constant_value = std::variant<std::monostate, std::int32_t, double, bool, constant_string, sized_integer, constant_array, register_literal, operand_reference, static_address>;

    struct array_value {
        std::vector<constant_value> elements;
    };

    [[nodiscard]] constant_value resize_integer(const constant_value& value, type_symbol target);

    struct bound_expression {
        type_symbol type = type_symbol::error;
        value_category category = value_category::prvalue;
        constant_value constant{};
        std::optional<bound_operator> operation = std::nullopt;
        implicit_conversion conversion = implicit_conversion::identity;
        bool evaluated_void = false;
        type_symbol integer_target = type_symbol::error;
        std::optional<std::size_t> scalar{};
        bool noreturn = false;

        // type and constant describe the original expression. Only the parent
        // sees the conversion required by an operator, parameter or destination.
        [[nodiscard]] type_symbol converted_type() const noexcept {
            if (conversion == implicit_conversion::borrow_text) return text_view(type);
            if (conversion == implicit_conversion::integer_width_change) return integer_target;
            return conversion == implicit_conversion::integer_to_double ? type_symbol::real : type;
        }

        [[nodiscard]] constant_value convert(const constant_value& value) const;
        [[nodiscard]] constant_value converted_constant() const { return convert(constant); }
    };
} // namespace mamba
