#include <quick_fixes.h>
#include <messages.h>

#include <algorithm>
#include <limits>

namespace jvav {
    using namespace mamba;

    namespace {
        std::string_view punctuation(token_kind kind) {
            using enum token_kind;
            switch (kind) {
                case open_parenthesis: return "(";
                case close_parenthesis: return ")";
                case open_bracket: return "[";
                case close_bracket: return "]";
                case open_brace: return "{";
                case close_brace: return "}";
                case greater: return ">";
                case less: return "<";
                case star: return "*";
                case double_equals: return "==";
                case double_pipe: return "||";
                case double_ampersand: return "&&";
                case range_closed: return "..";
                case semicolon: return ";";
                case comma: return ",";
                case colon: return ":";
                case equals: return "=";
                case dot: return ".";
                case minus: return "->";
                case function_keyword: return "fun";
                case import_keyword: return "import";
                case else_keyword: return "else";
                case while_keyword: return "while";
                case catch_keyword: return "catch";
                case if_keyword: return "if";
                case val_keyword: return "val";
                case var_keyword: return "var";
                case return_keyword: return "return";
                default: return {};
            }
        }

        bool single_number(std::string_view spelling) {
            return std::visit([&](const auto& tokens) {
                using enum token_kind;
                return tokens.kinds.size() == 1 && tokens.lengths.front() == spelling.size() &&
                    (tokens.kinds.front() == number || tokens.kinds.front() == wide_number || tokens.kinds.front() == floating_number);
            }, lex({0, spelling}));
        }
    }

    void analysis::quick_fixes::character_fixes(const diagnostic_site& site) {
        const auto span = site.span;
        const auto glyph = span.text(text);
        static constexpr std::pair<std::string_view, std::string_view> pairs[]{{"“", "”"}, {"‘", "’"}, {"＂", "＂"}, {"＇", "＇"}};
        for (const auto& [left, right] : pairs) {
            if (glyph != left && glyph != right) continue;
            const auto open = glyph == left ? span.offset : text.rfind(left, span.offset);
            if (open == text.npos) continue;
            const auto close = text.find(right, open + left.size());
            if (close == text.npos || (close != span.offset && open != span.offset)) continue;
            const auto body = text.substr(open + left.size(), close - open - left.size());
            if (body.find_first_of("\r\n\\\"") != text.npos) continue;
            offer(site, {{open, close + right.size() - open}, "\"" + std::string(body) + "\"",
                chinese ? "将这对引号改为英文双引号" : "Use straight double quotes for this string"}, false);
            if (body.size() == 1 && body != "'")
                offer(site, {{open, close + right.size() - open}, "'" + std::string(body) + "'",
                    chinese ? "改为字符字面量" : "Use a character literal"}, false);
            return;
        }
        static constexpr std::pair<std::string_view, std::string_view> ascii[]{
            {"，", ","}, {"。", "."}, {"．", "."}, {"：", ":"}, {"；", ";"}, {"（", "("}, {"）", ")"}, {"【", "["}, {"】", "]"},
            {"［", "["}, {"］", "]"}, {"｛", "{"}, {"｝", "}"}, {"＜", "<"}, {"＞", ">"}, {"！", "!"}, {"？", "?"}, {"＝", "="},
            {"＋", "+"}, {"－", "-"}, {"−", "-"}, {"×", "*"}, {"÷", "/"}, {"＊", "*"}, {"／", "/"}, {"％", "%"}, {"＆", "&"},
            {"｜", "|"}, {"≤", "<="}, {"≥", ">="}, {"≠", "!="}, {"→", "->"}, {"⇒", "->"}, {"…", "..."},
            {"“", "\""}, {"”", "\""}, {"‘", "'"}, {"’", "'"}, {"＂", "\""}, {"＇", "'"}
        };
        for (const auto& [original, token] : ascii) {
            if (glyph != original) continue;
            const auto title = (chinese ? "将 " : "Replace ") + std::string(original) + (chinese ? " 改为 " : " with ") + std::string(token);
            offer(site, {span, std::string(token), title}, false);
            return;
        }
        const auto before = span.offset ? text[span.offset - 1] : ' ';
        const auto after = end_of(span) < text.size() ? text[end_of(span)] : ' ';
        const bool separates = identifier_characters.contains(before) && identifier_characters.contains(after);
        if (separates || glyph == "\u00a0" || glyph == "\u3000")
            offer(site, {span, " ", chinese ? "替换为普通空格" : "Replace with an ordinary space"}, false);
        if (separates) offer(site, {span, "_", chinese ? "用下划线连接标识符" : "Join the identifier with an underscore"}, false);
        if (glyph == "\u200b" || glyph == "\ufeff" || glyph == "\u00a0" || glyph == "\u3000" || glyph.size() == 1)
            offer(site, {span, {}, chinese ? "移除无效字符" : "Remove invalid character"}, false);
        else {
            auto end = end_of(span);
            while (end < text.size() && static_cast<unsigned char>(text[end]) >= 128) ++end;
            if (!span.offset || static_cast<unsigned char>(before) < 128)
                offer(site, {{span.offset, end - span.offset}, "\"" + std::string(text.substr(span.offset, end - span.offset)) + "\"",
                    chinese ? "将文本写为字符串字面量" : "Quote the text as a string literal"}, false);
        }
    }

