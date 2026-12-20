#pragma once

#include <code_analysis/compilation.h>
#include <code_analysis/proof.h>

namespace mamba::proof {
    struct sum_loop {
        node_id result;
        std::uint64_t maximum;
        std::string index;
        std::string count;
        std::string accumulator;
        bool triangular;
    };

    // A bound is exposed to the contract checker only when initialization,
    // every update and the exit all fit the actual accumulator and index.
    [[nodiscard]] std::optional<sum_loop> summation(const compilation_context& context, symbol_id id);
    [[nodiscard]] bool induction(const compilation_context& context, symbol_id id, report& output);
} // namespace mamba::proof
