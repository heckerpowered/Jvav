#pragma once

#include <string_view>

namespace mamba::machine {
    // Darwin runtime for the word ABI. References, optionals and aggregate
    // values occupy one slot. The arena lives until process exit.
    inline constexpr std::string_view runtime_source =
#include "word_runtime.inc"
    ;
}
