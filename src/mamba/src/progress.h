#pragma once

#include <code_analysis/compilation.h>

enum class progress_mode { off, live, replay };

// Keep terminal rendering exclusive to the command-line front end.
mamba::compilation_context analyze_with_progress(std::span<const std::string_view> sources, const mamba::language_pack& language,
                                                 progress_mode mode, const mamba::c_header_calls& c_calls = {}, std::span<const std::string> modules = {}, bool propagate_allocation_failure = false);
