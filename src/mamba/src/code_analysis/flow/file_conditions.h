#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // Resolve the small API model once, then share it across file workers.
    struct file_condition_checks {
        struct operation { symbol_id function; bool check; };
        std::vector<operation> operations;

        explicit file_condition_checks(const compilation_context& context);
        void operator()(const compilation_context& context, compilation_unit_result& file) const;
    };
}
