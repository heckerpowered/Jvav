#include "cpp_headers.h"
#include "cpp_imports.h"
#include "clang_ast.h"
#include "clang_tools.h"

#include <code_analysis/lexer/lexer.h>
#include <code_analysis/binding/namespaces.h>
#include <messages.h>

#include <algorithm>
#include <filesystem>
#include <future>
#include <sstream>
#include <stdexcept>

namespace mamba {
    namespace fs = std::filesystem;

    namespace {
        template<class Accept>
        bool scan_imports(std::string_view source, std::string_view mode, Accept accept) {
            using enum token_kind;
            if (!source.contains(mode)) return false;
            const auto tokens = lex_directives(source);
            const auto text = [&](std::size_t i) { return source.substr(tokens.starts[i], tokens.lengths[i]); };
            bool found = false;
            for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i - 2] != import_keyword || tokens.kinds[i - 1] != identifier ||
                    text(i - 1) != mode || tokens.kinds[i] != string_literal) continue;
                accept(text(i));
                found = true;
            }
            return found;
        }

        std::vector<std::string> cpp_command(std::span<const std::string> flags, const language_pack& language) {
            std::vector<std::string> command{clang_driver(language, true), "-x", "c++", "-std=gnu++20"};
            command.insert(command.end(), flags.begin(), flags.end());
            return command;
        }

        // Profiles specify the safe surface; the external C++ compiler still
        // instantiates the class and selects each actual overload. No iterators,
        // addresses or proxy references survive a call.
        cpp::binding sequence(const std::string& name, const std::string& path) {
            cpp::binding type{name, "std::" + name, 1, true, {path, "std::" + name + "<T>"}};
            type.operations = {
                {"", "", {}}, {"", "", {{"count", "usize"}}}, {"", "", {{"count", "usize"}, {"value", "T"}}},
                {"size", "usize", {}}, {"empty", "bool", {}}, {"clear", "void", {}},
                {"resize", "void", {{"count", "usize"}}},
                {"push_back", "void", {{"value", "T"}}}, {"pop_back", "void", {}, {}, true},
                {"front", "T", {}, {}, true}, {"back", "T", {}, {}, true}
            };
            if (name != "list") {
                type.operations.push_back({"at", "T", {{"index", "usize"}}});
                type.operations.push_back({"_cpp_assign", "void", {{"index", "usize"}, {"value", "T"}}});
            }
            if (name == "vector") {
                type.operations.push_back({"capacity", "usize", {}});
                type.operations.push_back({"reserve", "void", {{"count", "usize"}}});
            } else {
                type.operations.push_back({"push_front", "void", {{"value", "T"}}});
                type.operations.push_back({"pop_front", "void", {}, {}, true});
            }
            return type;
        }
    }

    bool imports_host_headers(std::string_view source) {
        const auto ignore = [](std::string_view) {};
        return scan_imports(source, "cpp", ignore) || scan_imports(source, "objc", ignore);
    }

    std::vector<std::string> host_headers(std::span<const std::string> paths, std::span<const std::string_view> sources, const language_pack& language, std::string_view mode) {
        const auto path_error = mode == "objc" ? msg::objc_header_path : msg::cpp_header_path;
        std::vector<std::string> result;
        for (std::size_t file = 0; file < sources.size(); ++file) {
            scan_imports(sources[file], mode, [&](std::string_view literal) {
                const auto name = literal.substr(1, literal.size() - 2);
                const bool angle = literal.front() == '<';
                if (name.empty() || (!angle && literal.front() != '"') ||
                    name.find_first_of("\"\\<>\r\n") != name.npos || name.contains('\0') ||
                    (angle && name.find_first_of(" \t") != name.npos))
                    throw std::invalid_argument(paths[file] + ": " + language(path_error));
                std::string header(literal);
                if (!angle) {
                    const auto local = fs::absolute(paths[file]).parent_path() / fs::path(name);
                    if (fs::is_regular_file(local) || name.starts_with('.') || fs::path(name).is_absolute())
                        header = '"' + local.lexically_normal().generic_string() + '"';
                    if (header.find_first_of("\"\r\n", 1) != header.size() - 1)
                        throw std::invalid_argument(language(path_error));
                }
                if (!std::ranges::contains(result, header)) result.push_back(std::move(header));
            });
        }
        return result;
    }

    std::vector<std::string> cpp_system_include_paths(const language_pack& language) {
        return clang_include_paths(cpp_command({}, language), language);
    }

    namespace {
        // -ast-list emits qualified names, including overloads, parameters,
        // compiler internals and template specializations. Keep only ordinary
        // identifier paths. A name is merely a candidate until Clang checks it.
        void index_names(cpp::catalog& catalog, const std::string& listing) {
            std::istringstream input(listing);
            for (std::string name; std::getline(input, name);) {
                if (name.ends_with('\r')) name.pop_back();
                if (name.empty() || name.starts_with('_') || name.contains("::_")) continue;
                const auto split = name.rfind("::");
                if (split != name.npos && name[split + 2] == '~') {
                    // A class with only a destructor has no ordinary members.
                    // It still needs the construction and lifetime checks.
                    catalog.members.try_emplace(name.substr(0, split));
                    continue;
                }
                if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:") != name.npos) continue;
                if (split == name.npos) {
                    catalog.paths[name].insert(name);
                    continue;
                }
                const auto member = name.substr(split + 2);
                const auto owner = name.substr(0, split);
                // Clang also lists constructors as ns::Type::Type. They
                // belong to the record and must not shadow its name.
                if (owner != member && !owner.ends_with("::" + member))
                    catalog.paths[member].insert(name);
                catalog.members[owner].insert(member);
            }
        }

        void index_includes(c_header_index& index, const std::string& trace) {
            std::istringstream input(trace);
            for (std::string line; std::getline(input, line);) {
                const auto depth = line.find_first_not_of('.');
                if (!depth || depth == line.npos || line[depth] != ' ') continue;
                if (line.ends_with('\r')) line.pop_back();
                const auto path = fs::absolute(line.substr(depth + 1)).lexically_normal().generic_string();
                index.dependencies.insert(path);
                if (depth == 1) index.direct_headers.insert(path);
            }
        }

        struct usage {
            std::set<std::string, std::less<>> words;
            std::map<std::string, std::size_t, std::less<>> calls;
            cpp::cpp_template_uses templates;
            bool subscript = false;

            void collect(std::string_view source) {
                using enum token_kind;
                std::visit([&](const auto& tokens) {
                    const auto count = tokens.kinds.size();
                    const auto text = [&](std::size_t i) { return source.substr(tokens.starts[i], tokens.lengths[i]); };
                    for (std::size_t i = 0; i < count; ++i) {
                        // The full lexer splits <vector> into tokens. A
                        // header path is not a use of the type it provides.
                        if (tokens.kinds[i] == less && i >= 2 && tokens.kinds[i - 2] == import_keyword && text(i - 1) == "cpp") {
                            const auto end = source.find_first_of(">\r\n", tokens.starts[i]);
                            if (end != source.npos && source[end] == '>') {
                                while (i + 1 < count && tokens.starts[i + 1] <= end) ++i;
                                continue;
                            }
                        }
                        if (text(i) == "[") subscript = true;
                        if (tokens.kinds[i] != identifier) continue;
                        auto word = std::string(text(i));
                        // Retain explicit C++ namespace components. Ordinary
                        // Jvav receiver paths stay in the semantic pass.
                        if (i >= 4 && tokens.kinds[i - 1] == dot) {
                            std::size_t start = i;
                            while (start >= 2 && tokens.kinds[start - 1] == dot && tokens.kinds[start - 2] == identifier)
                                start -= 2;
                            if (start + 2 < i && text(start) == "cpp") {
                                const auto first = tokens.starts[start + 2];
                                word = path_name(source.substr(first, tokens.starts[i] + tokens.lengths[i] - first));
                            }
                        }
                        words.insert(word);
                        if (i + 1 >= count) continue;
                        if (tokens.kinds[i + 1] == open_parenthesis) {
                            calls.try_emplace(word, 0);
                            continue;
                        }
                        if (tokens.kinds[i + 1] != less || (i && tokens.kinds[i - 1] == import_keyword)) continue;
                        std::size_t arity = 1;
                        for (std::size_t j = i + 2; j + 1 < count; ++j) {
                            if (tokens.kinds[j] != identifier) break;
                            const auto end = tokens.kinds[j + 1];
                            if (end == comma) {
                                ++arity;
                                ++j;
                                continue;
                            }
                            if (end != greater && end != greater_equals && end != shift_right && end != shift_right_equals && end != dot) break;
                            calls[word] = arity;
                            if (arity != 1) break;
                            const auto type = lookup_type(text(j));
                            auto& types = templates[cpp_import_name(word)];
                            if (type == type_symbol::error || end == dot) types.emplace();
                            else for (const auto& builtin : builtin_types) {
                                if (type != builtin.type) continue;
                                types.emplace(type == type_symbol::char8 ? "char" : builtin.name);
                                break;
                            }
                            break;
                        }
                    }
                }, lex({0, source}));
            }
        };
    }

    std::string cpp::catalog::qualify(std::string_view name) const {
        const auto found = paths.find(short_name(name));
        if (found == paths.end()) return {};
        if (name.contains('.')) {
            std::string qualified;
            for (const char c : name) {
                if (c == '.') qualified += "::";
                else qualified += c;
            }
            return found->second.contains(qualified) ? qualified : std::string{};
        }
        const auto& names = found->second;
        const auto standard = "std::" + std::string(name);
        if (names.contains(standard)) return standard;
        if (names.size() == 1) return *names.begin();
        // Do not arbitrarily choose between unrelated C++ namespaces.
        return {};
    }

    std::vector<cpp_candidate> cpp_candidates(const cpp_header_environment& env,
        std::string_view owner, std::string_view prefix, bool members) {
        std::vector<cpp_candidate> result;
        if (!owner.empty()) {
            if (owner.starts_with("cpp.")) owner.remove_prefix(4);
            const auto qualified = env.catalog.qualify(cpp_import_spelling(owner.substr(0, owner.find('<'))));
            if (!members) {
                const auto group = env.catalog.members.find(qualified);
                if (group == env.catalog.members.end()) return result;
                for (const auto& name : group->second) {
                    if (!name.starts_with(prefix) || !clang_ast::identifier(name)) continue;
                    const auto path = qualified + "::" + name;
                    result.push_back({name, path, env.catalog.members.contains(path)});
                }
                return result;
            }
            const auto entry = env.locations.find(qualified);
            if (entry == env.locations.end()) return result;
            for (const auto& [name, overloads] : entry->second.members) {
                if (name.empty() || !name.starts_with(prefix)) continue;
                result.push_back({name, overloads.begin()->second.spelling, false});
            }
            return result;
        }
        for (auto it = env.catalog.paths.lower_bound(prefix); it != env.catalog.paths.end(); ++it) {
            const auto& name = it->first;
            if (!name.starts_with(prefix)) break;
            const auto path = env.catalog.qualify(name);
            if (path.empty() || !clang_ast::identifier(name)) continue;
            // Do not suggest class members or template parameters as free
            // functions. Declaration-based bindings supply local names.
            if (path != "std::" + name && path != name) continue;
            result.push_back({name, path, env.catalog.members.contains(path)});
        }
        return result;
    }

    bool cpp_checked_integer_algorithms(std::string_view receiver, const cpp_header_environment* environment) {
        return (!environment || environment->system_headers_only) &&
            (receiver == "int" || receiver == "uint32" || receiver == "int64" || receiver == "uint64");
    }

    std::vector<cpp_candidate> cpp_receiver_candidates(const cpp_header_environment& env, std::string_view receiver) {
        if (receiver.starts_with("cpp.")) {
            const auto owner = env.catalog.qualify(cpp_import_spelling(receiver.substr(4)));
            if (const auto found = env.receiver_candidates.find(owner); found != env.receiver_candidates.end()) return found->second;
            return {};
        }
        // These algorithms are discovered by expression probes, not by
        // importing entire STL overload sets into the editor.
        std::vector<cpp_candidate> result;
        if (cpp_checked_integer_algorithms(receiver)) {
            for (const std::string name : {"min", "max", "clamp", "gcd"}) {
                const auto path = env.catalog.qualify(name);
                if (path == "std::" + name)
                    result.push_back({name, path + (name == "clamp" ? "(value, low, high)" : "(a, b)"), false});
            }
        }
        return result;
    }

    std::shared_ptr<cpp_header_environment> read_cpp_headers(std::span<const std::string> headers,
        std::span<const std::string> flags, const language_pack& language, bool editor) {
        auto env = std::make_shared<cpp_header_environment>();
        env->editor = editor;
        env->command = cpp_command(flags, language);
        for (const auto& header : headers) env->includes += "#include " + header + "\n";

        // Use the very same include directives for discovery, queries and
        // compilation. Clang resolves frameworks, relative -I paths, system
        // directories and extensionless files using its own search rules.
        // The dependency scan uses the same immutable command and includes.
        // Overlap it with the larger name index for interactive clients.
        std::future<std::set<std::string>> pending;
        if (editor) pending = std::async([env, header = headers.front(), &language] { return cpp::project_headers(*env, header, language); });
        std::string trace;
        const auto names = run_clang(env->command, clang_query::cpp_index, headers.front(), language, env->includes, &trace);
        index_includes(env->index, trace);
        index_names(env->catalog, names);
        auto& api = env->declarations;
        // These audited operations preserve the old safe API. They are
        // selected by declaration, never used to decide which files can load.
        for (const std::string type : {"vector", "deque", "list"}) {
            const auto owner = "std::" + type;
            const auto entry = env->catalog.members.find(owner);
            if (entry == env->catalog.members.end() || !entry->second.contains("push_back")) continue;
            const auto file = std::ranges::find_if(env->index.dependencies, [&](const auto& path) { return path.ends_with("/" + type); });
            if (file != env->index.dependencies.end()) api.classes.push_back(sequence(type, *file));
        }
        if (env->catalog.qualify("cout") == "std::cout" && env->catalog.qualify("clog") == "std::clog") {
            for (const auto& path : env->index.dependencies)
                if (path.ends_with("/iostream")) api.iostream = path;
        }
        if (!env->index.direct_headers.empty()) {
            const auto files = pending.valid() ? pending.get() : cpp::project_headers(*env, *env->index.direct_headers.begin(), language);
            cpp::read_declarations(*env, names, files, language);
        }
        // Never flatten two unrelated scopes to one Jvav declaration. Both
        // remain addressable through their full cpp.namespace.name paths.
        std::map<std::string, std::set<std::string>> exported;
        for (const auto& record : api.classes) exported[record.name].insert(record.qualified);
        for (const auto& [path, op] : api.functions) exported[op.name].insert(path);
        std::erase_if(api.classes, [&](const auto& record) {
            return !record.trusted && exported[record.name].size() > 1;
        });
        std::erase_if(api.functions, [&](const auto& entry) {
            return exported[entry.second.name].size() > 1;
        });
        return env;
    }

    void render_cpp_headers(const cpp_header_environment& environment, cpp_header_index& bindings) {
        bindings.adapter = environment.includes;
        bindings.declarations = environment.index;
        cpp::generate_adapter(bindings, bindings.plan->api, bindings.plan->arguments);
    }

    cpp_header_index bind_cpp_headers(cpp_header_environment& environment, std::span<const std::string_view> sources, const language_pack& language) {
        usage used;
        for (const auto text : sources) used.collect(text);
        cpp_header_index result;
        result.plan = std::make_shared<cpp_binding_plan>();
        auto& plan = *result.plan;
        plan.arguments = std::move(used.templates);
        auto& api = plan.api;
        for (auto& record : environment.declarations.classes) {
            const bool referenced = used.words.contains(record.name);
            if (!environment.editor && !referenced) continue;
            // A standard header can transitively expose several container
            // profiles. Their signatures are already available. Only ask Clang
            // for locations and extra members once a source names the type.
            if (environment.editor && record.trusted && (referenced || used.words.contains(record.qualified)) && !environment.locations.contains(record.qualified)) {
                const auto& symbols = cpp::locate(environment, record.qualified, language);
                if (!symbols.declaration.path.empty()) {
                    record.origin = symbols.declaration;
                    record.origin.spelling += "<T>";
                }
                for (auto& op : record.operations) op.origin = symbols.origin(op.name, op.parameters.size());
                // The generated text can be identical even though both the
                // previous call plan and the editor's origin map are stale.
                environment.previous.reset();
                result.origins_changed = true;
            }
            auto& selected = api.classes.emplace_back(record);
            if (!environment.editor)
                std::erase_if(selected.operations, [&](const auto& op) {
                    return !op.name.empty() && !used.words.contains(op.name) && !(used.subscript && (op.name == "at" || op.name == "_cpp_assign"));
                });
        }
        for (const auto& entry : environment.declarations.functions) {
            if (environment.editor || used.words.contains(entry.second.name)) api.functions.push_back(entry);
        }
        if (environment.editor || used.words.contains("cout") || used.words.contains("cerr") ||
            used.words.contains("clog") || used.words.contains("endl") || used.words.contains("ostream"))
            api.iostream = environment.declarations.iostream;
        for (const auto& [name, arity] : used.calls) {
            const auto local = cpp_import_name(name);
            if (std::ranges::any_of(api.classes, [&](const auto& record) { return record.name == local; })) continue;
            const auto qualified = environment.catalog.qualify(name);
            if (qualified.empty() || qualified == "std" || !environment.catalog.members.contains(qualified)) continue;
            if (!clang_ast::identifier(local) || lookup_type(local) != type_symbol::error) continue;
            api.classes.push_back({local, qualified, arity, false, {}});
        }
        render_cpp_headers(environment, result);
        if (environment.editor) {
            plan.initial_source = result.declarations.source;
            const auto& previous = environment.previous;
            if (previous && !previous->applied.empty() && previous->initial_source == plan.initial_source) {
                // Keep the virtual file stable during edits that do not change
                // any C++ calls. The semantic pass checks this assumption.
                plan.initial_api = std::move(plan.api);
                plan.api = previous->api;
                plan.applied = previous->applied;
                render_cpp_headers(environment, result);
            }
        }
        return result;
    }
} // namespace mamba
