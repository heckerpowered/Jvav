#pragma once

#include <code_analysis/compilation.h>

// Prints source diagnostics to stderr. Returns false if any are errors.
bool print_diagnostics(const char* path, std::string_view source, const mamba::compilation_unit_result& file);
// Use the complete compilation to include related locations in other files.
bool print_diagnostics(const mamba::compilation_context& compilation, std::size_t index,
                       std::span<const std::string_view> sources, const std::function<const char*(std::size_t)>& path);
void print_diagnostic(const char* path, std::string_view source, const mamba::compilation_unit_result& file, mamba::diagnostic_view diagnostic);
