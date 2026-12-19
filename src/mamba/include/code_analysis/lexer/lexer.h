#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mamba {
    enum class token_kind : std::uint8_t {
        bad_token,
        end_of_file,
        identifier,
        number,
        string_literal,
        invalid_integer,
        unterminated_string,

        plus,
        minus,
        star,
        slash,
        hat,
        ampersand,
        pipe,
        tilde,
        bang,
        equals,
        less,
        greater,
        plus_equals,
        minus_equals,
        star_equals,
        slash_equals,
        hat_equals,
        ampersand_equals,
        pipe_equals,
        double_ampersand,
        double_pipe,
        double_equals,
        bang_equals,
        less_equals,
        greater_equals,
        open_parenthesis,
        close_parenthesis,
        open_brace,
        close_brace,
        colon,
        comma,
        dot,
        semicolon,

        if_keyword,
        else_keyword,
        for_keyword,
        while_keyword,
        do_keyword,
        function_keyword,
        let_keyword,
        var_keyword,
        true_keyword,
        false_keyword,
        break_keyword,
        continue_keyword,
        return_keyword,
        mut_keyword,
        pure_keyword,
        inline_keyword,
        forceinline_keyword,
        const_keyword,
        extern_keyword,
        enum_keyword,
        namespace_keyword,
        import_keyword,

        // Storage tag. The parser sees string_literal and the has_escapes flag.
        escaped_string
    };

    enum class lexical_error : std::uint8_t {
        invalid_character,
        unterminated_string,
        invalid_binary,
        invalid_octal,
        invalid_decimal,
        invalid_hexadecimal,
        integer_overflow
    };

    struct lexical_diagnostic {
        lexical_error error;
        std::size_t offset;
        std::size_t length;
    };

    // The borrowed range must start and end at a file boundary or after a complete
    // line break. file_offset is the byte offset of bytes.front() in the file.
    struct source_chunk {
        std::size_t file_offset;
        std::string_view bytes;
    };

    // Token and line offsets are relative to file_offset. Each line break contributes
    // its end offset. Diagnostics use absolute file offsets. Only numbers occupy values.
    template<typename Offset>
    struct token_columns {
        std::size_t file_offset;
        std::vector<token_kind> kinds;
        std::vector<Offset> starts;
        std::vector<Offset> lengths;
        std::vector<std::uint64_t> integer_values;
        std::vector<Offset> line_starts;
        std::vector<lexical_diagnostic> diagnostics;
    };

    using lexed_chunk = std::variant<token_columns<std::uint32_t>, token_columns<std::uint64_t>>;

    // Scans a complete range without appending EOF. The result owns all columns.
    [[nodiscard]] lexed_chunk lex(source_chunk source);

    struct token {
        token_kind kind;
        std::size_t offset;
        std::size_t length;
        std::uint64_t integer_value = 0;
        bool has_escapes = false;

        [[nodiscard]] std::string_view text(std::string_view file) const {
            return file.substr(offset, length);
        }

        // For a valid string_literal. The result borrows file or, for escaped
        // strings, scratch until its next modification. Keep the two disjoint.
        [[nodiscard]] std::string_view string_value(std::string_view file, std::string& scratch) const;
    };
} // namespace mamba