    void analysis::quick_fixes::number_fixes(const diagnostic_site& site, lexical_error error) {
        using enum lexical_error;
        auto span = site.span;
        if (!span.length || span.length > 1024) return;
        const auto word = span.text(text);
        auto replace = [&](std::string value, std::string_view description) {
            if (value == word || !single_number(value)) return;
            auto title = std::string(description);
            if (value.size() < 48) title += " " + value;
            offer(site, {span, std::move(value), title}, false);
        };
        if (error == invalid_exponent) {
            const auto exponent = word.find_last_of("eE");
            if (exponent == word.npos) return;
            replace(std::string(word) + "0", chinese ? "补全指数为" : "Complete the exponent as");
            replace(std::string(word) + "1", chinese ? "补全指数为" : "Complete the exponent as");
            replace(std::string(word.substr(0, exponent)), chinese ? "移除未完成的指数，使用" : "Drop the incomplete exponent and use");
            return;
        }
        if (error == floating_overflow) {
            const bool single = word.ends_with('f') || word.ends_with('F');
            if (single) replace(std::string(word.substr(0, word.size() - 1)), chinese ? "使用 double 字面量" : "Use a double literal");
            const auto exponent = word.find_last_of("eE");
            if (exponent != word.npos) {
                auto adjusted = std::string(word.substr(0, exponent + 1));
                adjusted += single ? "37f" : "307";
                replace(std::move(adjusted), chinese ? "减小指数，使用" : "Reduce the exponent to get");
            }
            replace(single ? "3.4028235e38f" : "1.7976931348623157e308", chinese ? "使用该类型的最大有限值" : "Use the largest finite value");
            return;
        }
        if (error == integer_overflow) {
            replace(std::to_string(std::numeric_limits<std::uint64_t>::max()), chinese ? "使用 uint64 最大值" : "Use the maximum uint64 value");
            return;
        }
        const bool decimal = error == invalid_decimal;
        if (!decimal && word.size() < 2) return;
        const auto prefix = std::string(word.substr(0, decimal ? 0 : 2));
        const auto digits = std::string(word.substr(prefix.size()));
        if (digits.empty()) {
            replace(prefix + "0", chinese ? "补全字面量" : "Complete the literal as");
            replace(prefix + "1", chinese ? "补全字面量" : "Complete the literal as");
            return;
        }
        replace(digits, chinese ? "按十进制解释" : "Use decimal");
        if (error == invalid_binary) replace("0o" + digits, chinese ? "按八进制解释" : "Use octal");
        if (error != invalid_hexadecimal) replace("0x" + digits, chinese ? "按十六进制解释" : "Use hexadecimal");
        auto valid = digits;
        const std::string_view alphabet = error == invalid_binary ? "01" : error == invalid_octal ? "01234567" :
            decimal ? "0123456789" : "0123456789abcdefABCDEF";
        std::erase_if(valid, [&](char digit) { return !alphabet.contains(digit); });
        if (!valid.empty()) replace(prefix + valid, chinese ? "移除无效数字，使用" : "Remove invalid digits and use");
        valid = digits;
        for (auto& digit : valid) if (!alphabet.contains(digit)) digit = '0';
        replace(prefix + valid, chinese ? "将无效数字替换为零，使用" : "Replace invalid digits with zero to get");
    }

