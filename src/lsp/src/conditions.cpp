#include <conditions.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <set>
#include <tuple>

namespace jvav {
    namespace json = boost::json;

    mamba::definitions editor_definitions(const json::value& settings) {
        mamba::definitions values;
        if (!settings.is_object()) return values;
        for (const auto& [key, value] : settings.as_object()) {
            const std::string name(key);
            if (!mamba::condition_name(name)) continue;
            if (value.is_bool()) values[name] = value.as_bool();
            else if (value.is_int64()) values[name] = value.as_int64();
            else if (value.is_string()) values[name] = std::string(value.as_string());
        }
        return values;
    }

    namespace {
        void append_lines(std::vector<std::size_t>& starts, std::string_view text) {
            for (auto i = starts.back(); i < text.size(); ++i) {
                if (text[i] != '\r' && text[i] != '\n') continue;
                if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
                starts.push_back(i + 1);
            }
        }

        // Prefer an implementation without a failing guard, then the one
        // exposing the most source lines for requests outside the branches.
        auto binding_order(const mamba::conditional_source& source) {
            std::size_t hidden = 0;
            for (const auto& range : source.inactive) hidden += range.end - range.first;
            return std::tuple{std::ranges::count(source.issues, false, &mamba::condition_issue::warning), source.issues.size(), hidden};
        }

        bool excluded(const mamba::conditional_source& source, std::size_t line) {
            return std::ranges::any_of(source.inactive, [line](const auto& range) { return range.first <= line && line < range.end; });
        }

        std::vector<mamba::line_range> common_ranges(const std::vector<mamba::line_range>& left, const std::vector<mamba::line_range>& right) {
            std::vector<mamba::line_range> result;
            auto a = left.begin(), b = right.begin();
            while (a != left.end() && b != right.end()) {
                const auto first = std::max(a->first, b->first);
                const auto end = std::min(a->end, b->end);
                if (first < end) result.push_back({first, end});
                if (a->end < b->end) ++a;
                else ++b;
            }
            return result;
        }
    }

    condition_view::condition_view(std::string_view text, mamba::definitions values, std::optional<std::string_view> target, bool release, const mamba::language_pack& language)
        : initial(std::move(values)), starts{0} {
        auto evaluate = [&](std::string_view machine) {
            auto flags = mamba::target_conditions(machine, release);
            flags.insert(initial.begin(), initial.end());
            if (target_names.empty()) {
                for (const auto& [name, value] : flags)
                    if (name.starts_with("target.")) target_names.push_back(name);
            }
            return mamba::select_branches(text, flags, language);
        };
        if (target) {
            selection = evaluate(*target);
            inactive = selection.inactive;
        } else {
            // Use Mamba's evaluator for compound conditions, local defines,
            // short-circuiting and nested directives. Never concatenate two
            // implementations of the same declaration into a single tree.
            static constexpr std::string_view candidates[] = {
                "x86_64_linux", "aarch64_linux", "x86_64_windows", "aarch64_windows",
                "x86_64_darwin", "aarch64_darwin", "x86_64_android", "aarch64_android",
                "aarch64_ios", "x86_64_uefi", "aarch64_uefi", "jvm", "msil", "wasm", "vulkan", "provider"
            };
            std::vector<mamba::condition_issue> shared;
            unsigned present = 0;
            bool excluded_file = false;
            for (const auto machine : candidates) {
                const auto platform = mamba::source_target_for(machine);
                if (!mamba::source_enabled(text, platform)) continue;
                auto next = evaluate(machine);
                if (next.masked && next.masked->find_first_not_of(" \t\r\n") == std::string::npos) excluded_file = true;
                else present |= 1u << static_cast<unsigned>(platform);
                if (alternatives.empty()) {
                    shared = next.issues;
                    inactive = next.inactive;
                    if (!next.masked || !text.contains("target")) {
                        alternatives.push_back(std::move(next));
                        break;
                    }
                } else {
                    inactive = common_ranges(inactive, next.inactive);
                    std::erase_if(shared, [&](const auto& issue) {
                        return !std::ranges::any_of(next.issues, [&](const auto& other) {
                            return issue.offset == other.offset && issue.reason == other.reason && issue.warning == other.warning && issue.message == other.message;
                        });
                    });
                }
                const auto same = std::ranges::find(alternatives, next.masked, &mamba::conditional_source::masked);
                if (same == alternatives.end()) alternatives.push_back(std::move(next));
                else if (binding_order(next) < binding_order(*same)) *same = std::move(next);
            }
            if (excluded_file && present) targets = present;
            if (!alternatives.empty()) {
                std::ranges::stable_sort(alternatives, {}, binding_order);
                selection = std::move(alternatives.front());
                alternatives.erase(alternatives.begin());
                selection.issues = std::move(shared);
            }
        }
        append_lines(starts, text);
    }

