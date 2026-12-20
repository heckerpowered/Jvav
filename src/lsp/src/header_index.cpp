#include <header_index.h>
#include <code_analysis/lexer/lexer.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <tuple>

namespace jvav {
    namespace fs = std::filesystem;

    namespace {
        struct standard_header {
            std::string_view name;
            bool cpp;
            std::string_view symbols;
        };
        constexpr standard_header standard_headers[] = {
#include "standard_headers.inc"
        };

        bool source_file(const fs::path& path) {
            const auto suffix = path.extension().string();
            return suffix.empty() || suffix == ".h" || suffix == ".hpp" || suffix == ".hh" || suffix == ".hxx" ||
                   suffix == ".inc" || suffix == ".inl" || suffix == ".def" || suffix == ".c" ||
                   suffix == ".cc" || suffix == ".cpp" || suffix == ".cxx" || suffix == ".C";
        }

        bool identifier(std::string_view name) {
            return !name.empty() && !name.starts_with("__") && !(name.front() >= '0' && name.front() <= '9') &&
                   name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == name.npos;
        }

        int standard_kind(std::string_view name, std::string_view header, bool cpp) {
            if (name == "FILE" || name == "ostream" || name.ends_with("_t")) return 7;
            if (!cpp) return name.front() >= 'A' && name.front() <= 'Z' ? 21 : 3;
            if (header == "iostream" && name != "endl") return 21;
            if (name == header || name == "pair" || name == "unique_ptr" || name == "shared_ptr" ||
                name == "weak_ptr" || name == "function" || name == "multiset" || name == "multimap" ||
                name == "priority_queue" || name == "unordered_multiset" || name == "unordered_multimap") return 7;
            return 3;
        }
    }

    header_index::header_index(std::span<const std::string> includes, std::string project, std::set<fs::path> directories, std::set<fs::path> nested)
        : includes(includes.begin(), includes.end()), project(std::move(project)), directories(std::move(directories)), nested(std::move(nested)) {
        initial_scan = std::async(std::launch::async | std::launch::deferred, [this] { build(); });
    }

    void header_index::invalidate(const fs::path& path) {
        if (source_file(path)) dirty = true;
    }

    void header_index::index_standard(std::string_view name, std::string_view group, bool cpp, std::size_t file) {
        while (!group.empty()) {
            const auto word = group.substr(0, group.find(' '));
            group.remove_prefix(std::min(group.size(), word.size() + 1));
            if (!identifier(word)) continue;
            // Mamba's stream adapter provides these bindings together, and
            // only when iostream is present. Input and wide streams have no adapter.
            if (name == "iostream" && word != "cout" && word != "clog" && word != "cerr") continue;
            if (name == "ostream" && (word == "endl" || word == "ostream")) continue;
            symbols.push_back({std::string(word), {}, file, standard_kind(word, name, cpp), cpp});
        }
        if (name == "iostream") {
            symbols.push_back({"endl", {}, file, 21, true});
            symbols.push_back({"ostream", {}, file, 7, true});
        }
    }

