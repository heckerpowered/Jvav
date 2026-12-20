#pragma once

#include <code_generation/llvm.h>

namespace mamba {
    // Select a source function and publish one Vulkan entry point named main.
    std::string emit_spirv(const compilation_context& compilation, std::string_view stage,
        std::string_view entry, bool single_precision, llvm_optimization optimization);
}
