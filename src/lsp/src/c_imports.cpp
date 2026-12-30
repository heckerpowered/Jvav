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

    bool analysis::hidden_header_name(std::string_view uri, std::string_view path) {
        const auto name = mamba::short_name(path);
        if (uri == objc_header_uri) return name.starts_with("_objc_") || name.starts_with("jvav_objc_");
        return uri == cpp_header_uri && (name.starts_with("_cpp_") || name.starts_with("jvav_cpp_"));
    }

    const analysis::header_symbol* analysis::header_at(std::size_t file, mamba::source_span name) const {
        const auto& uri = files[file].uri;
        if (!is_header(uri)) return nullptr;
        const auto& cache = uri == objc_header_uri ? objc_headers : uri == header_uri ? headers : cpp_headers;
        const auto found = cache.origins.find(name.offset);
        return found == cache.origins.end() ? nullptr : &found->second;
    }

    json::array analysis::header_completions(std::size_t index, std::size_t byte, std::string_view path, std::string_view mode, bool angle, std::optional<header_language>* search) const {
        const bool cpp = mode == "cpp";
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
        auto list = [&](const fs::path& root, bool frameworks = false, std::optional<fs::path> relative = {}) {
            std::error_code error;
            fs::directory_iterator entries(root / relative.value_or(directory), error);
            for (; !error && entries != fs::directory_iterator{}; entries.increment(error)) {
                const auto& entry = *entries;
                const auto file = entry.path().filename();
                if (frameworks && file.extension() != ".framework") continue;
                const auto name = frameworks ? file.stem().string() : file.string();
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
        if (mode == "objc") {
            if (!framework_directory) {
                if (search) *search = header_language::objc;
            } else if (!framework_directory->empty()) {
                const fs::path root(*framework_directory);
                if (directory.empty()) list(root, true);
                else {
                    const auto slash = path.find('/');
                    const auto name = std::string(path.substr(0, slash));
                    const auto framework_headers = root / (name + ".framework") / "Headers";
                    list(framework_headers, false, fs::path(path.substr(slash + 1, split - slash - 1)));
                }
            }
        }
        const auto& paths = cpp ? cpp_system_header_paths : system_header_paths;
        if (paths) {
            for (const auto& root : *paths) list(root);
        } else if (search && mode != "objc") *search = cpp ? header_language::cpp : header_language::c;
        return result;
    }

    void analysis::load_system_paths(header_language mode, const mamba::language_pack& language) {
        if (mode == header_language::objc && !framework_directory) framework_directory = mamba::objc_framework_directory();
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

    void analysis::suggest_header_imports(std::vector<import_candidate>& imports, json::array& visible, std::size_t index, std::string_view qualifier, std::string_view prefix, bool types_only, member_names existing, const receiver_argument* receiver, header_completion* completion, bool captured) const {
        if (!host_tools || !available_headers || (!receiver && prefix.empty() && qualifier.empty()) || prefix.starts_with("__")) return;
        if (!qualifier.empty() && !native_namespace(qualifier)) return;
        const auto& file = files[index];
        if (!file.uri.starts_with("file:") && !file.uri.starts_with("untitled:")) return;
        const auto directory = fs::path(path_from_uri(file.uri)).parent_path();
        header_index::accepts_receiver accepts;
        if (receiver) {
            using namespace mamba;
            const auto type = receiver->type;
            if (receiver->scalar && context.declarations.scalars[*receiver->scalar].distinct()) return;
            const auto width = integer_width(type);
            const bool integer = width == 8 || width == 16 || width == 32 || width == 64;
            const bool number = integer || type == type_symbol::real;
            const bool scalar = number || type == type_symbol::boolean;
            const bool cpp_object = is_class_type(type) && context.declarations.native_definition(type).cpp_object();
            const bool c_record = is_struct_type(type) && files[context.declarations.native_definition(type).file_index].uri == header_uri;
            const bool cpp_value = scalar || type == type_symbol::string || cpp_object;
            const bool address = is_pointer(type) || type == type_symbol::null_pointer;
            if (!cpp_value && !address && !c_record && !is_function_pointer(type)) return;
            accepts = [=, this](const header_index::parameter& first, bool cpp) {
                using kind = header_index::parameter::kind;
                if (cpp && !cpp_value) return false;
                if (!cpp && first.unsafe && receiver->safe_context) return false;
                switch (first.category) {
                    case kind::concrete: return match_parameter(*receiver, first.type) != receiver_match::none;
                    case kind::alias: return scalar || c_record || address || is_function_pointer(type);
                    case kind::record: return c_record;
                    case kind::pointer: return address;
                    case kind::callback: return is_function_pointer(type) || type == type_symbol::null_pointer;
                    case kind::cpp_value: return cpp_value;
                    case kind::arithmetic: return number;
                    case kind::integral: return integer && !is_character(type);
                    case kind::unsigned_integer: return is_unsigned_integer(type) && integer && !is_character(type);
                    case kind::algorithm: return scalar || type == type_symbol::string;
                }
                return false;
            };
        }
        const auto matches = available_headers->find(directory, qualifier, prefix, types_only, accepts, completion);
        if (matches.empty()) return;

        for (const auto& item : visible) existing.emplace(item.at("label").as_string());
        std::set<std::pair<bool, std::string>> included;
        const std::string_view text = *file.text;
        const auto tokens = mamba::lex_directives(text);
        auto token = [&](std::size_t i) { return text.substr(tokens.starts[i], tokens.lengths[i]); };
        bool checked_algorithms = receiver && mamba::cpp_checked_integer_algorithms(context.declarations.spelling(receiver->type), cpp_environment.get());
        for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
            if (tokens.kinds[i - 2] != mamba::token_kind::import_keyword || tokens.kinds[i] != mamba::token_kind::string_literal) continue;
            if (token(i - 1) != "cpp" && token(i - 1) != "C") continue;
            const auto literal = token(i);
            // Before Clang returns the dependency list, a local import is
            // already enough to rule out a system-only translation unit.
            if (checked_algorithms && !cpp_environment && token(i - 1) == "cpp" && !available_headers->standard_cpp_import(literal)) checked_algorithms = false;
            if (literal.size() > 2)
                included.emplace(token(i - 1) == "cpp", fs::path(literal.substr(1, literal.size() - 2)).lexically_normal().generic_string());
        }
        // The text index can see declarations behind inactive preprocessor
        // guards. Use those provisional names only until Clang has answered.
        const bool provisional_c = preview && !captured && !std::ranges::binary_search(files, header_uri, {}, &analysis::file::uri);
        for (const auto& match : matches) {
            if (existing.contains(match.name)) continue;
            if (receiver) {
                const auto& scope = context.files[index].scope;
                bool ambiguous = false;
                if (context.lookup_extension(scope, receiver->type, receiver->scalar, match.name, ambiguous) || ambiguous) continue;
                const auto target = context.lookup_call(scope, match.name, ambiguous);
                if (ambiguous || (target != context.functions.end() && (!match.cpp || files[target->second.file_index].uri != cpp_header_uri))) continue;
            }
            const auto name = fs::path(match.literal.substr(1, match.literal.size() - 2)).lexically_normal().generic_string();
            json::object item{{"label", match.name}, {"kind", receiver ? 2 : match.kind}, {"detail", match.detail}};
            const bool unsafe = receiver && receiver->safe_context && (match.unsafe || (match.cpp && !checked_algorithms));
            if (unsafe) {
                item["labelDetails"] = json::object{{"detail", "  unsafe"}};
                item["detail"] = "unsafe " + match.detail;
            }
            const bool needs_import = !included.contains({match.cpp, name});
            if (receiver) rank_member(item, unsafe ? member_group::unsafe_ufcs : member_group::ufcs, needs_import, receiver_match::generic);
            if (!needs_import) {
                const bool suggest = match.cpp ? receiver || (preview && !cpp_headers.cpp_names) : provisional_c;
                if (suggest && existing.insert(match.name).second) visible.push_back(std::move(item));
                continue;
            }
            imports.push_back({(match.cpp ? "cpp " : "C ") + match.literal, std::make_shared<const json::object>(std::move(item))});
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
            if (kind != "C" && kind != "cpp" && kind != "objc") continue;
            const auto& cache = header_for(kind);
            const auto name = fs::path(text.substr(start + 1, length - 2)).lexically_normal();
            auto target = (fs::path(path_from_uri(files[index].uri)).parent_path() / name).lexically_normal();
            if (text[start] == '<' || !cache.dependencies.contains(target.generic_string())) {
                // Only infer a search-path match when Clang actually read one unambiguous file.
                const auto suffix = "/" + name.generic_string();
                target.clear();
                for (const auto& path : cache.direct_headers) {
                    if (!path.ends_with(suffix)) {
                        if (kind != "objc" || !name.has_parent_path()) continue;
                        const auto first = name.begin()->string();
                        const auto relative = name.generic_string().substr(first.size() + 1);
                        if (!path.contains("/" + first + ".framework/") || !path.ends_with("/Headers/" + relative)) continue;
                    }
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
            for (auto* cache : { &headers, &cpp_headers, &objc_headers }) {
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
        if (&cache != &objc_headers) cache.index = index_source(*cache.text);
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

    analysis::header_plan analysis::plan_headers(const documents& inputs, const mamba::language_pack& language) const {
        bool imported = false;
        for (const auto& [uri, input] : inputs) {
            if (!uri.starts_with("file:") && !uri.starts_with("untitled:")) continue;
            const std::string_view text = *input.text();
            if (!text.contains("import")) continue;
            const auto tokens = mamba::lex_directives(text);
            for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i - 2] != mamba::token_kind::import_keyword || tokens.kinds[i] != mamba::token_kind::string_literal) continue;
                const auto mode = text.substr(tokens.starts[i - 1], tokens.lengths[i - 1]);
                // C++ and Objective-C can bind new specializations or selectors
                // even when the list of headers does not change.
                if (mode == "cpp" || mode == "objc") return header_plan::load;
                if (mode == "C") imported = true;
            }
        }
        // A completion catalog may still contain the previous binding
        // while its last import is being erased.
        if (!imported) return inputs.contains(header_uri) || inputs.contains(cpp_header_uri) ? header_plan::load : header_plan::none;
        if (!headers.index || headers.dirty || !headers.error.empty() || cpp_headers.text || objc_headers.text)
            return header_plan::load;
        try {
            // Resolve quoted paths exactly as the importer does. The same
            // spelling can refer to different files in different directories.
            const header_sources sources(inputs);
            if (mamba::c_headers(sources.paths, sources.texts, language) == headers.includes) return header_plan::cached_c;
        } catch (const std::exception&) {
            // Let the worker report invalid directives and inaccessible paths.
        }
        return header_plan::load;
    }

    void analysis::attach_c_headers(documents& inputs) const {
        auto& binding = inputs[std::string(header_uri)];
        binding.saved = headers.text;
        binding.index = headers.index;
    }

    std::optional<documents> analysis::cpp_completion_sources(const documents& inputs, const mamba::language_pack& language) const {
        if (!cpp_headers.cpp_names || !cpp_headers.index || cpp_headers.dirty || !cpp_headers.error.empty()) return {};
        if (objc_headers.text || headers.dirty || !headers.error.empty()) return {};
        // Only plain names are independent of the new call sites. The worker
        // still binds templates, overloads and selectors for every revision.
        const header_sources sources(inputs);
        try {
            if (mamba::host_headers(sources.paths, sources.texts, language, "cpp") != cpp_headers.includes ||
                mamba::c_headers(sources.paths, sources.texts, language) != headers.includes ||
                !mamba::host_headers(sources.paths, sources.texts, language, "objc").empty()) return {};
        } catch (const std::exception&) {
            return {};
        }
        auto result = inputs;
        if (headers.index) attach_c_headers(result);
        auto& binding = result[std::string(cpp_header_uri)];
        binding.saved = cpp_headers.text;
        binding.index = cpp_headers.index;
        return result;
    }

    std::unique_ptr<analysis> analysis::header_preview(const mamba::language_pack& language) const {
        auto result = std::make_unique<analysis>(language, purpose::completion);
        result->header_paths = header_paths;
        result->available_headers = available_headers;
        result->system_header_paths = system_header_paths;
        result->cpp_system_header_paths = cpp_system_header_paths;
        result->framework_directory = framework_directory;
        // Share only immutable declarations and names. The compiler session,
        // Clang environment and origin maps stay with the worker.
        auto reuse = [](header_cache& to, const header_cache& from) {
            if (from.dirty || !from.error.empty()) return;
            to.includes = from.includes;
            to.calls = from.calls;
            to.text = from.text;
            to.index = from.index;
            to.cpp_names = from.cpp_names;
        };
        reuse(result->headers, headers);
        reuse(result->cpp_headers, cpp_headers);
        reuse(result->objc_headers, objc_headers);
        return result;
    }

    void analysis::update_preview(documents& inputs, const mamba::language_pack& language, std::string_view edited_uri) {
        const header_sources source(inputs);
        auto reuse = [&](const header_cache& cache, std::string_view mode, std::string_view uri) {
            if (!cache.text || cache.dirty) return;
            try {
                const auto includes = mode == "C" ? mamba::c_headers(source.paths, source.texts, language) : mamba::host_headers(source.paths, source.texts, language, mode);
                if (includes == cache.includes) inputs[std::string(uri)].saved = cache.text;
            } catch (const std::exception&) {
                // The full analysis reports malformed directives.
            }
        };
        reuse(headers, "C", header_uri);
        reuse(cpp_headers, "cpp", cpp_header_uri);
        reuse(objc_headers, "objc", objc_header_uri);
        update(inputs, edited_uri);
    }

    void analysis::update_with_headers(documents& inputs, const mamba::language_pack& language, std::span<const std::string> flags, const token_consumer& on_tokens, const project_observer& observe) {
        const header_sources sources(inputs);
        const auto& paths = sources.paths;
        const auto& texts = sources.texts;
        mamba::cpp_header_index bindings;
        cpp_errors.clear();
        auto include = [&](header_cache& cache, std::string_view mode, std::string_view uri) {
            const bool cpp = mode == "cpp";
            const bool objc = mode == "objc";
            bool resolved = false;
            try {
                auto includes = mode == "C" ? mamba::c_headers(paths, texts, language) : mamba::host_headers(paths, texts, language, mode);
                resolved = true;
                if (includes.empty()) {
                    if (cpp) cpp_environment.reset();
                    if (objc) objc_environment.reset();
                    cache = {};
                    return;
                }
                if (cache.dirty || includes != cache.includes) {
                    cache = {};
                    cache.includes = std::move(includes);
                    if (objc) {
                        objc_environment.reset();
                        objc_environment = mamba::read_objc_headers(cache.includes, flags, language);
                    } else if (cpp) {
                        cpp_environment.reset();
                        cpp_environment = mamba::read_cpp_headers(cache.includes, flags, language, true);
                        cache.cpp_names = std::make_shared<const std::vector<mamba::cpp_candidate>>(mamba::cpp_candidates(*cpp_environment, {}, {}, false));
                    } else {
                        auto index = mamba::read_c_headers(cache.includes, flags, {}, language);
                        cache_declarations(cache, index);
                    }
                }
                if (objc && objc_environment) {
                    auto index = mamba::bind_objc_headers(*objc_environment, texts, true);
                    cache_declarations(cache, index.declarations);
                    cache.error.clear();
                }
                if (cpp && cpp_environment) {
                    bindings = mamba::bind_cpp_headers(*cpp_environment, texts, language);
                    if (bindings.origins_changed) cache.text.reset();
                    cache_declarations(cache, bindings.declarations);
                    cache.error.clear();
                }
            } catch (const std::exception& error) {
                if (!resolved) {
                    if (cpp) cpp_environment.reset();
                    if (objc) objc_environment.reset();
                    cache = {};
                }
                cache.error = error.what();
                cache.origins.clear();
                cache.calls = {};
                cache.text = std::make_shared<const std::string>("namespace " + std::string(mode) + "\n");
            }
            inputs[std::string(uri)].saved = cache.text;
        };
        include(headers, "C", header_uri);
        include(cpp_headers, "cpp", cpp_header_uri);
        include(objc_headers, "objc", objc_header_uri);
        if (observe.c_headers_ready && headers.index && headers.error.empty() && !cpp_headers.text && !objc_headers.text &&
            !observe.c_headers_ready()) return;
        if (!bindings.plan || !cpp_environment) return update(inputs, {}, on_tokens, observe);
        update(inputs);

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
