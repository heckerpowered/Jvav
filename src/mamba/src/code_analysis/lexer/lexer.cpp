#include <code_analysis/lexer/lexer.h>

#include <code_analysis/lexer/scan.h>

#include <boost/charconv/from_chars.hpp>

#include <boost/nowide/utf/utf.hpp>

#include <array>
#include <iterator>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <variant>

namespace mamba {
    namespace {
        using enum token_kind;

        struct scanned_token {
            // Numeric tokens carry their values. A failed scan carries its diagnostic.
            std::variant<token_kind, std::uint64_t, double, lexical_error> result;
            std::size_t length;
        };

        scanned_token scan_identifier_or_keyword(std::string_view input) noexcept;
        scanned_token scan_number(std::string_view input) noexcept;
        scanned_token scan_string(std::string_view input, bool raw = false) noexcept;
        scanned_token scan_punctuation(std::string_view input) noexcept;

        scanned_token scan_character(std::string_view input, std::size_t prefix) noexcept {
            auto position = prefix + 1;
            while (position < input.size() && !detail::is_line_break(input[position])) {
                const auto c = input[position++];
                if (c == '\'') return { character_literal, position };
                if (c == '\\' && position < input.size() && !detail::is_line_break(input[position])) ++position;
            }
            return { lexical_error::unterminated_character, position };
        }

        scanned_token scan_token(std::string_view input) noexcept {
            const char first = input.front();
            if (first == '\'') return scan_character(input, 0);
            if (first == 'r' && input.starts_with("r\"")) {
                auto result = scan_string(input.substr(1), true);
                ++result.length;
                return result;
            }
            if (first == 'c' && (input.starts_with("c\"") || input.starts_with("cu\"") || input.starts_with("cU\""))) {
                const auto prefix = input[1] == '"' ? 1u : 2u;
                auto result = scan_string(input.substr(prefix));
                result.length += prefix;
                return result;
            }
            if (first == 'u' || first == 'U') {
                const auto prefix = input.starts_with("u8\"") ? 2u : 1u;
                if (input.size() > prefix && input[prefix] == '"') {
                    auto result = scan_string(input.substr(prefix));
                    result.length += prefix;
                    return result;
                }
                if (input.starts_with("u8'")) return scan_character(input, 2);
                if (input.size() > 1 && input[1] == '\'') return scan_character(input, 1);
            }
            if (first == '_' || detail::is_letter(first)) {
                return scan_identifier_or_keyword(input);
            }
            if (detail::is_decimal_digit(first) || (first == '.' && input.size() > 1 && detail::is_decimal_digit(input[1]))) {
                return scan_number(input);
            }
            if (first == '"') {
                return scan_string(input);
            }
            return scan_punctuation(input);
        }

        token_kind recovery_token(lexical_error error) noexcept {
            switch (error) {
                case lexical_error::invalid_character: return bad_token;
                case lexical_error::unterminated_character: return unterminated_character;
                case lexical_error::unterminated_string: return unterminated_string;
                case lexical_error::invalid_exponent:
                case lexical_error::floating_overflow: return invalid_floating;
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
            } else if (const auto* value = std::get_if<double>(&item.result)) {
                output.kinds.push_back(floating_number);
                output.floating_values.push_back(*value);
            } else {
                const auto error = std::get<lexical_error>(item.result);
                output.kinds.push_back(recovery_token(error));
                output.diagnostics.push_back({ error, output.file_offset + start, item.length });
            }
        }

        template<typename Offset, bool directives_only = false>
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
                if (input.starts_with("//")) {
                    const auto length = detail::find_line_break(input);
                    output.comments.push_back({ source.file_offset + position, length });
                    position += length;
                    continue;
                }
                if (input.starts_with("/*")) {
                    const auto close = input.find("*/", 2);
                    const auto length = close == input.npos ? input.size() : close + 2;
                    const auto offset = source.file_offset + position;
                    if (close == input.npos) output.diagnostics.push_back({ lexical_error::unterminated_comment, offset, 2 });
                    output.comments.push_back({ offset, length });
                    const auto comment = input.substr(0, length);
                    for (std::size_t i = 0; i < length;) {
                        i += detail::find_line_break(comment.substr(i));
                        if (i == length) break;
                        i += detail::line_break_width(comment.substr(i));
                        output.line_starts.push_back(static_cast<Offset>(position + i));
                    }
                    position += length;
                    continue;
                }

