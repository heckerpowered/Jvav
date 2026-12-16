#pragma once

#include <mamba/code_analysis/compilation.h>

namespace mamba {
    enum class llvm_output { ir, object };

    // Link with mamba_llvm. Emits one native-target module in input order.
    // "-" writes to stdout. The caller must keep output distinct from inputs.
    // Throws on front-end errors, invalid IR or output failure.
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output);
} // namespace mamba
