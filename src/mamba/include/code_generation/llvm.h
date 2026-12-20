#pragma once

#include <code_analysis/compilation.h>
#include <code_generation/source_error.h>

#include <span>

namespace mamba {
    enum class llvm_output { ir, object };
    enum class llvm_optimization { unspecified, O0, O1, O2, O3, Os, Oz };

    // An empty target selects the host. CPU features apply to this module.
    // "-" writes to stdout. The caller must keep output distinct from inputs.
    // Throws on front-end errors, invalid IR or output failure.
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output, std::string_view target = {}, std::span<const std::string_view> cpu_features = {});

    // Optimization runs after module linking and explicit Jvav inlining.
    // The original overload uses unspecified (no IR pipeline, default codegen).
    // O0 also disables optional machine-code optimizations.
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output,
        std::string_view target, std::span<const std::string_view> cpu_features, llvm_optimization optimization);

    // Source paths follow the input file order. Files appended by the
    // compiler have no corresponding path and get no source breakpoints.
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output, std::string_view target, std::span<const std::string_view> cpu_features, llvm_optimization optimization, std::span<const std::string> debug_sources);
} // namespace mamba
