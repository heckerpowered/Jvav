#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mamba {
    namespace detail {
        std::optional<std::uint32_t> decode_character(std::string_view text);
    }

    enum class token_kind : std::uint8_t {
        bad_token,
        end_of_file,
        identifier,
        number,
        wide_number,
        floating_number,
        string_literal,
        character_literal,
        unterminated_character,
        invalid_integer,
        invalid_floating,
        unterminated_string,

        plus,
        minus,
        star,
        slash,
        percent,
        shift_left,
        shift_right,
        hat,
        ampersand,
        pipe,
        tilde,
        bang,
        question,
        coalesce,
        unwrap,
        safe_unwrap,
        safe_chain,
        await_expression, // contextual prefix operator
        yield_pause, yield_value, // statement-only suspension points
        equals,
        less,
        greater,
        plus_equals,
        minus_equals,
        star_equals,
        slash_equals,
        percent_equals,
        shift_left_equals,
        shift_right_equals,
        hat_equals,
        ampersand_equals,
        pipe_equals,
        double_ampersand,
        double_pipe,
        double_equals,
        bang_equals,
        less_equals,
        greater_equals,
        three_way,
        // Contextual compound spellings used by the operator grammar.
        conversion_operator,
        call_operator,
        index_get,
        index_set,
        increment_operator,
        decrement_operator,
        open_parenthesis,
        close_parenthesis,
        open_brace,
        close_brace,
        open_bracket,
        close_bracket,
        colon,
        comma,
        dot,
        range_until,
        range_closed,
        ellipsis,
        semicolon,

        if_keyword,
        else_keyword,
        for_keyword,
        while_keyword,
        do_keyword,
        function_keyword,
        val_keyword,
        var_keyword,
        true_keyword,
        false_keyword,
        break_keyword,
        continue_keyword,
        return_keyword,
        mut_keyword,
        static_keyword,
        unsafe_keyword,
        pure_keyword,
        noexcept_keyword,
        noalloc_keyword,
        isolated_keyword,
        noreturn_keyword,
        nodiscard_keyword,
        discard_keyword,
        throw_keyword,
        try_keyword,
        catch_keyword,
        inline_keyword,
        forceinline_keyword,
        constexpr_keyword,
        consteval_keyword,
        extern_keyword,
        enum_keyword,
        struct_keyword,
        namespace_keyword,
        import_keyword,

        // Bound value projection. The source syntax is still a member access.
        enum_member_name,

        // Storage tag. The parser sees string_literal and the has_escapes flag.
        escaped_string
    };

    enum class lexical_error : std::uint8_t {
        invalid_character,
        unterminated_character,
        unterminated_string,
        unterminated_comment,
        invalid_binary,
        invalid_octal,
        invalid_decimal,
        invalid_hexadecimal,
        invalid_exponent,
        floating_overflow,
        integer_overflow
    };

    struct lexical_diagnostic {
        lexical_error error;
        std::size_t offset;
        std::size_t length;
    };

    struct comment_span {
        std::size_t offset;
        std::size_t length;
    };

    // Each boundary is a file edge or follows a line break outside a block
    // comment. file_offset is the byte offset of bytes.front() in the file.
    struct source_chunk {
        std::size_t file_offset;
        std::string_view bytes;
    };

    // Token and line offsets are relative to file_offset. Each line break contributes
    // its end offset. Diagnostics and comments use absolute file offsets.
    template<typename Offset>
    struct token_columns {
        std::size_t file_offset;
        std::vector<token_kind> kinds;
        std::vector<Offset> starts;
        std::vector<Offset> lengths;
        std::vector<std::uint64_t> integer_values;
        std::vector<double> floating_values;
        std::vector<Offset> line_starts;
        std::vector<lexical_diagnostic> diagnostics;
        std::vector<comment_span> comments;
    };

    using lexed_chunk = std::variant<token_columns<std::uint32_t>, token_columns<std::uint64_t>>;

    // Scans a complete range without appending EOF. The result owns all columns.
    [[nodiscard]] lexed_chunk lex(source_chunk source);

    // Scan only the opening tokens needed to discover namespace and import paths.
    [[nodiscard]] token_columns<std::size_t> lex_directives(std::string_view source);

    struct token {
        token_kind kind;
        std::size_t offset;
        std::size_t length;
        // The kind selects the active numeric payload.
        union {
            std::uint64_t integer_value = 0;
            double floating_value;
        };
        bool has_escapes = false;

        [[nodiscard]] std::string_view text(std::string_view file) const {
            return file.substr(offset, length);
        }

        // For a valid string_literal. The result refers to file or, for escaped
        // strings, scratch until its next modification. Keep the two disjoint.
        // Invalid escapes yield nullopt. string_value throws invalid_argument instead.
        [[nodiscard]] std::optional<std::string_view> try_string_value(std::string_view file, std::string& scratch) const;
        [[nodiscard]] std::string_view string_value(std::string_view file, std::string& scratch) const;
    };
} // namespace mamba
