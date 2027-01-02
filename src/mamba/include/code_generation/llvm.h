#pragma once

#include <code_analysis/compilation.h>
#include <code_generation/source_error.h>
#include <project_target.h>

#include <map>
#include <span>

namespace mamba {
    enum class llvm_output { ir, object, windows_executable, posix_executable, windows_driver };
    enum class llvm_optimization { unspecified, O0, O1, O2, O3, Os, Oz };

    enum class llvm_stage {
        lowering, emitting, runtime, optimizing, module_passes, executable_passes, object, linking, writing, streaming, foreign, foreign_link
    };

    struct llvm_observer {
        virtual void generating(llvm_stage stage) = 0;
        // Concurrent on different files. Function names are valid only during this call.
        virtual void emitting(std::size_t file, std::string_view function) = 0;
        virtual void emitted(std::size_t file) = 0;
        // Called once before launching the workers. Updates use stable, one-based
        // partition numbers and may arrive concurrently. Text is valid only during the call.
        virtual void optimizing_partitions(unsigned count) {}
        virtual void partition_optimized(unsigned number) {}
        virtual void partitions(unsigned count) {}
        virtual void native_partitions(unsigned count) { optimizing_partitions(count); }
        virtual void thin_partitions(unsigned count) { partitions(count); }
        virtual void partition_work(unsigned number, std::string_view action, std::string_view function = {}) {}
        virtual void partition_emitted() {}
        virtual void partition_emitted(unsigned number) { partition_emitted(); }
        virtual bool track_passes() const = 0;
        virtual void optimization_pass(std::string_view pass, std::string_view function) = 0;
    protected:
        ~llvm_observer() = default;
    };

    // The shell retains the loaded image owning each address. Later cells
    // import that storage without initializing or destroying it a second time.
    struct shell_global {
        std::string name;
        std::string type;
        std::size_t bytes;
        std::size_t alignment;
        void* address = nullptr;
    };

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
        llvm_observer* progress = nullptr;
        std::vector<shell_global>* shell_globals = nullptr;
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