    void analysis::quick_fixes::punctuation_fix(source_span diagnostic, source_span span, token_kind kind) {
        const auto token = punctuation(kind);
        if (token.empty()) return;
        if (span.length && has_comment(span)) return;
        if (kind == token_kind::minus && text.substr(diagnostic.offset).starts_with("=>")) {
            offer({diagnostic, "syntax", {}}, {{diagnostic.offset, 2}, "->", chinese ? "将 => 改为 ->" : "Change => to ->"}, false);
            return;
        }
        if (kind == token_kind::minus && diagnostic.text(text) == ">") {
            offer({diagnostic, "syntax", {}}, {{diagnostic.offset, 0}, "-", chinese ? "补全 ->" : "Complete ->"}, false);
            return;
        }
        const auto found = diagnostic.text(text);
        if (!span.length && found.size() == 1 && token != found &&
            ((std::string_view(")]}").contains(found) && std::string_view(")]}").contains(token)) ||
             (std::string_view("=:,;").contains(found) && std::string_view("=:,;").contains(token)))) {
            const auto title = (chinese ? "将 '" : "Change '") + std::string(found) + (chinese ? "' 改为 '" : "' to '") + std::string(token) + "'";
            offer({diagnostic, "syntax", {}}, {diagnostic, std::string(token), title}, false);
        }
        auto insert = std::string(token);
        if ((token == "=" || token == "{" || token.size() > 1) && span.offset && !std::string_view(" \t\r\n").contains(text[span.offset - 1]))
            insert.insert(0, " ");
        if ((std::string_view("=;,:{").contains(token) || token.size() > 1) && end_of(span) < text.size() &&
            !std::string_view(" \t\r\n)]};").contains(text[end_of(span)])) insert += ' ';
        if (token == "}" && diagnostic.offset == text.size() && text.ends_with('\n')) {
            span.offset = text.size();
            insert += text.ends_with("\r\n") ? "\r\n" : "\n";
        }
        auto title = std::string(chinese ? "插入 '" : "Insert '") + std::string(token) + "'";
        if (span.length && token == ";") title = chinese ? "将 ':' 改为 ';'" : "Replace ':' with ';'";
        if (span.length && token == ">") title = chinese ? "将箭头写为 ->" : "Join arrow tokens as ->";
        offer({diagnostic, "syntax", {}}, {span, std::move(insert), title}, false);
    }

    void analysis::quick_fixes::syntax_correction(source_span span, syntax_diagnostic::correction fix) {
        const diagnostic_site site{span, "syntax", {}};
        const auto word = span.text(text);
        using enum syntax_diagnostic::correction;
        if (fix == empty_match) {
            if (word == "}") offer(site, {{span.offset, 0}, "else -> {} ", chinese ? "添加空的 else 分支" : "Add an empty else arm"}, false);
            return;
        }
        if (fix == duplicate_modifier) {
            const auto next = std::min(text.size(), text.find_first_not_of(" \t", end_of(span)));
            offer(site, {{span.offset, next - span.offset}, {}, chinese ? "移除重复的修饰符" : "Remove duplicate modifier"});
            return;
        }
        if (fix == arrow || fix == binding_in) {
            if (span.offset == text.size()) return;
            if (fix == arrow && text.substr(span.offset).starts_with("=>"))
                offer(site, {{span.offset, 2}, "->", chinese ? "将 => 改为 ->" : "Change => to ->"}, false);
            else if (fix == arrow) offer(site, {{span.offset, 0}, "-> ", chinese ? "插入 ->" : "Insert ->"}, false);
            else offer(site, {{span.offset, 0}, "in ", chinese ? "插入 in" : "Insert in"}, false);
            return;
        }
        const auto quote = word.find('\'');
        if (quote == word.npos || !word.ends_with('\'') || word.size() < quote + 2) return;
        const auto contents = word.substr(quote + 1, word.size() - quote - 2);
        if (fix == character16 || fix == character32) {
            if (fix == character16) offer(site, {{span.offset, quote}, "u", chinese ? "改用 char16 字面量" : "Use a char16 literal"}, false);
            offer(site, {{span.offset, quote}, "U", chinese ? "改用 char32 字面量" : "Use a char32 literal"}, false);
        }
        if (contents.find_first_of("\\\"") == text.npos && quote == 0)
            offer(site, {span, "\"" + std::string(contents) + "\"", chinese ? "改为字符串字面量" : "Use a string literal"}, false);
    }

