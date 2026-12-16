#pragma once

#include <mamba/code_analysis/compilation.h>

// Prints source diagnostics to stderr. Returns false if any are errors.
bool print_diagnostics(const char* path, std::string_view source, const mamba::compilation_unit_result& file);
