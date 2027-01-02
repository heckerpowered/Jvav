#pragma once

#include "toolchain.h"

namespace jvav {
    using script_runner = int (*)(const arguments&, const fs::path&);
    int run_shell(const arguments& args, script_runner run);
}
