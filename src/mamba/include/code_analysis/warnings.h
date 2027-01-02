#pragma once

#include <string_view>

namespace mamba {
    struct binding_diagnostic;
    std::string_view warning_code(const binding_diagnostic& issue);

    // Keep stable diagnostic codes in the tree. Their source spellings
    // use underscores because a hyphen would be subtraction.
    inline constexpr std::string_view warning_codes[] = {
        "base-exact-match", "constant-condition", "unreachable", "ignored-result", "qualified-name",
        "reserved-identifier", "unreleased-access", "socket-closed", "socket-write-closed",
        "deprecated", "unused-private-function", "unused-parameter", "unused-variable",
        "write-only-variable", "unused-assignment", "no-effect", "check-then-act"
    };
}
