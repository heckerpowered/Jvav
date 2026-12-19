#pragma once

#include <code_analysis/compilation.h>

namespace mamba::proof {
    enum class check { none, postcondition, precondition, divisor, range };

    struct obligation {
        check kind = check::none;
        const comparison_contract* condition = nullptr;
        const named_scalar* range = nullptr;
    };

    // Only a completed proof may remove a diagnostic. A refutation adds
    // source-located evidence to the same diagnostic for CLI and LSP clients.
    [[nodiscard]] bool verify(const compilation_context& context, symbol_id function, node_id site,
                              obligation goal, binding_diagnostic& diagnostic);
} // namespace mamba::proof
