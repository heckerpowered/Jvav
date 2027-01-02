#pragma once

#include <code_analysis/binding/types.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace mamba {
    // A projection can have storage even when the containing value is a
    // temporary. Permission to expose its address is checked separately.
    enum class value_category { lvalue, projection, prvalue };
    enum class implicit_conversion { identity, integer_to_double, integer_to_float, float_to_double, integer_width_change, borrow_text, byte_span, optional_wrap, variant_wrap, interface_wrap, upcast, borrow_erased };
    enum class operand_property { bit_width, is_signed, is_constant, constant, operation, left, right };

    // Each step selects an inline record field or fixed-array element.
    struct storage_step {
        type_symbol owner;
        std::size_t index;
        bool operator==(const storage_step&) const = default;
    };

    // A compound assignment records its underlying binary operation.
    // Shifts and pointer offsets retain their independent integer type.
    struct bound_operator {
        token_kind operation;
        type_symbol operand_type;
        type_symbol result_type;
        type_symbol shift_count_type = type_symbol::error;
        std::size_t field_index = 0;
        unsigned bit_offset = 0;
        // For mapped fields field_index still identifies the physical field.
        type_symbol bit_storage = type_symbol::error;
        std::optional<field_access> mapped_access;
        std::shared_ptr<const std::vector<storage_step>> storage_path;
        bool bit_projection() const { return bit_storage != type_symbol::error; }
        std::optional<operand_property> property;
        bool variant_test = false;
        bool presence_test = false;
        bool checked = false;
        type_symbol dynamic_target = type_symbol::error;
        type_symbol exception_enum = type_symbol::error;
        bool enum_on_left = false;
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
    namespace detail { struct reflection_value; }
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
    // An element offset into typed storage. No address in the compiler process
    // is ever exposed to the program being evaluated.
    struct constant_pointer {
        constant_array storage;
        std::size_t offset = 0;
        bool operator==(const constant_pointer&) const = default;
    };
    using constant_value = std::variant<std::monostate, std::int32_t, double, float, bool, constant_string, sized_integer, constant_array, register_literal, operand_reference, static_address, constant_pointer>;

    struct array_value {
        std::vector<constant_value> elements;
        // Class handles compare by identity. A T* allocation holds slots of T.
        // Ordinary aggregates and optionals retain their value semantics.
        type_symbol allocation = type_symbol::error;
        std::shared_ptr<const detail::reflection_value> descriptor{};
        bool reflection_sequence = false;
    };

    // Only the outer optional tag participates, even for a null pointer payload.
    inline std::optional<bool> needs_fallback(const constant_value& left) {
        if (const auto* items = std::get_if<constant_array>(&left)) return (*items)->elements.empty();
        if (const auto* address = std::get_if<static_address>(&left)) return !address->file;
        if (std::holds_alternative<constant_pointer>(left)) return false;
        if (std::holds_alternative<constant_string>(left)) return false; // C string literal
        return {};
    }

    struct template_argument {
        type_symbol type;
        std::optional<std::size_t> scalar;
        constant_value value; // monostate denotes a type argument
        bool read_only = false;
        std::string record_template{};
        bool operator==(const template_argument& other) const;
    };

    std::string floating_literal(float value);
    std::string floating_literal(double value);

    [[nodiscard]] constant_value resize_integer(const constant_value& value, type_symbol target);

    // A checked call returning a reference copies its payload only on
    // success. The optional itself is a newly constructed value.
    enum class value_transfer { none, copy, move, relocate, copy_payload };

    enum class field_write { assignment, initialization, conditional_initialization };

    struct bound_expression {
        type_symbol type = type_symbol::error;
        value_category category = value_category::prvalue;
        constant_value constant{};
        std::optional<bound_operator> operation = std::nullopt;
        implicit_conversion conversion = implicit_conversion::identity;
        bool evaluated_void = false;
        type_symbol conversion_target = type_symbol::error;
        std::optional<std::size_t> scalar{};
        bool noreturn = false;
        // Present on data enum constructors and their match labels only.
        std::optional<std::size_t> variant_index{};
        type_symbol narrowed_from = type_symbol::error;
        bool throws_empty = false;
        bool throws_bad_cast = false;
        bool optional_exit = false;
        value_transfer transfer = value_transfer::none;
        field_write write = field_write::assignment;
        bool initializes_field() const { return write == field_write::initialization; }
        bool reference_result = false;
        bool distinct_construction = false;

        // Class fields and fields of temporaries have an owner of their own.
        // Reading them as independent values still requires a permitted copy.
        [[nodiscard]] value_category source_category() const noexcept {
            if (operation && operation->bit_projection()) return value_category::prvalue;
            if (category == value_category::prvalue && operation && operation->operation == token_kind::dot &&
                (is_struct_type(operation->operand_type) || is_class_type(operation->operand_type) ||
                 is_struct_pointer(operation->operand_type))) return value_category::projection;
            return category;
        }

        [[nodiscard]] bool designates_storage() const noexcept {
            return source_category() != value_category::prvalue;
        }

        // Wrapping a non-owning input creates a distinct object. Its address
        // and cleanup must belong to the wrapper, not to the source.
        [[nodiscard]] bool constructs_wrapper() const noexcept {
            return conversion == implicit_conversion::optional_wrap || conversion == implicit_conversion::variant_wrap;
        }

        // type and constant describe the original expression. Only the parent
        // sees the conversion required by an operator, parameter or destination.
        [[nodiscard]] type_symbol converted_type() const noexcept {
            if (noreturn && conversion_target != type_symbol::error) return conversion_target;
            if (conversion == implicit_conversion::borrow_text) return text_view(type);
            if (conversion == implicit_conversion::byte_span || conversion == implicit_conversion::upcast || conversion == implicit_conversion::borrow_erased ||
                conversion == implicit_conversion::integer_width_change || conversion == implicit_conversion::interface_wrap ||
                conversion == implicit_conversion::optional_wrap || conversion == implicit_conversion::variant_wrap)
                return conversion_target;
            if (conversion == implicit_conversion::integer_to_float) return type_symbol::single;
            if (conversion == implicit_conversion::float_to_double || conversion == implicit_conversion::integer_to_double) return type_symbol::real;
            return type;
        }

        void apply_conversion(implicit_conversion kind, type_symbol target) {
            // A contextual null denotes absence. A typed pointer, even
            // one whose address is zero, is a present payload.
            if (kind == implicit_conversion::optional_wrap && type == type_symbol::null_pointer) {
                type = target;
                constant = std::make_shared<array_value>();
                conversion = implicit_conversion::identity;
                return;
            }
            conversion = kind;
            conversion_target = target;
        }

        [[nodiscard]] constant_value convert(const constant_value& value) const;
        [[nodiscard]] constant_value converted_constant() const { return convert(constant); }
    };
} // namespace mamba
