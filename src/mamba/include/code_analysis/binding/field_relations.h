#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // A proof belongs to a call, not to every invocation of the callee.
    // Both keys are syntax indices in their respective defining files.
    struct field_relations {
        std::map<std::size_t, std::size_t> false_at_call;
        std::set<std::size_t> conditions;
    };

    [[nodiscard]] std::vector<field_relations> infer_field_relations(const compilation_context& context);
}
