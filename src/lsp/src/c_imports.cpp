#include <analysis.h>
#include <c_headers.h>
#include <cpp_headers.h>
#include <header_index.h>
#include <code_analysis/lexer/lexer.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>

namespace jvav {
    namespace {
        namespace fs = std::filesystem;

        std::string path_from_uri(std::string_view uri) {
            if (!uri.starts_with("file://")) return {};
            uri.remove_prefix(7);
#ifdef _WIN32
            if (uri.starts_with('/')) uri.remove_prefix(1);
#endif
            std::string result;
            for (std::size_t i = 0; i < uri.size(); ++i) {
                if (uri[i] == '%' && i + 2 < uri.size()) {
                    unsigned byte;
                    const auto first = uri.data() + i + 1;
                    if (std::from_chars(first, first + 2, byte, 16).ptr == first + 2) {
                        result += static_cast<char>(byte);
                        i += 2;
                        continue;
                    }
                }
                result += uri[i];
            }
            return result;
        }

        struct header_sources {
            std::vector<std::string> paths;
            std::vector<std::string_view> texts;

            explicit header_sources(const documents& inputs) {
                for (const auto& [uri, input] : inputs) {
                    if (!uri.starts_with("file:") && !uri.starts_with("untitled:")) continue;
                    paths.push_back(path_from_uri(uri));
                    if (paths.back().empty()) paths.back() = "untitled.jvav";
                    texts.push_back(*input.text());
                }
            }
        };

        std::string file_uri(const fs::path& file) {
            std::string uri = "file://";
#ifdef _WIN32
            uri += '/';
#endif
            constexpr char hex[] = "0123456789ABCDEF";
            for (unsigned char c : file.generic_string()) {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    std::string_view("/-._~:").contains(c)) uri += c;
                else {
                    uri += '%';
                    uri += hex[c >> 4];
                    uri += hex[c & 15];
                }
            }
            return uri;
        }

        // Resolve Clang byte offsets once per parse. Preprocessor line markers
        // give the line of a macro, whose original indentation can vary.
        struct header_file {
            std::string uri, bytes;
            std::vector<std::size_t> lines{0};

            explicit header_file(const fs::path& path) : uri(file_uri(path)) {
                std::ifstream input(path, std::ios::binary);
                bytes.assign(std::istreambuf_iterator<char>(input), {});
                for (std::size_t i = 0; i < bytes.size(); ++i)
                    if (bytes[i] == '\n') lines.push_back(i + 1);
            }

