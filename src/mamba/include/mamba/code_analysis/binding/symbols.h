#pragma once

#include <mamba/code_analysis/binding/types.h>

#include <cstddef>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace mamba {
    // Stable within one compilation. Both indices are zero-based.
    struct symbol_id {
        std::size_t file_index;
        std::size_t index;

        bool operator==(const symbol_id&) const = default;
    };

    struct function_symbol {
        node_id declaration;
        type_symbol return_type;
        std::vector<symbol_id> parameters; // In source order, including invalid parameters.
    };

    struct parameter_symbol {
        symbol_id function;
        type_symbol type;
    };

    struct variable_symbol {
        node_id declaration;
        bool read_only;
        // Absent until the initializer is typed. An invalid annotation is error.
        std::optional<type_symbol> type;
    };

    struct symbol {
        std::string name;
        source_span name_span;
        std::variant<function_symbol, parameter_symbol, variable_symbol> value;
    };
} // namespace mamba