                if constexpr (directives_only) {
                    // Keep an angle header together in the import pre-scan. The
                    // ordinary lexer still tokenizes comparisons and templates.
                    const auto n = output.kinds.size();
                    if (input.front() == '<' && n >= 2 && output.kinds[n - 2] == import_keyword &&
                        output.kinds.back() == identifier) {
                        const auto mode = source.bytes.substr(output.starts.back(), output.lengths.back());
                        if (mode != "cpp" && mode != "objc") break;
                        const auto end = input.find_first_of(">\r\n");
                        if (end == input.npos || input[end] != '>') break;
                        append_token(output, position, { string_literal, end + 1 });
                        position += end + 1;
                        continue;
                    }
                }
                const auto item = scan_token(input);
                append_token(output, position, item);
                if constexpr (directives_only) {
                    const auto kind = output.kinds.back();
                    if (kind != namespace_keyword && kind != import_keyword && kind != identifier &&
                        kind != dot && kind != semicolon && kind != string_literal &&
                        kind != open_bracket && kind != close_bracket && kind != open_parenthesis && kind != close_parenthesis) break;
                }
                position += item.length;
            }
            return output;
        }
    } // namespace

    std::size_t detail::complete_comment_lines(std::string_view bytes, std::size_t end) noexcept {
        if (!bytes.substr(0, end).contains("/*")) return end;

        // A delimiter in a string or line comment cannot open a block. Reuse
        // the lexer's escape handling so chunk boundaries agree with lex().
        std::size_t position = 0;
        while (position < end) {
            position = bytes.substr(0, end).find_first_of("\"'/", position);
            if (position == bytes.npos) break;
            const auto input = bytes.substr(position);
            if (input.front() == '"') {
                const bool raw = position && bytes[position - 1] == 'r' &&
                    (position == 1 || !is_identifier_byte(bytes[position - 2]));
                position += scan_string(input, raw).length;
            } else if (input.front() == '\'') {
                position += scan_character(input, 0).length;
            } else if (input.starts_with("//")) {
                position += find_line_break(input);
            } else if (input.starts_with("/*")) {
                const auto close = input.find("*/", 2);
                if (close == input.npos) return bytes.size();
                position += close + 2;
                if (position > end) {
                    end = position + find_line_break(bytes.substr(position));
                    if (end == bytes.size()) return end;
                    end += line_break_width(bytes.substr(end));
                }
            } else {
                ++position;
            }
        }
        return end;
    }

    token_columns<std::size_t> lex_directives(std::string_view source) {
        return scan_chunk<std::size_t, true>({ 0, source });
    }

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
                    if (name == "try") return try_keyword;
                    if (name == "fun") return function_keyword;
                    if (name == "val") return val_keyword;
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
                    if (name == "throw") return throw_keyword;
                    if (name == "catch") return catch_keyword;
                    if (name == "while") return while_keyword;
                    if (name == "false") return false_keyword;
                    if (name == "break") return break_keyword;
                    break;
                case 6:
                    if (name == "static") return static_keyword;
                    if (name == "struct") return struct_keyword;
                    if (name == "unsafe") return unsafe_keyword;
                    if (name == "inline") return inline_keyword;
                    if (name == "import") return import_keyword;
                    if (name == "extern") return extern_keyword;
                    if (name == "return") return return_keyword;
                    break;
                case 7:
                    if (name == "noalloc") return noalloc_keyword;
                    if (name == "discard") return discard_keyword;
                    break;
                case 8:
                    if (name == "isolated") return isolated_keyword;
                    if (name == "noreturn") return noreturn_keyword;
                    if (name == "noexcept") return noexcept_keyword;
                    if (name == "continue") return continue_keyword;
                    break;
                case 9:
                    if (name == "nodiscard") return nodiscard_keyword;
                    if (name == "constexpr") return constexpr_keyword;
                    if (name == "consteval") return consteval_keyword;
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
            if (input.starts_with("0o") || input.starts_with("0O")) {
                return { 8, 2, lexical_error::invalid_octal };
            }
            return { 10, 0, lexical_error::invalid_decimal };
        }

        bool starts_exponent(std::string_view suffix) noexcept {
            if (!suffix.starts_with('e') && !suffix.starts_with('E')) return false;
            return suffix.size() == 1 || (!detail::is_letter(suffix[1]) && suffix[1] != '_');
        }

        bool decimal_point(std::string_view suffix) noexcept {
            if (!suffix.starts_with('.') || suffix.starts_with("..")) return false;
            if (suffix.size() == 1 || (!detail::is_letter(suffix[1]) && suffix[1] != '_')) return true;
            // Keep the dot in 1.length or 1.encoding available for member access.
            return suffix.size() > 2 && starts_exponent(suffix.substr(1)) &&
                   (detail::is_decimal_digit(suffix[2]) || suffix[2] == '+' || suffix[2] == '-');
        }

        scanned_token scan_floating(std::string_view input, std::size_t length) noexcept {
            if (input[length] == '.') {
                ++length;
                length += detail::scan_prefix(input.substr(length), detail::is_decimal_digit);
            }
            if (starts_exponent(input.substr(length))) {
                ++length;
                if (length < input.size() && (input[length] == '+' || input[length] == '-')) ++length;
                const auto digits = detail::scan_prefix(input.substr(length), detail::is_decimal_digit);
                if (!digits) return { lexical_error::invalid_exponent, length };
                length += digits;
            }

            const auto end = input.data() + length;
            // Parse at the literal's declared precision to avoid double rounding.
            // A binary32 value is exactly representable in the token's double slot.
            auto parse = [&](auto value) -> scanned_token {
                const auto [next, error] = boost::charconv::from_chars_erange(input.data(), end, value);
                if (error == std::errc::result_out_of_range) {
                    if (value == 0) return { 0.0, length };
                    return { lexical_error::floating_overflow, length };
                }
                if (error != std::errc{} || next != end) return { lexical_error::invalid_decimal, length };
                return { static_cast<double>(value), length };
            };
            if (length < input.size() && (input[length] == 'f' || input[length] == 'F')) {
                ++length;
                return parse(0.0f);
            }
            return parse(0.0);
        }

        scanned_token scan_number(std::string_view input) noexcept {
            const auto format = identify_integer_format(input);
            const auto digits = input.substr(format.prefix_length);

            // Keep out-of-base decimal digits in the same diagnostic (e.g. 0b102).
            const auto digit_count = format.base == 16
                ? detail::scan_prefix(digits, detail::is_hexadecimal_digit)
                : detail::scan_prefix(digits, detail::is_decimal_digit);
            const auto length = format.prefix_length + digit_count;
            // Only an explicit base prefix rules out a decimal float.
            const auto suffix = input.substr(length);
            if (!format.prefix_length && (decimal_point(suffix) || starts_exponent(suffix))) {
                return scan_floating(input, length);
            }
            if (digit_count == 0) {
                return { format.invalid_literal, length };
            }

            std::uint64_t value = 0;
            const auto end = digits.data() + digit_count;
            const auto [next, error] = std::from_chars(digits.data(), end, value, format.base);
            if (error == std::errc::result_out_of_range) {
                if (next != end) return { format.invalid_literal, length };
                return { wide_number, length };
            }
            if (error != std::errc{} || next != end) {
                return { format.invalid_literal, length };
            }
            return { value, length };
        }

        scanned_token scan_string(std::string_view input, bool raw) noexcept {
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

                if (raw) {
                    ++position;
                    continue;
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
            token_kind doubled_with_equals = bad_token;
        };

        constexpr auto punctuation_table = [] {
            std::array<punctuation, 256> table{};
            table['+'] = { plus, plus_equals };
            table['-'] = { minus, minus_equals };
            table['*'] = { star, star_equals };
            table['/'] = { slash, slash_equals };
            table['%'] = { percent, percent_equals };
            table['^'] = { hat, hat_equals };
            table['&'] = { ampersand, ampersand_equals, double_ampersand };
            table['|'] = { pipe, pipe_equals, double_pipe };
            table['='] = { equals, double_equals };
            table['?'] = { question, bad_token, coalesce };
            table['!'] = { bang, bang_equals };
            table['<'] = { less, less_equals, shift_left, shift_left_equals };
            table['>'] = { greater, greater_equals, shift_right, shift_right_equals };
            table['~'] = { tilde };
            table['('] = { open_parenthesis };
            table[')'] = { close_parenthesis };
            table['{'] = { open_brace };
            table['}'] = { close_brace };
            table[':'] = { colon };
            table[','] = { comma };
            table['.'] = { dot };
            table['['] = { open_bracket };
            table[']'] = { close_bracket };
            table[';'] = { semicolon };
            return table;
        }();

        scanned_token scan_punctuation(std::string_view input) noexcept {
            const auto first = static_cast<unsigned char>(input.front());
            if (first == '<' && input.starts_with("<=>")) return { three_way, 3 };
            if (first == '.' && input.starts_with("..<")) return { range_until, 3 };
            if (first == '.' && input.starts_with("...")) return { ellipsis, 3 };
            if (first == '.' && input.starts_with("..")) return { range_closed, 2 };
            const auto entry = punctuation_table[first];
            if (entry.single == bad_token) {
                return { lexical_error::invalid_character, 1 };
            }
            if (input.size() >= 2) {
                if (input[1] == '=' && entry.with_equals != bad_token) {
                    return { entry.with_equals, 2 };
                }
                if (input[1] == input[0] && entry.doubled != bad_token) {
                    if (input.size() >= 3 && input[2] == '=' && entry.doubled_with_equals != bad_token) {
                        return { entry.doubled_with_equals, 3 };
                    }
                    return { entry.doubled, 2 };
                }
            }
            return { entry.single, 1 };
        }
    } // namespace

    std::optional<std::uint32_t> detail::decode_character(std::string_view text) {
        using namespace boost::nowide::utf;
        if (text.empty()) return std::nullopt;
        if (text.front() != '\\') {
            auto cursor = text.begin();
            const auto value = utf_traits<char>::decode(cursor, text.end());
            if (cursor != text.end() || !is_valid_codepoint(value)) return std::nullopt;
            return value;
        }

        if (text.size() < 2) return std::nullopt;
        const auto escape = text[1];
        if (escape == 'x' || escape == 'u' || escape == 'U') {
            text.remove_prefix(2);
            if ((escape == 'u' && text.size() != 4) || (escape == 'U' && text.size() != 8)) return std::nullopt;
            std::uint32_t value{};
            const auto end = text.data() + text.size();
            const auto parsed = std::from_chars(text.data(), end, value, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
            if (escape != 'x' && !is_valid_codepoint(value)) return std::nullopt;
            return value;
        }
        if (text.size() != 2) return std::nullopt;
        switch (escape) {
            case '\\': case '\'': case '"': return escape;
            case '0': return 0;
            case 'a': return '\a';
            case 'b': return '\b';
            case 'f': return '\f';
            case 'n': return '\n';
            case 'r': return '\r';
            case 't': return '\t';
            case 'v': return '\v';
            default: return std::nullopt;
        }
    }

    std::optional<std::string_view> token::try_string_value(std::string_view file, std::string& scratch) const {
        if (kind != token_kind::string_literal || length < 2) return std::nullopt;
        auto contents = text(file);
        const auto quote = contents.find('"');
        if (quote == contents.npos || quote + 1 >= contents.size() || contents.back() != '"') return std::nullopt;
        const bool raw = contents.starts_with("r\"");
        contents.remove_prefix(quote + 1);
        contents.remove_suffix(1);
        if (raw || !has_escapes) return contents;

        scratch.clear();
        scratch.reserve(contents.size());
        while (!contents.empty()) {
            const auto slash = contents.find('\\');
            scratch.append(contents.substr(0, slash));
            if (slash == contents.npos) break;
            contents.remove_prefix(slash);
            if (contents.size() < 2) return std::nullopt;
            const auto size = contents[1] == 'u' ? 6u : contents[1] == 'U' ? 10u : contents[1] == 'x' ? 4u : 2u;
            if (contents.size() < size) return std::nullopt;
            const auto scalar = detail::decode_character(contents.substr(0, size));
            if (!scalar) return std::nullopt;
            boost::nowide::utf::utf_traits<char>::encode(*scalar, std::back_inserter(scratch));
            contents.remove_prefix(size);
        }
        return std::string_view(scratch);
    }

    std::string_view token::string_value(std::string_view file, std::string& scratch) const {
        if (const auto value = try_string_value(file, scratch)) return *value;
        throw std::invalid_argument("Expected a valid string literal");
    }
} // namespace mamba
