#pragma once

#include "model.h"

namespace mamba::proof {
    // Describes the orbit k -> [k * generator] for a positive modulus.
    [[nodiscard]] std::string additive_cycle(const language_pack& language, const std::string& modulus, const std::string& generator);

    // These optional searches run only for an explicit analysis or hover.
    // Failure to establish a law leaves the previously proved facts intact.
    void discover(integers& math, const function& fn, const arguments& inputs, bit domain, const word& result, detail_level level, report& output);

    proof_result explain_order(const function& fn, std::vector<symbol_id>& dependencies);
    bool describe_state(const function& fn, report& output);
    bool same_state_update(const function& before, const function& after);
    std::optional<rewrite> redundant_update(const function& fn, std::string_view source);
} // namespace mamba::proof
