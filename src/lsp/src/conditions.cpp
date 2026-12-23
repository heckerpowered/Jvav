#include <conditions.h>

#include <algorithm>
#include <set>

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

    condition_view::condition_view(std::string_view text, mamba::definitions values, const mamba::language_pack& language)
        : initial(std::move(values)), selection(mamba::select_branches(text, initial, language)), starts{0} {
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '\r' && text[i] != '\n') continue;
            if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            starts.push_back(i + 1);
        }
    }

    void condition_view::diagnostics(json::array& result, std::string_view text) const {
        for (const auto& issue : selection.issues) {
            // Only ASCII indentation and an optional BOM precede the hash.
            const auto first = issue.offset - starts[issue.line] - (issue.line == 0 && text.starts_with("\xef\xbb\xbf") ? 2 : 0);
            const json::object start{{"line", issue.line}, {"character", first}};
            const json::object end{{"line", issue.line}, {"character", first + 1}};
            result.emplace_back(json::object{{"range", json::object{{"start", start}, {"end", end}}},
                {"message", issue.message}, {"severity", issue.warning ? 2 : 1}, {"source", "Jvav"}});
        }
    }

    std::optional<json::array> condition_view::complete(std::string_view text, const json::value& position) const {
        const auto line = position.at("line").to_number<std::size_t>();
        if (line >= starts.size()) return {};
        json::array items;
        if (!std::ranges::binary_search(selection.directives, line)) {
            for (const auto& range : selection.inactive)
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
            for (const auto& [name, value] : initial)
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
