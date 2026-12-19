#pragma once

#include <code_analysis/compilation.h>

namespace mamba {
    // The code is local to a linked program. Zero means normal completion.
    struct exception_range {
        std::int32_t first;
        std::int32_t last;
        bool contains(std::int32_t code) const { return first <= code && code <= last; }
    };

    exception_range exception_pattern(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern);
    std::string exception_name(const compilation_context& context, exception_value value);

    namespace detail {
        void infer_exceptions(compilation_context& context);
    }
}
