#pragma once

#include <code_analysis/compilation.h>
#include <code_generation/source_error.h>
#include <project_target.h>

#include <map>
#include <span>

namespace mamba {
    enum class llvm_output { ir, object, windows_executable, posix_executable, windows_driver };
    enum class llvm_optimization { unspecified, O0, O1, O2, O3, Os, Oz };

    struct llvm_runtime_options {
        // Process-wide crash collection. Enable once, on the executable's main module.
        bool crash_dump = false;
        // Supply a process entry for a single file containing only top-level statements.
        bool script = false;
        // An engaged empty suite still replaces the application entry point.
        std::optional<std::span<const symbol_id>> tests{};
        // Dynamic imports installed beside the executable by the project manager.
        std::span<const std::string> libraries{};
        native_options native{};
        // Host scheduling does not raise the required instruction set.
        bool tune_native = false;
        bool contract_fp = false;
    };

    // Use the same ABI for external header parsing and object emission.
    std::string llvm_target_triple(std::string_view target, const language_pack& language);

    // Use the host driver's resolved LLVM triple, including its deployment
    // version, while keeping the host standard library selected at binding.
    void emit_host_object(const compilation_context& compilation, std::string_view output,
        std::string_view host_triple, llvm_optimization optimization, std::span<const std::string> debug_sources);
    void emit_host_object(const compilation_context& compilation, std::string_view output,
        std::string_view host_triple, llvm_optimization optimization, std::span<const std::string> debug_sources,
        llvm_runtime_options runtime);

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

    enum class llvm_debug_change { inlined, optimized };

    // Absolute debug source path and one-based line. A successful inline
    // takes precedence over other changes on the same line.
    struct llvm_debug_report {
        std::map<std::string, std::map<unsigned, llvm_debug_change>> files;
    };

    // With a report, record source-level effects of inlining, loop batching
    // and instruction removal by the IR optimizer. Read it only on success.
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output,
        std::string_view target, std::span<const std::string_view> cpu_features, llvm_optimization optimization,
        std::span<const std::string> debug_sources, llvm_debug_report* report);
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output,
        std::string_view target, std::span<const std::string_view> cpu_features, llvm_optimization optimization,
        std::span<const std::string> debug_sources, llvm_debug_report* report, llvm_runtime_options runtime);
} // namespace mamba