    bool condition_view::body::accepts(std::string_view text, std::size_t unchanged) const {
        if (unchanged < offset || text.substr(offset).contains('#')) return false;
        // Removing the last shared declaration can leave only a guarded file.
        if (offset && text.find_first_not_of(" \t\r\n", offset) == text.npos) return false;
        return !offset || text[offset - 1] != '\r' || offset == text.size() || text[offset] != '\n';
    }

    std::optional<condition_view::body> condition_view::plain_body() const {
        // Appending a declaration after a whole-file guard can make the
        // document visible on targets where it used to be empty.
        if (targets || selection.directives.empty() || !selection.issues.empty()) return {};
        const auto line = selection.directives.back() + 1;
        if (line >= starts.size()) return {};
        auto active = [line](const auto& source) {
            return source.inactive.empty() || source.inactive.back().end <= line;
        };
        if (!active(selection) || !std::ranges::all_of(alternatives, active)) return {};
        return body{line, starts[line]};
    }

    bool condition_view::update_body(std::string_view text, std::size_t unchanged) {
        const auto tail = plain_body();
        if (!tail || !tail->accepts(text, unchanged)) return false;
        auto replace = [&](auto& source) {
            source.masked->replace(tail->offset, std::string::npos, text.substr(tail->offset));
        };
        replace(selection);
        for (auto& other : alternatives) replace(other);
        starts.resize(tail->line + 1);
        append_lines(starts, text);
        return true;
    }

    bool condition_view::select_line(std::size_t line) {
        if (alternatives.empty() || !excluded(selection, line)) return false;
        const auto it = std::ranges::find_if(alternatives, [line](const auto& other) { return !excluded(other, line); });
        if (it == alternatives.end()) return false;
        std::swap(selection.masked, it->masked);
        std::swap(selection.inactive, it->inactive);
        std::swap(selection.changes, it->changes);
        return true;
    }

    void condition_view::diagnostics(json::array& result, std::string_view text) const {
        for (const auto& issue : selection.issues) {
            // Only ASCII indentation and an optional BOM precede the hash.
            const auto first = issue.offset - starts[issue.line] - (issue.line == 0 && text.starts_with("\xef\xbb\xbf") ? 2 : 0);
            const json::object start{{"line", issue.line}, {"character", first}};
            const json::object end{{"line", issue.line}, {"character", first + 1}};
            result.emplace_back(json::object{{"range", json::object{{"start", start}, {"end", end}}},
                {"message", issue.message}, {"severity", issue.warning ? 2 : 1}, {"source", "Jvav"}, {"code", "conditional-directive"}});
        }
    }