    void header_index::build() {
        headers.clear();
        symbols.clear();
        std::set<fs::path> visited;
        std::set<std::string> configured;
        auto scan = [&](const fs::path& root, origin source, bool recursive) {
            if (root.empty() || root == root.root_path()) return;
            std::error_code error;
            // Large vendored trees must not turn the first completion into a
            // full SDK crawl. Never follow directory symlinks out of the project.
            std::size_t bytes = 32 << 20;
            std::size_t entries = 16384;
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error);
            for (; !error && it != fs::recursive_directory_iterator{} && entries && bytes; it.increment(error), --entries) {
                const auto& entry = *it;
                const auto path = entry.path().lexically_normal();
                const auto name = path.filename().string();
                std::error_code status;
                if (entry.is_directory(status)) {
                    if (!recursive || name.starts_with('.') || name == "node_modules" || name == "build" || name == "out" ||
                        name.starts_with("cmake-build-") || nested.contains(path) || it.depth() >= 16 ||
                        (source == origin::local && fs::is_regular_file(path / "build.jvav", status)))
                        it.disable_recursion_pending();
                    continue;
                }
                if (name.starts_with('.') || !source_file(path) || !entry.is_regular_file(status) || entry.is_symlink(status)) continue;
                const auto key = source == origin::include ? path.lexically_relative(root).generic_string() : path.generic_string();
                if (key.find_first_of("\"\\<>\r\n") != key.npos) continue;
                if (source == origin::include && !configured.insert(key).second) continue;
                if (!visited.insert(path).second) continue;
                const auto size = entry.file_size(status);
                if (status || !size || size > (2 << 20) || size > bytes) continue;
                bytes -= size;
                std::string text(size, '\0');
                if (!std::ifstream(path, std::ios::binary).read(text.data(), size) || text.contains('\0')) continue;
                headers.push_back({key, source});
                index_file(path, text, headers.size() - 1);
            }
        };
        for (const auto& path : includes) scan(fs::path(path).lexically_normal(), origin::include, true);
        for (const auto& directory : directories) scan(directory, origin::local, false);
        scan(project, origin::local, true);
        for (const auto& [name, cpp, group] : standard_headers) {
            if (configured.contains(std::string(name))) continue;
            headers.push_back({std::string(name), origin::standard});
            index_standard(name, group, cpp, headers.size() - 1);
        }
        std::ranges::sort(symbols, [&](const auto& a, const auto& b) {
            return std::tie(a.name, a.cpp, headers[a.file].name, a.owner) < std::tie(b.name, b.cpp, headers[b.file].name, b.owner);
        });
    }

    void header_index::index_file(const fs::path& path, std::string_view text, std::size_t file) {
        // Only consider declarations at file or namespace scope. The ordinary
        // lexer skips comments and literals, including examples inside headers.
        std::vector<std::string_view> words;
        std::vector<std::string_view> constants;
        std::visit([&](const auto& tokens) {
            auto token = [&](std::size_t i) { return text.substr(tokens.starts[i], tokens.lengths[i]); };
            for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                if (token(i) != "#") {
                    words.push_back(token(i));
                    continue;
                }
                auto end = text.find('\n', tokens.starts[i]);
                while (end != text.npos && end && text[end - 1] == '\\') end = text.find('\n', end + 1);
                const auto first = ++i;
                while (i < tokens.kinds.size() && tokens.starts[i] < end) ++i;
                if (i >= first + 3 && token(first) == "define" && identifier(token(first + 1))) {
                    auto value = first + 2;
                    while (value < i && (token(value) == "(" || token(value) == "-")) ++value;
                    if (value < i && token(value).find_first_of("0123456789") == 0) constants.push_back(token(first + 1));
                }
                --i;
            }
        }, mamba::lex({0, text}));
        const auto suffix = path.extension().string();
        const bool cpp = suffix != ".c" && ((suffix != ".h" && suffix != ".inc") ||
            std::ranges::contains(words, "namespace") || std::ranges::contains(words, "template") ||
            std::ranges::contains(words, "class") || std::ranges::contains(words, "constexpr"));
        std::string owner;
        auto add = [&](std::string_view name, int kind) {
            if (!identifier(name) || name == "main" || name == "operator" || name == "noexcept") return;
            symbols.push_back({std::string(name), owner, file, kind, cpp});
        };
        if (!cpp) for (const auto name : constants) add(name, 21);

        std::vector<std::size_t> namespaces;
        std::size_t start = 0;
        auto contains = [&](std::size_t end, std::string_view word) {
            return std::find(words.begin() + start, words.begin() + end, word) != words.begin() + end;
        };
        for (std::size_t i = 0; i < words.size(); ++i) {
            const auto word = words[i];
            if (word == "}") {
                if (!namespaces.empty()) {
                    owner.resize(namespaces.back());
                    namespaces.pop_back();
                }
                start = i + 1;
            } else if (word == ";") {
                if (i > start && contains(i, "typedef")) add(words[i - 1], 7);
                start = i + 1;
            } else if (word == "{") {
                if (i > start && (words[start] == "namespace" || (words[start] == "extern" && words[i - 1] == "\"C\""))) {
                    namespaces.push_back(owner.size());
                    if (words[start] == "namespace") {
                        for (auto j = start + 1; j < i; ++j) {
                            if (!identifier(words[j])) continue;
                            if (!owner.empty()) owner += '.';
                            owner += words[j];
                        }
                    }
                    start = i + 1;
                    continue;
                }
                const bool enumeration = !cpp && contains(i, "enum");
                const bool alias = contains(i, "typedef");
                // Skip bodies and members. Only C enumerators are exported
                // individually by the C importer.
                std::size_t depth = 1;
                while (i + 1 < words.size() && depth) {
                    const auto current = words[++i];
                    if (current == "{") ++depth;
                    else if (current == "}") --depth;
                    else if (enumeration && depth == 1 && (words[i - 1] == "{" || words[i - 1] == ",")) add(current, 21);
                }
                if (!alias) start = i + 1;
            } else if (word == "(") {
                if (i >= start + 2 && !contains(i, "=") && !contains(i, "typedef") &&
                    (cpp || (!contains(i, "static") && !contains(i, "inline") && i + 1 < words.size() && words[i + 1] != ")")))
                    add(words[i - 1], 3);
                std::size_t depth = 1;
                while (i + 1 < words.size() && depth) {
                    const auto current = words[++i];
                    if (current == "(") ++depth;
                    else if (current == ")") --depth;
                }
            } else if (i + 1 < words.size() && (word == "struct" || word == "class" || word == "using")) {
                if (word == "class" && i && words[i - 1] == "<") continue;
                if (word == "using" && (i + 2 >= words.size() || words[i + 2] != "=")) continue;
                add(words[i + 1], word == "struct" ? 22 : 7);
            }
        }
    }

    std::vector<header_index::match> header_index::find(const fs::path& directory, std::string_view qualifier, std::string_view prefix, bool types_only) {
        if (initial_scan.valid()) initial_scan.get();
        if (dirty) {
            build();
            dirty = false;
        }
        std::vector<match> result;
        std::set<std::pair<std::string_view, std::size_t>> seen;
        std::map<std::size_t, std::string> directives;
        auto directive = [&](const symbol& symbol) -> std::string {
            const auto& [name, source] = headers[symbol.file];
            if (source == origin::local) {
                auto relative = fs::path(name).lexically_relative(directory).generic_string();
                if (relative.empty()) return {};
                if (!relative.starts_with("../")) relative = "./" + relative;
                return '"' + relative + '"';
            }
            if (symbol.cpp && name.find_first_of(" \t") == name.npos) return '<' + name + '>';
            // A quoted include is looked up beside the Jvav source first.
            std::error_code error;
            if (!directory.empty() && fs::is_regular_file(directory / name, error)) return {};
            return '"' + name + '"';
        };
        const auto first = std::ranges::lower_bound(symbols, prefix, {}, &symbol::name);
        for (auto it = first; it != symbols.end() && it->name.starts_with(prefix); ++it) {
            const auto& [name, owner, file, kind, cpp] = *it;
            if (types_only && kind != 7 && kind != 22) continue;
            if (qualifier == "C" && cpp) continue;
            if (!qualifier.empty() && qualifier != "C" && !cpp) continue;
            if (qualifier.starts_with("cpp.") && qualifier.substr(4) != owner) continue;
            if (qualifier.empty() && cpp && headers[file].source == origin::standard &&
                it != symbols.begin() && (it - 1)->name == name && !(it - 1)->cpp && name != "clog") continue;
            if (!seen.emplace(name, file).second) continue;
            auto [entry, inserted] = directives.try_emplace(file);
            if (inserted) entry->second = directive(*it);
            if (entry->second.empty()) continue;
            auto detail = cpp && headers[file].source == origin::standard ? "std::" + name :
                          owner.empty() ? name : owner + "." + name;
            result.push_back({name, entry->second, std::move(detail), kind, cpp});
        }
        return result;
    }
} // namespace jvav
