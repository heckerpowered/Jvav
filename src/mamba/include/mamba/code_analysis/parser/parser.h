#pragma once

#include <mamba/code_analysis/lexer/pipeline.h>
#include <mamba/code_analysis/parser/syntax_tree.h>
#include <mamba/language_pack.h>

namespace mamba {
    struct syntax_diagnostic {
        source_span span;
        std::string_view message; // Borrows the language pack held by parse_result.
    };

    struct parse_result {
        lexical_result lexical;
        syntax_tree tree;
        std::vector<syntax_diagnostic> syntax_diagnostics;
        language_pack language;
    };

    // Parse files concurrently, in source order within each file. Input bytes
    // must remain immutable until return. Results follow input order and own
    // their trees. Keep the original bytes to resolve names and source spans.
    // Recoverable errors leave a partial tree with a compilation_unit root.
    [[nodiscard]] std::vector<parse_result> parse_sources(
        std::span<const std::string_view> sources, lexer_options options = {});
    [[nodiscard]] std::vector<parse_result> parse_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language);
} // namespace mamba