    void condition_view::quick_fixes(json::array& result, const json::value& params, std::string_view text, bool chinese) const {
        if (selection.issues.empty()) return;
        const auto& request = params.at("context").as_object();
        const auto* only = request.if_contains("only");
        if (only && !std::ranges::contains(only->as_array(), json::value("quickfix"))) return;
        const auto uri = std::string_view(params.at("textDocument").at("uri").as_string());
        if (!uri.starts_with("file:") && !uri.starts_with("untitled:")) return;
        const auto first = params.at("range").at("start").at("line").to_number<std::size_t>();
        const auto last = params.at("range").at("end").at("line").to_number<std::size_t>();
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        auto position = [&](std::size_t offset) {
            const auto line = static_cast<std::size_t>(std::ranges::upper_bound(starts, offset) - starts.begin() - 1);
            std::size_t column = 0;
            for (unsigned char byte : text.substr(starts[line], offset - starts[line]))
                if ((byte & 0xc0) != 0x80) column += byte >= 0xf0 ? 2 : 1;
            return json::object{{"line", line}, {"character", column}};
        };
        json::array published;
        diagnostics(published, text);
        using kind = mamba::condition_issue::kind;
        const auto missing = std::ranges::count(selection.issues, kind::missing_end, &mamba::condition_issue::reason);
        bool offered_closing = false;
        for (std::size_t i = 0; i < selection.issues.size(); ++i) {
            const auto& issue = selection.issues[i];
            if (issue.line < first || issue.line > last || issue.reason == kind::user_message) continue;
            const auto end = std::min(text.size(), text.find_first_of("\r\n", issue.offset));
            const auto start = std::min(end, text.find_first_not_of(" \t", issue.offset + 1));
            const auto separator = std::min(end, text.find_first_of(" \t\r\n(", start));
            const auto keyword = text.substr(start, separator - start);
            const auto operand = std::min(end, text.find_first_not_of(" \t", separator));
            auto tail = text.substr(operand, end - operand);
            // Quoted condition values can contain comment delimiters. Leave
            // trailing comments in place and skip edits through inline ones.
            if (tail.contains('/')) {
                const auto comment = std::visit([](const auto& tokens) -> std::optional<mamba::comment_span> {
                    if (tokens.comments.empty()) return {};
                    return tokens.comments.front();
                }, mamba::lex({0, tail}));
                if (comment) {
                    if (tail.find_first_not_of(" \t", comment->offset + comment->length) != tail.npos) continue;
                    tail = tail.substr(0, comment->offset);
                }
            }
            tail = tail.substr(0, tail.find_last_not_of(" \t") + 1);
            auto add = [&](std::size_t begin, std::size_t finish, std::string value, std::string_view title) {
                const json::object range{{"start", position(begin)}, {"end", position(finish)}};
                const json::object edit{{"range", range}, {"newText", value}};
                const json::object workspace{{"changes", json::object{{uri, json::array{edit}}}}};
                result.push_back(json::object{{"kind", "quickfix"}, {"title", title}, {"diagnostics", json::array{published[i]}}, {"edit", workspace}});
            };
            if (issue.reason == kind::missing_end) {
                if (offered_closing) continue;
                offered_closing = true;
                const auto closing = text.ends_with('\n') || text.ends_with('\r') ? "#endif" + newline : newline + "#endif";
                std::string block;
                for (auto n = missing; n > 0; --n) block += closing;
                add(text.size(), text.size(), std::move(block), chinese ? "在文件末尾补齐缺少的 #endif" : "Close all unterminated #if blocks at the end of the file");
                continue;
            }
            if (issue.reason == kind::missing_message) {
                add(separator, separator, " \"TODO\"", chinese ? "为指令补上消息文本" : "Add a message to the directive");
                continue;
            }
            if (issue.reason == kind::nesting) {
                if (keyword == "elif" && !tail.empty())
                    add(start, separator, "if", chinese ? "改用 #if 开始条件块" : "Start a conditional block with #if");
                if (tail.empty()) add(issue.offset, separator, {}, chinese ? "移除不匹配的条件指令" : "Remove the unmatched conditional directive");
                continue;
            }
            if (issue.reason == kind::duplicate_definition) {
                const auto name = tail.substr(0, tail.find_first_of(" \t="));
                if (mamba::condition_name(name)) {
                    const auto indent = text.substr(starts[issue.line], issue.offset - starts[issue.line]);
                    const auto spaces = indent.substr(indent.find_last_not_of(" \t") + 1);
                    add(issue.offset, issue.offset, "#undef " + std::string(name) + newline + std::string(spaces), chinese ? "在重新定义前添加 #undef" : "Add #undef before redefining the condition");
                    add(issue.offset, operand + tail.size(), {}, chinese ? "保留先前的定义" : "Keep the earlier definition");
                }
                continue;
            }
            if (keyword == "ifdef" || keyword == "ifndef") {
                if (!mamba::condition_name(tail)) continue;
                const auto value = (keyword == "ifdef" ? "if defined(" : "if !defined(") + std::string(tail) + ")";
                add(start, operand + tail.size(), value, (chinese ? "改为 #" : "Use #") + value);
                continue;
            }
            if (keyword == "elseif" || keyword == "elsif" || (keyword == "else" && tail.starts_with("if "))) {
                add(start, keyword == "else" ? operand + 2 : separator, "elif", chinese ? "改用 #elif" : "Use #elif");
                continue;
            }
            if (keyword == "end" || keyword == "fi" || keyword == "end_if") {
                add(start, separator, "endif", chinese ? "改用 #endif" : "Use #endif");
                continue;
            }
            if (keyword == "endif" || keyword == "else") {
                if (!tail.empty()) add(separator, operand + tail.size(), {}, chinese ? "移除指令后多余的内容" : "Remove the trailing directive operands");
                continue;
            }
            if (keyword != "if" && keyword != "elif") continue;
            if (tail.empty() || tail == "0" || tail == "1") {
                for (const auto* value : {"true", "false"}) {
                    const auto replacement = operand == separator ? " " + std::string(value) : std::string(value);
                    add(operand, operand + tail.size(), replacement, (chinese ? "使用布尔条件 " : "Use Boolean condition ") + std::string(value));
                }
            } else if (mamba::condition_name(tail)) {
                const auto name = std::string(tail);
                add(operand, operand + tail.size(), "defined(" + name + ")", (chinese ? "检查是否定义了 " : "Check whether the condition is defined ") + name);
                if (keyword == "if" && !initial.contains(tail) && std::ranges::none_of(selection.changes, [&](const auto& change) {
                    return change.line < issue.line && change.name == tail;
                })) {
                    for (const auto* value : {"true", "false"}) {
                        const auto definition = "#define " + name + " = " + value;
                        add(issue.offset, issue.offset, definition + newline, (chinese ? "添加 " : "Insert ") + definition);
                    }
                }
            } else if (tail.starts_with("target.") && tail.find_first_of(" \t&|=!()") == tail.npos) {
                for (const auto& name : target_names) {
                    if (!name.starts_with(tail.substr(0, std::min<std::size_t>(tail.size(), 8))) || tail == name) continue;
                    add(operand, operand + tail.size(), name, (chinese ? "改用 " : "Use ") + name);
                }
            }
        }
    }

