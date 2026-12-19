#include <code_analysis/lexer/lexer.h>

#include <code_analysis/lexer/scan.h>

#include <array>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <variant>

namespace mamba {
    namespace {
        using enum token_kind;

        struct scanned_token {
            // Only an integer carries a value. A failed scan carries its diagnostic.
            std::variant<token_kind, std::uint64_t, lexical_error> result;
            std::size_t length;
        };

        scanned_token scan_identifier_or_keyword(std::string_view input) noexcept;
        scanned_token scan_integer(std::string_view input) noexcept;
        scanned_token scan_string(std::string_view input) noexcept;
        scanned_token scan_punctuation(std::string_view input) noexcept;

        scanned_token scan_token(std::string_view input) noexcept {
            const char first = input.front();
            if (first == '_' || detail::is_letter(first)) {
                return scan_identifier_or_keyword(input);
            }
            if (detail::is_decimal_digit(first)) {
                return scan_integer(input);
            }
            if (first == '"') {
                return scan_string(input);
            }
            return scan_punctuation(input);
        }

        token_kind recovery_token(lexical_error error) noexcept {
            switch (error) {
                case lexical_error::invalid_character: return bad_token;
                case lexical_error::unterminated_string: return unterminated_string;
                default: return invalid_integer;
            }
        }

        template<typename Offset>
        void append_token(token_columns<Offset>& output, std::size_t start, const scanned_token& item) {
            output.starts.push_back(static_cast<Offset>(start));
            output.lengths.push_back(static_cast<Offset>(item.length));
            if (const auto* kind = std::get_if<token_kind>(&item.result)) {
                output.kinds.push_back(*kind);
            } else if (const auto* value = std::get_if<std::uint64_t>(&item.result)) {
                output.kinds.push_back(number);
                output.integer_values.push_back(*value);
            } else {
                const auto error = std::get<lexical_error>(item.result);
                output.kinds.push_back(recovery_token(error));
                output.diagnostics.push_back({ error, output.file_offset + start, item.length });
            }
        }

        template<typename Offset>
        token_columns<Offset> scan_chunk(source_chunk source) {
            token_columns<Offset> output{};
            output.file_offset = source.file_offset;

            std::size_t position = 0;
            while (position < source.bytes.size()) {
                const auto input = source.bytes.substr(position);
                if (detail::is_horizontal_space(input.front())) {
                    position += detail::scan_prefix(input, detail::is_horizontal_space);
                    continue;
                }
                if (detail::is_line_break(input.front())) {
                    position += detail::line_break_width(input);
                    output.line_starts.push_back(static_cast<Offset>(position));
                    continue;
                }

                const auto item = scan_token(input);
                append_token(output, position, item);
                position += item.length;
            }
            return output;
        }
    } // namespace

    lexed_chunk lex(source_chunk source) {
        if (source.bytes.size() > std::numeric_limits<std::size_t>::max() - source.file_offset) {
            throw std::length_error("Source interval exceeds the file offset range");
        }
        if (source.bytes.size() <= std::numeric_limits<std::uint32_t>::max()) {
            return scan_chunk<std::uint32_t>(source);
        }
        return scan_chunk<std::uint64_t>(source);
    }

    namespace {
        token_kind classify_keyword(std::string_view name) noexcept {
            switch (name.size()) {
                case 2:
                    if (name == "if") return if_keyword;
                    if (name == "do") return do_keyword;
                    break;
                case 3:
                    if (name == "fun") return function_keyword;
                    if (name == "let") return let_keyword;
                    if (name == "var") return var_keyword;
                    if (name == "for") return for_keyword;
                    if (name == "mut") return mut_keyword;
                    break;
                case 4:
                    if (name == "enum") return enum_keyword;
                    if (name == "else") return else_keyword;
                    if (name == "true") return true_keyword;
                    if (name == "pure") return pure_keyword;
                    break;
                case 5:
                    if (name == "while") return while_keyword;
                    if (name == "false") return false_keyword;
                    if (name == "break") return break_keyword;
                    if (name == "const") return const_keyword;
                    break;
                case 6:
                    if (name == "inline") return inline_keyword;
                    if (name == "import") return import_keyword;
                    if (name == "extern") return extern_keyword;
                    if (name == "return") return return_keyword;
                    break;
                case 8:
                    if (name == "continue") return continue_keyword;
                    break;
                case 9:
                    if (name == "namespace") return namespace_keyword;
                    break;
                case 11:
                    if (name == "forceinline") return forceinline_keyword;
                    break;
            }
            return identifier;
        }

        scanned_token scan_identifier_or_keyword(std::string_view input) noexcept {
            const auto length = detail::scan_prefix(input, detail::is_identifier_byte);
            return { classify_keyword(input.substr(0, length)), length };
        }

