#pragma once

#include <code_analysis/compilation.h>
#include <code_generation/llvm.h>
#include <memory>

enum class progress_mode { off, compact, plain, live, replay };

// Owns the display for one invocation. The observers are null when disabled.
class build_progress {
    struct state;
    std::unique_ptr<state> active;

public:
    build_progress(progress_mode mode, bool check_only);
    ~build_progress();
    void phase(int percent, std::string_view status, std::string_view task);
    // Transfer the terminal to a subprocess that may write diagnostics.
    void external(int percent, std::string_view status, std::string_view task);
    void pause();
    void finish(bool success);
    void sources(std::span<const std::string_view> sources, std::vector<std::string> paths);
    mamba::pipeline_observer* frontend();
    mamba::llvm_observer* backend();
};

// Keep terminal rendering exclusive to the command-line front end.
mamba::compilation_context analyze_with_progress(std::span<const std::string_view> sources, const mamba::language_pack& language,
                                                 progress_mode mode, build_progress& build, const mamba::c_header_calls& c_calls, std::span<const std::string> modules, bool propagate_allocation_failure);
