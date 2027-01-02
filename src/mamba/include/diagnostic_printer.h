#pragma once

#include <code_analysis/compilation.h>
#include <code_analysis/conditional.h>

class sarif_report;

bool print_conditions(const char* path, std::string_view source, const mamba::conditional_source& selected, const mamba::language_pack& language, sarif_report* report = nullptr);

// Prints source diagnostics to stderr. Returns false if any are errors.
bool print_diagnostics(const char* path, std::string_view source, const mamba::compilation_unit_result& file);
// Use the complete compilation to include related locations in other files.
bool print_diagnostics(const mamba::compilation_context& compilation, std::size_t index,
                       std::span<const std::string_view> sources, const std::function<const char*(std::size_t)>& path, sarif_report* report = nullptr);
void print_diagnostic(const char* path, std::string_view source, const mamba::compilation_unit_result& file, mamba::diagnostic_view diagnostic, sarif_report* report = nullptr, std::string_view code = {});