            std::optional<std::pair<std::size_t, std::size_t>> position(const mamba::c_origin& origin, std::string_view name) const {
                std::size_t byte = origin.offset;
                if (byte == std::string::npos) {
                    // Standard stream declarations live in <iostream>. Skip its
                    // commented synopsis without dumping the entire stream AST.
                    std::visit([&](const auto& tokens) {
                        for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                            if (tokens.kinds[i] == mamba::token_kind::identifier &&
                                std::string_view(bytes).substr(tokens.starts[i], tokens.lengths[i]) == name) {
                                byte = tokens.starts[i];
                                break;
                            }
                        }
                    }, mamba::lex({0, bytes}));
                }
                if (origin.macro_line) {
                    if (origin.macro_line > lines.size()) return {};
                    byte = bytes.find(name, lines[origin.macro_line - 1]);
                    if (byte == bytes.npos || (origin.macro_line < lines.size() && byte >= lines[origin.macro_line])) return {};
                }
                if (byte >= bytes.size() || bytes.compare(byte, name.size(), name) != 0) return {};
                const auto line = std::ranges::upper_bound(lines, byte) - lines.begin() - 1;
                std::size_t units = 0;
                for (auto i = lines[line]; i < byte; ++i) {
                    const auto c = static_cast<unsigned char>(bytes[i]);
                    if ((c & 0xc0) != 0x80) units += c >= 0xf0 ? 2 : 1;
                }
                return std::pair{line, units};
            }
        };
    }

    const analysis::header_symbol* analysis::header_at(std::size_t file, mamba::source_span name) const {
        const auto& uri = files[file].uri;
        if (uri != header_uri && uri != cpp_header_uri) return nullptr;
        const auto& cache = uri == header_uri ? headers : cpp_headers;
        const auto found = cache.origins.find(name.offset);
        return found == cache.origins.end() ? nullptr : &found->second;
    }

    json::array analysis::header_completions(std::size_t index, std::size_t byte, std::string_view path, bool cpp, bool angle, std::optional<header_language>* search) const {
        const auto split = path.find_last_of('/') + 1;
        const fs::path directory(path.substr(0, split));
        const auto prefix = path.substr(split);
        const std::string_view rest = std::string_view(*files[index].text).substr(byte);
        const auto delimiter = angle ? '>' : '"';
        const auto end = std::min(rest.size(), rest.find_first_of(angle ? "/>\r\n" : "/\"\r\n"));
        const bool has_slash = end < rest.size() && rest[end] == '/';
        const auto replacement = range(index, {byte - prefix.size(), prefix.size() + end});
        const bool close_quote = !has_slash && (end == rest.size() || rest[end] != delimiter);

        json::array result;
        std::set<std::string> seen;
        auto list = [&](const fs::path& root) {
            std::error_code error;
            fs::directory_iterator entries(root / directory, error);
            for (; !error && entries != fs::directory_iterator{}; entries.increment(error)) {
                const auto& entry = *entries;
                const auto file = entry.path().filename();
                const auto name = file.string();
                if (!name.starts_with(prefix) || name.starts_with('.') || name.find_first_of("\"\\\r\n") != name.npos) continue;
                std::error_code status;
                const bool folder = entry.is_directory(status);
                if (!folder) {
                    if (has_slash || !entry.is_regular_file(status)) continue;
                    const auto extension = file.extension().string();
                    if (!cpp && !extension.empty() && extension != ".h" && extension != ".hh" && extension != ".hpp" &&
                        extension != ".hxx" && extension != ".inc" && extension != ".inl") continue;
                }
                if (!seen.insert(name).second) continue;
                auto insert = name;
                if (folder && !has_slash) insert += '/';
                if (!folder && close_quote) insert += delimiter;
                json::object item{
                    {"label", folder ? name + "/" : name}, {"kind", folder ? 19 : 17},
                    {"detail", entry.path().lexically_normal().generic_string()},
                    {"textEdit", json::object{{"range", replacement}, {"newText", insert}}}
                };
                if (folder && !has_slash)
                    item["command"] = json::object{{"title", "Suggest"}, {"command", "editor.action.triggerSuggest"}};
                result.push_back(std::move(item));
            }
        };

        const auto source = path_from_uri(files[index].uri);
        if (directory.is_absolute()) {
            list({});
            return result;
        }
        if (!angle && !source.empty()) list(fs::path(source).parent_path());
        if (!angle && path.starts_with('.')) return result;
        for (const auto& root : *header_paths) list(root);
        const auto& paths = cpp ? cpp_system_header_paths : system_header_paths;
        if (paths) {
            for (const auto& root : *paths) list(root);
        } else if (search) *search = cpp ? header_language::cpp : header_language::c;
        return result;
    }

    void analysis::load_system_paths(header_language mode, const mamba::language_pack& language) {
        const bool cpp = mode == header_language::cpp;
        auto& paths = cpp ? cpp_system_header_paths : system_header_paths;
        if (paths) return;
        try {
            paths = cpp ? mamba::cpp_system_include_paths(language) : mamba::c_system_include_paths(language);
        } catch (const std::exception&) {
            // A missing driver must not suppress local and configured paths.
            paths.emplace();
        }
    }

    void analysis::suggest_header_imports(std::vector<import_candidate>& imports, json::array& visible, std::size_t index, std::string_view qualifier, std::string_view prefix, bool types_only) const {
        if (!available_headers || (prefix.empty() && qualifier.empty()) || prefix.starts_with("__")) return;
        if (!qualifier.empty() && qualifier != "C" && qualifier != "cpp" && !qualifier.starts_with("cpp.")) return;
        const auto& file = files[index];
        if (!file.uri.starts_with("file:") && !file.uri.starts_with("untitled:")) return;
        const auto directory = fs::path(path_from_uri(file.uri)).parent_path();
        const auto matches = available_headers->find(directory, qualifier, prefix, types_only);
        if (matches.empty()) return;

        std::set<std::string, std::less<>> existing;
        for (const auto& item : visible) existing.emplace(item.at("label").as_string());
        std::set<std::pair<bool, std::string>> included;
        const std::string_view text = *file.text;
        const auto tokens = mamba::lex_directives(text);
        auto token = [&](std::size_t i) { return text.substr(tokens.starts[i], tokens.lengths[i]); };
        for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
            if (tokens.kinds[i - 2] != mamba::token_kind::import_keyword || tokens.kinds[i] != mamba::token_kind::string_literal) continue;
            if (token(i - 1) != "cpp" && token(i - 1) != "C") continue;
            const auto literal = token(i);
            if (literal.size() > 2)
                included.emplace(token(i - 1) == "cpp", fs::path(literal.substr(1, literal.size() - 2)).lexically_normal().generic_string());
        }
        for (const auto& match : matches) {
            if (existing.contains(match.name)) continue;
            const auto name = fs::path(match.literal.substr(1, match.literal.size() - 2)).lexically_normal().generic_string();
            json::object item{{"label", match.name}, {"kind", match.kind}, {"detail", match.detail}};
            if (included.contains({match.cpp, name})) {
                if (preview && existing.insert(match.name).second) visible.push_back(std::move(item));
                continue;
            }
            imports.push_back({(match.cpp ? "cpp " : "C ") + match.literal, std::move(item)});
        }
    }

    json::value analysis::header_definition(std::size_t index, std::size_t byte) const {
        using enum mamba::token_kind;
        const auto& text = *files[index].text;
        const auto tokens = mamba::lex_directives(text);
        for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
            const auto start = tokens.starts[i];
            const auto length = tokens.lengths[i];
            if (byte < start || byte >= start + length || tokens.kinds[i] != string_literal || length <= 2 ||
                tokens.kinds[i - 2] != import_keyword) continue;
            const auto kind = text.substr(tokens.starts[i - 1], tokens.lengths[i - 1]);
            if (kind != "C" && kind != "cpp") continue;
            const auto& cache = kind == "cpp" ? cpp_headers : headers;
            const auto name = fs::path(text.substr(start + 1, length - 2)).lexically_normal();
            auto target = (fs::path(path_from_uri(files[index].uri)).parent_path() / name).lexically_normal();
            if (text[start] == '<' || !cache.dependencies.contains(target.generic_string())) {
                // Only infer a search-path match when Clang actually read one unambiguous file.
                const auto suffix = "/" + name.generic_string();
                target.clear();
                for (const auto& path : cache.direct_headers) {
                    if (!path.ends_with(suffix)) continue;
                    if (!target.empty()) return nullptr;
                    target = path;
                }
            }
            if (target.empty()) return nullptr;
            const json::object zero{{"line", 0}, {"character", 0}};
            return json::object{{"uri", file_uri(target)}, {"range", json::object{{"start", zero}, {"end", zero}}}};
        }
        return nullptr;
    }

    bool analysis::headers_changed(const json::array& changes, bool invalidate_index) {
        bool changed = false;
        for (const auto& change : changes) {
            const auto path = path_from_uri(change.at("uri").as_string());
            if (path.empty()) continue;
            const auto normalized = fs::path(path).lexically_normal().generic_string();
            if (invalidate_index && available_headers) available_headers->invalidate(normalized);
            for (auto* cache : { &headers, &cpp_headers }) {
                if (cache->error.empty() && !cache->dependencies.contains(normalized)) continue;
                cache->dirty = true;
                changed = true;
            }
        }
        return changed;
    }

    void analysis::cache_declarations(header_cache& cache, mamba::c_header_index& index) {
        cache.calls = std::move(index.calls);
        if (cache.text && *cache.text == index.source) return;
        cache.origins.clear();
        for (const auto& path : index.dependencies) {
            const auto absolute = fs::absolute(path).lexically_normal().generic_string();
            cache.dependencies.insert(absolute);
            if (index.direct_headers.contains(path)) cache.direct_headers.insert(absolute);
        }

        std::map<std::string, header_file> files_by_path;
        for (const auto& [offset, origin] : index.origins) {
            const auto path = fs::absolute(origin.path).lexically_normal();
            if (!cache.dependencies.contains(path.generic_string())) continue;
            const auto& file = files_by_path.try_emplace(origin.path, path).first->second;
            auto name = std::string_view(index.source).substr(offset);
            name = name.substr(0, name.find_first_of(" :(<\n"));
            if (!origin.identifier.empty()) name = origin.identifier;
            const auto position = file.position(origin, name);
            if (!position) continue;
            const auto [row, column] = *position;
            cache.origins.emplace(offset, header_symbol{file.uri, origin.spelling, row, column, name.size()});
        }
        cache.text = std::make_shared<const std::string>(std::move(index.source));
    }

    void analysis::configure_headers(const documents& inputs, std::span<const std::string> flags, std::string_view project, std::span<const std::string> nested_projects) {
        if (header_paths) return;
        header_paths.emplace();
        for (const auto& flag : flags)
            if (flag.starts_with("-I") && flag.size() > 2) header_paths->push_back(flag.substr(2));
        std::set<fs::path> directories, nested;
        for (const auto& [uri, input] : inputs) {
            if (uri.starts_with("file:")) directories.insert(fs::path(path_from_uri(uri)).parent_path().lexically_normal());
        }
        for (const auto& uri : nested_projects) {
            if (uri != project) nested.insert(fs::path(path_from_uri(uri)).lexically_normal());
        }
        available_headers = std::make_shared<header_index>(*header_paths, path_from_uri(project), std::move(directories), std::move(nested));
    }

    bool analysis::needs_headers(const documents& inputs) {
        for (const auto& [uri, input] : inputs) {
            if (!uri.starts_with("file:") && !uri.starts_with("untitled:")) continue;
            const std::string_view text = *input.text();
            if (!text.contains("import")) continue;
            const auto tokens = mamba::lex_directives(text);
            for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i - 2] != mamba::token_kind::import_keyword || tokens.kinds[i] != mamba::token_kind::string_literal) continue;
                const auto mode = text.substr(tokens.starts[i - 1], tokens.lengths[i - 1]);
                if (mode == "C" || mode == "cpp") return true;
            }
        }
        return false;
    }

    std::unique_ptr<analysis> analysis::header_preview(const mamba::language_pack& language) const {
        auto result = std::make_unique<analysis>(language);
        result->preview = true;
        result->header_paths = header_paths;
        result->available_headers = available_headers;
        result->system_header_paths = system_header_paths;
        result->cpp_system_header_paths = cpp_system_header_paths;
        // Only immutable generated source crosses threads. The compiler
        // session, Clang environment and origin maps stay with the worker.
        auto reuse = [](header_cache& to, const header_cache& from) {
            if (from.dirty || !from.error.empty()) return;
            to.includes = from.includes;
            to.calls = from.calls;
            to.text = from.text;
        };
        reuse(result->headers, headers);
        reuse(result->cpp_headers, cpp_headers);
        return result;
    }

    bool analysis::can_complete_while_loading(const json::value& params) const {
        const std::string_view uri = params.at("textDocument").at("uri").as_string();
        const auto source = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (source == files.end() || source->uri != uri) return false;
        const auto byte = byte_offset(source - files.begin(), params.at("position"));
        const auto prefix = std::string_view(*source->text).substr(0, byte);
        const auto start = prefix.find_last_not_of(identifier_characters) + 1;
        const auto dot = prefix.substr(0, start).find_last_not_of(" \t");
        if (dot == prefix.npos || prefix[dot] != '.') return true;
        // A receiver may depend on a specialization Clang has yet to select.
        const auto owner = prefix.substr(0, dot);
        const auto path = owner.substr(owner.find_last_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") + 1);
        return path == "cpp" || path.starts_with("cpp.") || path == "C";
    }

    void analysis::update_preview(documents& inputs, const mamba::language_pack& language) {
        const header_sources source(inputs);
        auto reuse = [&](const header_cache& cache, bool cpp) {
            if (!cache.text || cache.dirty) return;
            try {
                const auto includes = cpp ? mamba::cpp_headers(source.paths, source.texts, language) : mamba::c_headers(source.paths, source.texts, language);
                if (includes == cache.includes) inputs[std::string(cpp ? cpp_header_uri : header_uri)].saved = cache.text;
            } catch (const std::exception&) {
                // The full analysis reports malformed directives.
            }
        };
        reuse(headers, false);
        reuse(cpp_headers, true);
        update(inputs);
    }

    void analysis::update_with_headers(documents& inputs, const mamba::language_pack& language, std::span<const std::string> flags) {
        preview = false;
        const header_sources sources(inputs);
        const auto& paths = sources.paths;
        const auto& texts = sources.texts;
        mamba::cpp_header_index bindings;
        cpp_errors.clear();
        auto include = [&](header_cache& cache, bool cpp) {
            bool resolved = false;
            try {
                auto includes = cpp ? mamba::cpp_headers(paths, texts, language) : mamba::c_headers(paths, texts, language);
                resolved = true;
                if (includes.empty()) {
                    if (cpp) cpp_environment.reset();
                    cache = {};
                    return;
                }
                if (cache.dirty || includes != cache.includes) {
                    cache = {};
                    cache.includes = std::move(includes);
                    if (cpp) {
                        cpp_environment.reset();
                        cpp_environment = mamba::read_cpp_headers(cache.includes, flags, language, true);
                    } else {
                        auto index = mamba::read_c_headers(cache.includes, flags, {}, language);
                        cache_declarations(cache, index);
                    }
                }
                if (cpp && cpp_environment) {
                    bindings = mamba::bind_cpp_headers(*cpp_environment, texts);
                    cache_declarations(cache, bindings.declarations);
                    cache.error.clear();
                }
            } catch (const std::exception& error) {
                if (!resolved) {
                    if (cpp) cpp_environment.reset();
                    cache = {};
                }
                cache.error = error.what();
                cache.origins.clear();
                cache.calls = {};
                cache.text = std::make_shared<const std::string>(cpp ? "namespace cpp\n" : "namespace C\n");
            }
            inputs[std::string(cpp ? cpp_header_uri : header_uri)].saved = cache.text;
        };
        include(headers, false);
        include(cpp_headers, true);
        update(inputs);
        if (!bindings.plan || !cpp_environment) return;

        // Reuse the same Clang environment for every incremental revision.
        // A change in a Jvav argument can need a new specialization without
        // changing the set of included headers.
        std::vector<std::string_view> program;
        for (const auto& [uri, document] : inputs)
            program.push_back(uri.starts_with("file:") || uri.starts_with("untitled:") ?
                              std::string_view(*document.text()) : std::string_view{});
        try {
            while (mamba::resolve_cpp_calls(*cpp_environment, bindings, context, program, language)) {
                cache_declarations(cpp_headers, bindings.declarations);
                inputs.at(std::string(cpp_header_uri)).saved = cpp_headers.text;
                update(inputs);
            }
            const auto issues = mamba::cpp_call_errors(bindings);
            cpp_errors.assign(issues.begin(), issues.end());
        } catch (const std::exception& error) {
            cpp_headers.error = error.what();
        }
    }
} // namespace jvav
