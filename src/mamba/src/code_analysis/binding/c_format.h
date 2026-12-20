#pragma once

#include <code_analysis/binding/c_calls.h>
#include <code_analysis/binding/types.h>
#include <span>

namespace mamba::detail {
    struct printf_argument {
        type_symbol type;
        bool string_literal;
    };

    enum class printf_check { valid, mismatch, unverified };

    // Arguments exclude the format itself. Unsupported conversions and
    // strings with unknown termination still require an explicit unsafe call.
    printf_check check_printf(std::string_view format, std::span<const printf_argument> arguments,
                              const c_header_calls& abi);
}
