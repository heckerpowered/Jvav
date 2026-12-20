#pragma once

#include <code_analysis/lexer/pipeline.h>
#include <code_analysis/parser/syntax_tree.h>
#include <code_analysis/parser/machine.h>
#include <language_pack.h>

namespace mamba {
    enum class diagnostic_severity { error, warning };

    struct syntax_diagnostic {
        source_span span;
        std::string_view message; // Borrows the language pack held by parse_result.
        diagnostic_severity severity = diagnostic_severity::error;
    };

    struct parse_result {
        lexical_result lexical;
        syntax_tree tree;
        std::vector<syntax_diagnostic> syntax_diagnostics;
        language_pack language;
        machine::declarations machines;
        bool has_constant_evaluation = false;
        bool has_exception_syntax = false;
        // Scalar ranges and contracts store evaluated bounds instead of
        // expression nodes. Keep the source names for editor requests.
        std::vector<qualified_name_expression> integer_bound_names;

        void warn_reserved_identifier(const token& identifier);
        [[nodiscard]] bool has_errors() const;
    };

    // Parse files concurrently, in source order within each file. Input bytes
    // must remain immutable until return. Results follow input order and own
    // their trees. Keep the original bytes to resolve names and source spans.
    // Recoverable errors leave a partial tree with a compilation_unit root.
    [[nodiscard]] std::vector<parse_result> parse_sources(
        std::span<const std::string_view> sources, lexer_options options = {});
    [[nodiscard]] std::vector<parse_result> parse_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language);
} // namespace mamba