    std::optional<json::array> condition_view::complete(std::string_view text, const json::value& position) const {
        const auto line = position.at("line").to_number<std::size_t>();
        if (line >= starts.size()) return {};
        json::array items;
        if (!std::ranges::binary_search(selection.directives, line)) {
            for (const auto& range : inactive)
                if (line >= range.first && line < range.end) return items;
            return {};
        }
        auto length = position.at("character").to_number<std::size_t>();
        if (line == 0 && text.starts_with("\xef\xbb\xbf")) length += 2;
        auto prefix = text.substr(starts[line], length);
        const auto hash = prefix.find('#');
        if (hash == prefix.npos) return items;
        prefix.remove_prefix(hash + 1);
        const auto begin = prefix.find_first_not_of(" \t");
        prefix.remove_prefix(std::min(begin, prefix.size()));
        auto add = [&](std::string_view label, int kind) {
            items.emplace_back(json::object{{"label", label}, {"kind", kind}});
        };
        const auto end = prefix.find_first_not_of("abcdefghijklmnopqrstuvwxyz");
        if (end == prefix.npos) {
            for (std::string_view word : {"if", "elif", "else", "endif", "define", "undef", "error", "warning"})
                if (word.starts_with(prefix)) add(word, 14);
            return items;
        }
        const auto directive = prefix.substr(0, end);
        if (directive != "if" && directive != "elif" && directive != "define" && directive != "undef") return items;
        prefix.remove_prefix(end);
        if (prefix.contains('"') || prefix.contains("//")) return items;
        const auto word = prefix.substr(prefix.find_last_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789.") + 1);
        if (word.starts_with("target.")) {
            for (const auto& name : target_names)
                if (name.starts_with(word)) add(std::string_view(name).substr(7), 10);
            return items;
        }
        std::set<std::string, std::less<>> names;
        for (const auto& [name, value] : initial)
            if (!name.starts_with("target.")) names.insert(name);
        for (const auto& change : selection.changes) {
            if (change.line >= line) break;
            if (change.defined) names.insert(change.name);
            else names.erase(change.name);
        }
        for (const auto& name : names) if (name.starts_with(word)) add(name, 21);
        if (directive != "undef") {
            for (std::string_view name : {"defined", "target", "true", "false"})
                if (name.starts_with(word)) add(name, 14);
        }
        return items;
    }
}
