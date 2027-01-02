#pragma once

#include "toolchain.h"
#include <code_generation/llvm.h>

namespace jvav {
    class shell_session {
    public:
        ~shell_session();
        void execute(mamba::compilation_context& compilation, std::size_t first_byte);
    private:
        temporary_directory stage;
        std::vector<void*> images;
        std::vector<mamba::shell_global> globals;
    };
}