    void analysis::quick_fixes::syntax_fixes() {
        for (const auto& issue : unit.syntax.syntax_diagnostics) {
            if (end_of(issue.span) > text.size()) continue;
            if (intersects(issue.span) && !source.conditional) syntax_options(issue);
            if (const auto* fix = std::get_if<syntax_diagnostic::correction>(&issue.fix)) {
                if (intersects(issue.span)) syntax_correction(issue.span, *fix);
                continue;
            }
            if (const auto* misplaced = std::get_if<syntax_diagnostic::misplaced_argument>(&issue.fix)) {
                if (source.conditional || !intersects(issue.span)) continue;
                for (const auto& node : tree.nodes) {
                    const auto* call = std::get_if<call_expression>(&node.value);
                    if (!call || call->labels.empty() || call->labels.front().offset != misplaced->first_label.offset) continue;
                    positional_arguments({issue.span, "syntax", {}}, call->labels, end_of(node.span));
                    break;
                }
                continue;
            }
            const auto* expected = std::get_if<syntax_diagnostic::expected_token>(&issue.fix);
            if (!expected) continue;
            const auto [kind, span, alternative, accepts_newline] = *expected;
            if ((!intersects(issue.span) && !intersects(span)) || end_of(span) > text.size()) continue;
            if (source.conditional && span.offset < issue.span.offset &&
                text.substr(span.offset, issue.span.offset - span.offset).find_first_of("\r\n") != text.npos) continue;
            if (!intersects(issue.span) && !source.conditional) syntax_options(issue);
            if (alternative != token_kind::bad_token) punctuation_fix(issue.span, span, alternative);
            punctuation_fix(issue.span, span, kind);
            if (accepts_newline && span.offset <= issue.span.offset &&
                text.substr(span.offset, issue.span.offset - span.offset).find_first_not_of(" \t") == text.npos) {
                const auto separator = (text.contains("\r\n") ? "\r\n" : "\n") + indent_at(span.offset);
                offer({issue.span, "syntax", {}}, {{span.offset, issue.span.offset - span.offset}, separator,
                      chinese ? "将下一条语句移到新行" : "Start the next statement on a new line"}, false);
            }
        }
        if (!automatic && !source.conditional) {
            for (const auto& issue : unit.syntax.syntax_diagnostics) {
                if (!remaining_parses) break;
                if (issue.severity == diagnostic_severity::error && intersects(issue.span) && end_of(issue.span) <= text.size() &&
                    !offered_sites.contains({issue.span.offset, issue.span.length, "syntax"})) syntax_recovery(issue);
            }
        }
        for (const auto& issue : unit.syntax.lexical.diagnostics) {
            source_span span{issue.offset, issue.length};
            if (end_of(span) > text.size()) continue;
            // The lexer reports invalid UTF-8 bytes separately. Match the
            // complete character underlined by compiler_diagnostics.
            if (issue.error == lexical_error::invalid_character) {
                auto continuation = [&](std::size_t i) { return i < text.size() && (static_cast<unsigned char>(text[i]) & 0xc0) == 0x80; };
                if (continuation(span.offset)) continue;
                while (continuation(end_of(span))) ++span.length;
            }
            const diagnostic_site site{span, "syntax", {}};
            if (issue.error == lexical_error::unterminated_comment) {
                if (!source.conditional && (intersects(span) || last == text.size()))
                    offer(site, {{text.size(), 0}, "*/", chinese ? "闭合块注释" : "Close block comment"}, false);
                continue;
            }
            if (!intersects(span)) continue;
            if (issue.error == lexical_error::invalid_character) {
                character_fixes(site);
                continue;
            }
            if (issue.error != lexical_error::unterminated_string && issue.error != lexical_error::unterminated_character) {
                number_fixes(site, issue.error);
                continue;
            }
            const bool string = issue.error == lexical_error::unterminated_string;
            const auto quote = string ? "\"" : "'";
            auto escaped = [&](std::size_t offset) {
                auto start = offset;
                while (start > span.offset && text[start - 1] == '\\') --start;
                return (offset - start) % 2 != 0;
            };
            // An unterminated literal consumes the rest of the line, including
            // the closing delimiters of a surrounding call or subscript.
            const auto literal = span.text(text);
            const auto suffix = literal.find_last_not_of(")]}; \t") + 1;
            if (suffix < literal.size() && literal.substr(suffix).find_first_of(")]};") != text.npos &&
                suffix > literal.find(quote) + 1 && !escaped(span.offset + suffix))
                offer(site, {{span.offset + suffix, 0}, quote, chinese ? "在末尾标点前补上引号" : "Close literal before trailing punctuation"}, false);
            if (escaped(end_of(span))) {
                offer(site, {{end_of(span), 0}, "\\" + std::string(quote), chinese ? "转义末尾的反斜杠并闭合引号" : "Escape the trailing backslash and close the literal"}, false);
                offer(site, {{end_of(span) - 1, 1}, quote, chinese ? "移除末尾的反斜杠并闭合引号" : "Remove the trailing backslash and close the literal"}, false);
                continue;
            }
            if (string) offer(site, {{end_of(span), 0}, quote, chinese ? "闭合字符串" : "Close string literal"}, false);
            else offer(site, {{end_of(span), 0}, quote, chinese ? "闭合字符字面量" : "Close character literal"}, false);
        }
    }

} // namespace jvav