        struct integer_format {
            int base;
            std::size_t prefix_length;
            lexical_error invalid_literal;
        };

        integer_format identify_integer_format(std::string_view input) noexcept {
            if (input.starts_with("0x") || input.starts_with("0X")) {
                return { 16, 2, lexical_error::invalid_hexadecimal };
            }
            if (input.starts_with("0b") || input.starts_with("0B")) {
                return { 2, 2, lexical_error::invalid_binary };
            }
            // A leading zero selects octal only when followed by an octal digit.
            if (input.size() >= 2 && input[0] == '0' && input[1] >= '0' && input[1] <= '7') {
                return { 8, 0, lexical_error::invalid_octal };
            }
            return { 10, 0, lexical_error::invalid_decimal };
        }

        scanned_token scan_integer(std::string_view input) noexcept {
            const auto format = identify_integer_format(input);
            const auto digits = input.substr(format.prefix_length);

            // Keep out-of-base decimal digits in the same diagnostic (e.g. 0b102).
            const auto digit_count = format.base == 16
                ? detail::scan_prefix(digits, detail::is_hexadecimal_digit)
                : detail::scan_prefix(digits, detail::is_decimal_digit);
            const auto length = format.prefix_length + digit_count;
            if (digit_count == 0) {
                return { format.invalid_literal, length };
            }

            std::uint64_t value = 0;
            const auto end = digits.data() + digit_count;
            const auto [next, error] = std::from_chars(digits.data(), end, value, format.base);
            if (error == std::errc::result_out_of_range) {
                return { lexical_error::integer_overflow, length };
            }
            if (error != std::errc{} || next != end) {
                return { format.invalid_literal, length };
            }
            return { value, length };
        }

        scanned_token scan_string(std::string_view input) noexcept {
            auto kind = string_literal;
            std::size_t position = 1; // After the opening quote.
            while (position < input.size()) {
                position += detail::scan_prefix(input.substr(position), detail::is_plain_string_byte);
                if (position == input.size() || detail::is_line_break(input[position])) {
                    break;
                }
                if (input[position] == '"') {
                    return { kind, position + 1 };
                }

                // The backslash belongs to this token even if the escape is incomplete.
                ++position;
                if (position == input.size() || detail::is_line_break(input[position])) {
                    break;
                }
                kind = escaped_string;
                ++position;
            }
            return { lexical_error::unterminated_string, position };
        }

        struct punctuation {
            token_kind single = bad_token;
            token_kind with_equals = bad_token;
            token_kind doubled = bad_token;
        };

        constexpr auto punctuation_table = [] {
            std::array<punctuation, 256> table{};
            table['+'] = { plus, plus_equals };
            table['-'] = { minus, minus_equals };
            table['*'] = { star, star_equals };
            table['/'] = { slash, slash_equals };
            table['^'] = { hat, hat_equals };
            table['&'] = { ampersand, ampersand_equals, double_ampersand };
            table['|'] = { pipe, pipe_equals, double_pipe };
            table['='] = { equals, double_equals };
            table['!'] = { bang, bang_equals };
            table['<'] = { less, less_equals };
            table['>'] = { greater, greater_equals };
            table['~'] = { tilde };
            table['('] = { open_parenthesis };
            table[')'] = { close_parenthesis };
            table['{'] = { open_brace };
            table['}'] = { close_brace };
            table[':'] = { colon };
            table[','] = { comma };
            table['.'] = { dot };
            table[';'] = { semicolon };
            return table;
        }();

        scanned_token scan_punctuation(std::string_view input) noexcept {
            const auto first = static_cast<unsigned char>(input.front());
            const auto entry = punctuation_table[first];
            if (entry.single == bad_token) {
                return { lexical_error::invalid_character, 1 };
            }
            if (input.size() >= 2) {
                if (input[1] == '=' && entry.with_equals != bad_token) {
                    return { entry.with_equals, 2 };
                }
                if (input[1] == input[0] && entry.doubled != bad_token) {
                    return { entry.doubled, 2 };
                }
            }
            return { entry.single, 1 };
        }
    } // namespace

    std::string_view token::string_value(std::string_view file, std::string& scratch) const {
        if (kind != token_kind::string_literal || length < 2) {
            throw std::invalid_argument("Expected a complete string literal");
        }
        const auto contents = text(file).substr(1, length - 2);
        if (!has_escapes) {
            return contents;
        }

        scratch.clear();
        scratch.reserve(contents.size());
        for (std::size_t i = 0; i < contents.size(); ++i) {
            if (contents[i] == '\\') {
                ++i;
            }
            scratch.push_back(contents.at(i));
        }
        return scratch;
    }
} // namespace mamba
