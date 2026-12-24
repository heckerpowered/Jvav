#pragma once

#include <code_analysis/compilation.h>
#include <limits>

namespace mamba {
    // Built-in failures have no source enum or payload. Only an untyped
    // handler (including try?) matches the reserved status.
    inline constexpr exception_value import_failure{ type_symbol::void_type, 0 };
    inline constexpr exception_value empty_optional{ type_symbol::void_type, 1 };
    inline constexpr exception_value bad_cast{ type_symbol::void_type, 2 };
    inline constexpr auto import_failure_code = std::numeric_limits<std::int32_t>::max();

    // The code is local to a linked program. Zero means normal completion.
    struct exception_range {
        std::int32_t first;
        std::int32_t last;
        bool contains(std::int32_t code) const { return first <= code && code <= last; }
    };

    exception_range exception_pattern(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern);
    std::int32_t exception_code(const compilation_context& context, exception_value value);
    std::string exception_name(const compilation_context& context, exception_value value);

    namespace detail {
        // Effects of the operation itself, excluding evaluation of operands.
        exception_set operation_exceptions(const compilation_context& context, const compilation_unit_result& file, node_id node, bool explicit_throw);
        void infer_exceptions(compilation_context& context, std::size_t worker_count = 0);
    }
}
