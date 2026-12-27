#include <analysis.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    analysis::import_insertion analysis::import_point(std::size_t index) const {
        const auto& syntax = context.files[index].syntax;
        const auto& tree = syntax.tree;
        const std::string_view text = *files[index].text;
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        std::size_t end = 0;
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (!std::holds_alternative<namespace_directive>(tree[node].value)) break;
            end = tree[node].span.offset + tree[node].span.length;
        }
        if (!end) {
            std::size_t start = text.starts_with("\xef\xbb\xbf") ? 3 : 0;
            // A target selector is effective only on the first line.
            if (text.substr(start).starts_with("// jvav:target ") && syntax.lexical.line_starts.size() > 1)
                start = syntax.lexical.line_starts[1];
            return { range(index, { start, 0 }), {}, newline };
        }

        // Keep a directive's trailing comment on its line, including a block
        // comment whose closing delimiter is on a later line.
        auto skip_spaces = [&](std::size_t offset) {
            return std::min(text.size(), text.find_first_not_of(" \t", offset));
        };
        end = skip_spaces(end);
        const bool terminated = end < text.size() && text[end] == ';';
        if (terminated) end = skip_spaces(end + 1);
        for (const auto& comment : syntax.lexical.comments) {
            if (comment.offset < end) continue;
            if (comment.offset != end) break;
            end = skip_spaces(end + comment.length);
        }
        std::string after = terminated ? ";" : "";
        if (end < text.size() && text[end] != '\r' && text[end] != '\n') after += newline;
        return { range(index, { end, 0 }), newline, after };
    }

    json::object analysis::import_insertion::text_edit(std::string_view space) const {
        return {{"range", range}, {"newText", before + "import " + std::string(space) + after}};
    }

    void analysis::import_insertion::attach(json::object& item, std::string_view space, std::optional<std::size_t> origin) const {
        if (format == encoding::pattern) {
            item["jvavImport"] = space;
            return;
        }
        // Break equal prefix scores in favor of names already in scope.
        if (!item.contains("sortText")) item["sortText"] = "~" + std::string(item.at("label").as_string());
        if (origin) {
            item["jvavImport"] = *origin;
            return;
        }
        if (!item.contains("labelDetails")) item["labelDetails"] = json::object{};
        item.at("labelDetails").as_object()["description"] = space;
        item["additionalTextEdits"] = json::array{text_edit(space)};
    }

    json::value analysis::import_insertion::finish(json::array items, bool incomplete) const {
        // Both array and CompletionList responses carry their own edit site.
        if (format == encoding::pattern && !items.empty())
            items.front().as_object()["jvavImportEdit"] = json::object{{"range", range}, {"prefix", before + "import "}, {"suffix", after}};
        if (incomplete) return json::object{{"isIncomplete", true}, {"items", std::move(items)}};
        return items;
    }

    void analysis::suggest_import_fixes(json::array& result, std::size_t index, std::size_t first, std::size_t last) const {
        const auto& file = files[index];
        const std::string_view text = *file.text;
        // A missing function may be underlined as an entire qualified call.
        auto selected = text.substr(first, last - first);
        if (selected.ends_with("()")) selected.remove_suffix(2);
        if (const auto dot = selected.rfind('.'); dot != selected.npos) {
            auto qualifier = selected.substr(0, dot);
            while (!qualifier.empty()) {
                const auto part = qualifier.substr(0, qualifier.find('.'));
                if (part.empty() || part.find_first_not_of(identifier_characters) != part.npos) return;
                qualifier.remove_prefix(std::min(part.size() + 1, qualifier.size()));
            }
            first += dot + 1;
        }
        const auto start = text.substr(0, first).find_last_not_of(identifier_characters) + 1;
        const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, first));
        if (start == end || (last > end && text.substr(end, last - end) != "()")) return;
        const auto word = text.substr(start, end - start);
        const auto* hit = file.name_at(start);
        if (hit) {
            const auto* type = std::get_if<type_symbol>(&hit->target);
            const auto* member = std::get_if<member_access>(&hit->target);
            const bool unresolved = (type && *type == type_symbol::error) || (member && !member->member);
            if (!unresolved && !std::holds_alternative<instruction_use>(hit->target)) return;
        }

        // The completion lookup already knows which declarations are visible
        // at this position and which target can accept an instruction.
        const auto choices = completions(index, end, {}, nullptr, nullptr, false, word);
        const auto& items = choices.is_array() ? choices.as_array() : choices.at("items").as_array();
        std::set<std::string> titles;
        for (const auto& value : items) {
            const auto& item = value.as_object();
            const std::string_view name = item.at("label").as_string();
            const auto* replacement = item.if_contains("textEdit");
            const auto* imports = item.if_contains("additionalTextEdits");
            const auto* filter = item.if_contains("filterText");
            const bool rewrite = word.starts_with("__") && replacement && filter && filter->as_string() == word;
            if (!rewrite && (!imports || name != word)) continue;
            std::string title;
            json::array changes;
            if (rewrite) {
                title = "Use " + std::string(name);
                changes.push_back(*replacement);
            }
            if (imports) {
                title += rewrite ? " and import " : "Import ";
                title += item.at("labelDetails").at("description").as_string();
                for (const auto& edit : imports->as_array()) changes.push_back(edit);
            }
            if (!titles.insert(title).second) continue;
            json::object edits{ { file.uri, std::move(changes) } };
            result.push_back(json::object{ { "title", title }, { "kind", "quickfix" },
                { "edit", json::object{ { "changes", std::move(edits) } } } });
            if (!imports || rewrite || (start && text[start - 1] == '.')) continue;
            const std::string_view space = item.at("labelDetails").at("description").as_string();
            const auto path = qualify(space, word);
            if (!context.functions.contains(path) && !context.constants.contains(path) && !context.declarations.types.contains(path) &&
                !std::ranges::binary_search(indexed_constants(), path, {}, &indexed_constant::path)) continue;
            const auto qualified = (instructions.chinese ? "使用完整名称 " : "Use qualified name ") + path;
            if (!titles.insert(qualified).second) continue;
            json::object replace{{"range", range(index, {start, end - start})}, {"newText", path}};
            json::object by_file{{file.uri, json::array{std::move(replace)}}};
            result.emplace_back(json::object{{"title", qualified}, {"kind", "quickfix"},
                {"edit", json::object{{"changes", std::move(by_file)}}}});
        }
    }
} // namespace jvav
