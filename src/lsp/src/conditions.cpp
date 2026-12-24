#include <conditions.h>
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
                "aarch64_ios", "x86_64_uefi", "aarch64_uefi", "jvm", "msil", "vulkan", "provider"
            };
            std::vector<mamba::condition_issue> shared;
            for (const auto machine : candidates) {
                const auto platform = machine == "vulkan" ? mamba::source_target::vulkan : mamba::source_target_for(machine);
                if (!mamba::source_enabled(text, platform)) continue;
                auto next = evaluate(machine);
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
                            return issue.offset == other.offset && issue.warning == other.warning && issue.message == other.message;
                        });
                    });
                }
                const auto same = std::ranges::find(alternatives, next.masked, &mamba::conditional_source::masked);
                if (same == alternatives.end()) alternatives.push_back(std::move(next));
                else if (binding_order(next) < binding_order(*same)) *same = std::move(next);
            }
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
        return !offset || text[offset - 1] != '\r' || offset == text.size() || text[offset] != '\n';
    }

    std::optional<condition_view::body> condition_view::plain_body() const {
        if (selection.directives.empty() || !selection.issues.empty()) return {};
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
                {"message", issue.message}, {"severity", issue.warning ? 2 : 1}, {"source", "Jvav"}});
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
