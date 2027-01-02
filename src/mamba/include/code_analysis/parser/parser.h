#pragma once

#include <code_analysis/lexer/pipeline.h>
#include <code_analysis/parser/syntax_tree.h>
#include <code_analysis/parser/machine.h>
#include <language_pack.h>

namespace mamba {
    enum class diagnostic_severity { error, warning, information };

    // Catalog offsets identify a message within this compiler build. They
    // are independent of the selected language and never sent over the wire.
    struct diagnostic_reason {
        std::size_t offset = std::string_view::npos;

        template<std::size_t N>
        constexpr bool operator==(message_id<N> id) const { return offset == id.first; }
    };

    struct syntax_diagnostic {
        source_span span;
        std::string_view message; // Refers to the language pack or the formatted message below.
        diagnostic_severity severity = diagnostic_severity::error;
        // Recovery usually inserts before trivia preceding the underlined token.
        struct expected_token {
            token_kind kind;
            source_span edit;
            token_kind alternative = token_kind::bad_token;
            bool accepts_newline = false;
        };
        struct misplaced_argument { source_span first_label; };
        enum class correction { duplicate_modifier, character_unit, character16, character32, arrow, binding_in, empty_match };
        using repair = std::variant<std::monostate, expected_token, correction, misplaced_argument>;
        repair fix{};
        diagnostic_reason reason{};
        std::shared_ptr<const std::string> formatted{};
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

        // Codes refer to the static warning catalog, never the source buffer.
        struct warning_suppression { source_span scope; std::string_view code; };
        std::vector<warning_suppression> suppressed_warnings;
        bool suppresses(source_span site, std::string_view code) const {
            return std::ranges::any_of(suppressed_warnings, [&](const auto& rule) {
                return rule.code == code && site.offset >= rule.scope.offset && site.offset - rule.scope.offset < rule.scope.length;
            });
        }

        template<std::size_t N, class... Args>
        [[nodiscard]] syntax_diagnostic diagnostic(source_span span, message_id<N> id, const Args&... args) const {
            syntax_diagnostic result{span, {}};
            result.reason = {id.first};
            if constexpr (!N) result.message = language(id);
            else {
                result.formatted = std::make_shared<const std::string>(language(id, args...));
                result.message = *result.formatted;
            }
            return result;
        }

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
