#pragma once

#include <code_analysis/assembly.h>

#include <map>
#include <optional>

namespace mamba::codegen::x86 {
    struct statement {
        std::string text;
        bool att_syntax;
    };

    bool prefix(std::string_view name);
    bool accepts_prefix(std::string_view prefix, const assembly_instruction& next);

    // Use Intel destination-first operands in Jvav for both target dialects.
    // A handful of width-specific spellings only exist in LLVM's AT&T parser.
    std::optional<statement> render(const assembly_instruction& op, const std::map<std::string_view, std::string>& labels);
} // namespace mamba::codegen::x86
