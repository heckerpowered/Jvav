#pragma once

#include <code_analysis/compilation.h>

namespace mamba::proof {
    enum class check { none, postcondition, precondition, divisor, range };

    struct obligation {
        check kind = check::none;
        const comparison_contract* condition = nullptr;
        const named_scalar* range = nullptr;
    };

    // During inference a previous summary of the caller is not an
    // admissible assumption. It may contain the obligation being tested.
    [[nodiscard]] bool implied(const compilation_context& context, symbol_id function, node_id site, obligation goal);

    // Prove comparisons with entry parameters from the body and the declared
    // input domain. These facts can be applied at every call site.
    [[nodiscard]] std::vector<comparison_contract> result_relations(const compilation_context& context, symbol_id function);

    // A partial call must not silently narrow the set of admitted inputs.
    [[nodiscard]] bool defined_preconditions(const compilation_context& context, symbol_id function);
    [[nodiscard]] bool accepts_constants(const compilation_context& context, symbol_id function, std::span<const decimal_bound> values);

    // Only a completed proof may remove a diagnostic. A refutation adds
    // source-located evidence to the same diagnostic for CLI and LSP clients.
    [[nodiscard]] bool verify(const compilation_context& context, symbol_id function, node_id site,
                              obligation goal, binding_diagnostic& diagnostic);
} // namespace mamba::proof
