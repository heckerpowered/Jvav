#pragma once

#include <language_pack.h>
#include <span>

namespace mamba {
    // Report mode reads an existing dump. Live mode launches only the supplied
    // executable and forwards the remaining arguments to it.
    int crash_debugger(bool report, std::span<char* const> arguments, const language_pack& language);
}
