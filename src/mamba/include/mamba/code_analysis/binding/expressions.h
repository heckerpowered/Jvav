#pragma once

#include <mamba/code_analysis/binding/types.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace mamba {
    enum class value_category { lvalue, xvalue, prvalue };
    enum class implicit_conversion { identity, integer_to_double };

    // A compound assignment records its underlying binary operation. Both
    // operands of a binary operation use operand_type after promotion.
    struct bound_operator {
        token_kind operation;
        type_symbol operand_type;
        type_symbol result_type;
    };

    // monostate means that evaluation is still required. Strings are owned
    // independently of the input mapping and shared by references to a let.
    using constant_string = std::shared_ptr<const std::string>;
    using constant_value = std::variant<std::monostate, std::int32_t, double, bool, constant_string>;

    struct bound_expression {
        type_symbol type = type_symbol::error;
        value_category category = value_category::prvalue;
        constant_value constant{};
        std::optional<bound_operator> operation = std::nullopt;
        implicit_conversion conversion = implicit_conversion::identity;

        // type and constant describe the original expression. Only the parent
        // sees the conversion required by an operator, parameter or destination.
        [[nodiscard]] type_symbol converted_type() const noexcept {
            return conversion == implicit_conversion::integer_to_double ? type_symbol::real : type;
        }

        [[nodiscard]] constant_value converted_constant() const {
            if (conversion == implicit_conversion::integer_to_double) {
                if (const auto* value = std::get_if<std::int32_t>(&constant)) {
                    return static_cast<double>(*value);
                }
            }
            return constant;
        }
    };
} // namespace mamba
