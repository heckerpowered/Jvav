#include <analysis.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    json::array analysis::editing(std::size_t index, std::string_view method, const json::value& params) const {
        const auto& syntax = context.files[index].syntax;
        const auto& starts = syntax.lexical.line_starts;
        const std::string_view text = *files[index].text;
        json::array result;
        if (method == "textDocument/selectionRange") {
            for (const auto& position : params.at("positions").as_array()) {
                const auto byte = byte_offset(index, position);
                std::vector<source_span> spans{{0, text.size()}};
                auto add = [&](source_span span) {
                    if (span.length && span.offset <= byte && byte <= span.offset + span.length && span.offset + span.length <= text.size())
                        spans.push_back(span);
                };
                for (const auto& node : syntax.tree.nodes) add(node.span);
                for (const auto& comment : syntax.lexical.comments) add({comment.offset, comment.length});
                if (const auto* name = files[index].name_at(byte)) add(name->span);
                std::ranges::sort(spans, std::greater{}, &source_span::length);
                json::object selection;
                source_span parent{0, text.size()};
                for (const auto span : spans) {
                    if (!selection.empty() && (span.length == parent.length || span.offset < parent.offset ||
                        span.offset + span.length > parent.offset + parent.length)) continue;
                    json::object child{{"range", range(index, span)}};
                    if (!selection.empty()) child["parent"] = std::move(selection);
                    selection = std::move(child);
                    parent = span;
                }
                result.push_back(std::move(selection));
            }
            return result;
        }

        const bool folding = method == "textDocument/foldingRange";
        const bool typing = method == "textDocument/onTypeFormatting";
        std::size_t first = 0, last = text.size();
        std::string indent;
        if (!folding) {
            const auto& options = params.at("options");
            const auto width = std::clamp(options.at("tabSize").to_number<int>(), 1, 32);
            indent = options.at("insertSpaces").as_bool() ? std::string(width, ' ') : "\t";
            if (typing) {
                const auto line = params.at("position").at("line").to_number<std::size_t>();
                if (line >= starts.size()) return result;
                first = starts[line];
                if (line + 1 < starts.size()) last = starts[line + 1] - 1;
                if (params.at("ch").as_string() == ".") {
                    const auto cursor = byte_offset(index, params.at("position"));
                    const auto prefix = text.substr(first, cursor - first);
                    const auto head = prefix.find_first_not_of(" \t");
                    if (head == prefix.npos || (prefix.substr(head) != "." && prefix.substr(head) != "?.")) return result;
                }
            } else if (const auto* requested = params.as_object().if_contains("range")) {
                first = byte_offset(index, requested->at("start"));
                last = byte_offset(index, requested->at("end"));
            }
        }
        auto line_at = [&](std::size_t byte) -> std::size_t {
            return std::ranges::upper_bound(starts, byte) - starts.begin() - 1;
        };
        auto replace = [&](std::size_t begin, std::size_t end, std::string_view replacement) {
            if (begin < first || end > last || begin > end) return;
            const auto original = text.substr(begin, end - begin);
            if (original == replacement || original.find_first_not_of(" \t") != original.npos) return;
            result.push_back(json::object{{"range", range(index, {begin, end - begin})}, {"newText", replacement}});
        };
        if (folding) {
            const auto& tree = syntax.tree;
            std::optional<std::size_t> first_import;
            std::size_t last_import = 0;
            auto fold_imports = [&] {
                if (first_import && *first_import < last_import)
                    result.push_back(json::object{{"startLine", *first_import}, {"endLine", last_import}, {"kind", "imports"}});
                first_import.reset();
            };
            for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* directive = std::get_if<namespace_directive>(&tree[member].value);
                if (!directive || !directive->is_import) continue;
                const auto line = line_at(directive->name.offset);
                if (line > last_import + 1) fold_imports();
                if (!first_import) first_import = line;
                last_import = line;
            }
            fold_imports();
            for (const auto& comment : syntax.lexical.comments) {
                if (!comment.length) continue;
                const auto start = line_at(comment.offset);
                const auto end = line_at(comment.offset + comment.length - 1);
                if (end > start) result.push_back(json::object{{"startLine", start}, {"endLine", end}, {"kind", "comment"}});
            }
        }
        // Only tokens can open or close a group. Leave strings, comments and
        // whitespace inside the conditional compilation mask untouched.
        struct group {
            char close;
            std::size_t line;
            std::size_t continuations;
        };
        std::vector<group> groups;
        std::visit([&](const auto& tokens) {
            std::size_t cursor = 0;
            for (std::size_t line = 0; line < starts.size(); ++line) {
                const auto start = starts[line];
                if (!folding && start > last) break;
                const auto end = line + 1 < starts.size() ? starts[line + 1] : text.size();
                const auto head = text.substr(start, end - start).find_first_not_of(" \t\r\n");
                const bool has_token = cursor < tokens.starts.size() && tokens.starts[cursor] < end;
                const bool blank_line = typing && start == first && head == text.npos && params.at("ch").as_string() == "\n";
                const bool code = has_token && head != text.npos && start + head == tokens.starts[cursor] && text[start + head] != '#';
                // Sibling links share one continuation indent. Only groups
                // opened on a link carry that indent into subsequent lines.
                auto continuations = groups.empty() ? 0 : groups.back().continuations;
                if (code && (tokens.kinds[cursor] == token_kind::dot ||
                    (tokens.kinds[cursor] == token_kind::question && text.substr(start + head).starts_with("?.")))) ++continuations;
                if (!folding && (code || blank_line)) {
                    const bool closing = code && !groups.empty() && groups.back().close == text[start + head];
                    const auto depth = groups.size() + continuations - closing;
                    std::string prefix;
                    for (std::size_t d = 0; d < depth; ++d) prefix += indent;
                    const auto spaces = blank_line ? std::min(end - start, text.substr(start, end - start).find_first_not_of(" \t")) : head;
                    replace(start, start + spaces, prefix);
                }
                std::string_view previous;
                std::size_t previous_end = start;
                while (cursor < tokens.starts.size() && tokens.starts[cursor] < end) {
                    const auto offset = tokens.starts[cursor];
                    const auto word = text.substr(offset, tokens.lengths[cursor++]);
                    if (word == "{" || word == "(" || word == "[") {
                        groups.push_back({word == "{" ? '}' : word == "(" ? ')' : ']', line, continuations});
                    } else if (word.size() == 1 && !groups.empty() && word.front() == groups.back().close) {
                        const auto open = groups.back().line;
                        groups.pop_back();
                        if (folding && open + 1 < line)
                            result.push_back(json::object{{"startLine", open}, {"endLine", line - 1}});
                    }
                    if (!folding && !typing && !previous.empty() && head != text.npos && text[start + head] != '#') {
                        if (word == "," || word == ";" || (word == ":" && previous != "?") || word == ")" || word == "]") replace(previous_end, offset, "");
                        else if (previous == "," || previous == ":" || previous == ";" || previous == "=" || word == "=" ||
                                 previous == "->" || word == "->" || (word == "{" && previous != "(" && previous != "[") ||
                                 (word == "(" && (previous == "if" || previous == "while" || previous == "for")))
                            replace(previous_end, offset, " ");
                    }
                    previous = word;
                    previous_end = offset + word.size();
                }
            }
        }, lex({0, text}));
        return result;
    }
} // namespace jvav
