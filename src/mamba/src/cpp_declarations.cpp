#include "cpp_imports.h"
#include "clang_ast.h"
#include "clang_tools.h"

#include <messages.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace mamba::cpp {
    namespace {
        using namespace clang_ast;
        namespace fs = std::filesystem;

        bool flag(const json::object& node, const char* key) {
            const auto* value = node.if_contains(key);
            return value && value->is_bool() && value->as_bool();
        }

        c_origin location(const json::object& node, const std::string& parent, std::string signature) {
            c_origin result{parent, std::move(signature)};
            const auto* loc = node.if_contains("loc");
            if (!loc || !loc->is_object()) return result;
            const auto& pos = loc->as_object();
            const auto path = field(pos, "file");
            if (!path.empty() && !path.starts_with('<'))
                result.path = fs::absolute(fs::path(path)).lexically_normal().generic_string();
            if (const auto* offset = pos.if_contains("offset")) result.offset = offset->to_number<std::size_t>();
            return result;
        }

        // Clang emits a sequence of JSON documents for -ast-dump-filter.
        // Parse each root separately, releasing the previous one immediately.
        template<class Visit>
        void query(std::vector<std::string> command, const std::string& filter, const std::string& header,
                   const std::string& includes, const language_pack& language, Visit visit) {
            if (!filter.empty()) command.insert(command.end(), {"-Xclang", "-ast-dump-filter=" + filter});
            const auto bytes = run_clang(std::move(command), clang_query::declarations, header, language, includes);
            parse_dump(bytes, visit);
        }
    }

    std::string scalar(std::string_view name, std::string_view parameter) {
        if (name.starts_with("const ")) name.remove_prefix(6);
        if (!parameter.empty() && name == parameter) return "T";
        if (name == "void" || name == "int" || name == "float" || name == "double" || name == "bool" || name == "char")
            return std::string(name);
        if (name == "std::string" || name == "std::basic_string<char>" || name == "std::__cxx11::basic_string<char>" ||
            name == "std::__1::basic_string<char>") return "string";
        if (name.starts_with("std::")) name.remove_prefix(5);
        if (name == "size_t") return "usize";
        if (name == "signed char" || name == "int8_t") return "int8";
        if (name == "unsigned char" || name == "uint8_t") return "uint8";
        if (name == "short" || name == "int16_t") return "int16";
        if (name == "unsigned short" || name == "uint16_t") return "uint16";
        if (name == "int32_t") return "int";
        if (name == "unsigned int" || name == "uint32_t") return "uint32";
        if (name == "long") return sizeof(long) == 8 ? "int64" : "int";
        if (name == "unsigned long") return sizeof(long) == 8 ? "uint64" : "uint32";
        if (name == "long long" || name == "int64_t") return "int64";
        if (name == "unsigned long long" || name == "uint64_t") return "uint64";
        return {};
    }

    namespace {
        std::string signature(const json::object& node, const std::string& qualified) {
            const auto type = spelling(node);
            const auto split = type.find('(');
            if (split == type.npos) return qualified;
            const bool ctor = field(node, "kind") == "CXXConstructorDecl";
            return (ctor ? "" : std::string(type.substr(0, split))) + qualified + std::string(type.substr(split));
        }

        std::optional<operation> callable(const json::object& node, const std::string& path,
            const std::string& prefix, std::string_view parameter = {}) {
            if (flag(node, "isImplicit") || flag(node, "explicitlyDeleted") || flag(node, "variadic") ||
                flag(node, "pure") || field(node, "storageClass") == "static") return {};
            const bool ctor = field(node, "kind") == "CXXConstructorDecl";
            const auto name = std::string(field(node, "name"));
            if (!ctor && (!identifier(name) || name.starts_with("_cpp_") || name.starts_with("jvav_cpp_"))) return {};
            const auto type = spelling(node);
            const auto split = type.find(" (");
            if (split == type.npos || type.ends_with(" &&")) return {};
            const auto result = scalar(type.substr(0, split), parameter);
            if (result.empty()) return {};
            operation op{ctor ? "" : name, result, {}, location(node, path, signature(node, prefix + name))};
            for (const auto& entry : children(node)) {
                const auto& arg = entry.as_object();
                if (field(arg, "kind") != "ParmVarDecl") continue;
                auto t = spelling(arg);
                if (t.starts_with("const ") && t.ends_with(" &")) t.remove_suffix(2);
                auto arg_type = scalar(t, parameter);
                if (arg_type.empty() || arg_type == "void") return {};
                auto id = std::string(field(arg, "name"));
                if (!identifier(id) || id.starts_with('_')) id = "arg" + std::to_string(op.parameters.size());
                op.parameters.push_back({std::move(id), std::move(arg_type)});
            }
            return op;
        }

        void read_class(interface& api, const json::object& node, const c_origin& origin,
                        const std::string& prefix, std::string_view parameter) {
            const auto name = std::string(field(node, "name"));
            if (!flag(node, "completeDefinition") || flag(node, "isImplicit") || !identifier(name)) return;
            const auto& data = node.at("definitionData").as_object();
            if (flag(data, "isAbstract")) return;
            binding record{name, prefix + name, !parameter.empty(), false, origin};
            record.origin.spelling = std::string(field(node, "tagUsed")) + " " + record.qualified + (parameter.empty() ? "" : "<T>");
            if (const auto* ctor = data.if_contains("defaultCtor"); ctor && flag(ctor->as_object(), "needsImplicit"))
                record.operations.push_back({"", "void", {}, record.origin});
            bool accessible = field(node, "tagUsed") == "struct";
            for (const auto& entry : children(node)) {
                const auto& member = entry.as_object();
                const auto kind = field(member, "kind");
                if (kind == "AccessSpecDecl") accessible = field(member, "access") == "public";
                if (kind == "CXXDestructorDecl" && !flag(member, "isImplicit") &&
                    (!accessible || flag(member, "explicitlyDeleted") || spelling(member).contains("noexcept(false)"))) return;
                if (!accessible || (kind != "CXXMethodDecl" && kind != "CXXConstructorDecl")) continue;
                auto op = callable(member, origin.path, record.qualified + "::", parameter);
                if (op) record.operations.push_back(std::move(*op));
            }
            if (std::ranges::none_of(record.operations, [](const operation& op) { return op.name.empty(); })) return;
            api.classes.push_back(std::move(record));
        }

        // A free function accepting a class is bound lazily. Keep its first
        // parameter for completion before the first call has been checked.
        void index_receiver(cpp_header_environment& env, const json::object& node, const std::string& name, const std::string& prefix) {
            if (!env.editor || !identifier(name) || flag(node, "explicitlyDeleted") || env.catalog.qualify(name) != prefix + name) return;
            for (const auto& child : children(node)) {
                const auto& parameter = child.as_object();
                if (field(parameter, "kind") != "ParmVarDecl") continue;
                auto type = spelling(parameter);
                if (type.starts_with("const ")) type.remove_prefix(6);
                if (type.ends_with(" &")) type.remove_suffix(2);
                auto owner = prefix + std::string(type);
                if (!env.catalog.members.contains(owner)) owner = type;
                if (env.catalog.members.contains(owner))
                    env.receiver_candidates[owner].push_back({name, signature(node, prefix + name), false});
                break;
            }
        }

        void read_node(cpp_header_environment& env, const json::object& node, const std::set<std::string>& accepted,
                       const std::string& path, const std::string& prefix) {
            auto& api = env.declarations;
            const auto kind = field(node, "kind");
            const auto name = std::string(field(node, "name"));
            auto origin = location(node, path, {});
            if (kind != "TranslationUnitDecl" && !accepted.contains(origin.path)) return;
            if (kind == "TranslationUnitDecl" || kind == "NamespaceDecl" || kind == "LinkageSpecDecl") {
                if (kind == "NamespaceDecl" && (!identifier(name) || name == "std")) return;
                const auto space = kind == "NamespaceDecl" ? prefix + name + "::" : prefix;
                for (const auto& entry : children(node)) {
                    const auto& child = entry.as_object();
                    // Repeated source paths are omitted in Clang's JSON.
                    auto loc = location(child, origin.path, {});
                    if (!loc.path.empty()) origin.path = loc.path;
                    read_node(env, child, accepted, origin.path, space);
                }
            } else if (kind == "ClassTemplateDecl") {
                std::string_view parameter;
                const json::object* definition = nullptr;
                for (const auto& entry : children(node)) {
                    const auto& child = entry.as_object();
                    const auto tag = field(child, "kind");
                    if (tag == "TemplateTypeParmDecl") {
                        if (!parameter.empty() || flag(child, "isParameterPack")) return;
                        parameter = field(child, "name");
                    } else if (tag == "NonTypeTemplateParmDecl" || tag == "TemplateTemplateParmDecl") return;
                    else if (tag == "CXXRecordDecl" && flag(child, "completeDefinition")) definition = &child;
                }
                if (definition && !parameter.empty()) read_class(api, *definition, origin, prefix, parameter);
            } else if (kind == "CXXRecordDecl") read_class(api, node, origin, prefix, {});
            else if (kind == "FunctionDecl" && !node.contains("previousDecl")) {
                index_receiver(env, node, name, prefix);
                if (auto op = callable(node, origin.path, prefix)) api.functions.emplace_back(prefix + name, std::move(*op));
            }
        }

        void public_members(symbols& symbols, const json::object& node, const std::string& qualified) {
            const auto& path = symbols.declaration.path;
            bool accessible = field(node, "tagUsed") == "struct";
            const auto add = [&](const json::object& method) {
                const auto kind = field(method, "kind");
                const bool ctor = kind == "CXXConstructorDecl";
                if ((!ctor && kind != "CXXMethodDecl") || flag(method, "isImplicit") || flag(method, "explicitlyDeleted")) return;
                const auto name = ctor ? std::string{} : std::string(field(method, "name"));
                if (!ctor && (name.starts_with('_') || !identifier(name) || spelling(method).ends_with(" &&"))) return;
                const auto arity = std::ranges::count_if(children(method), [](const json::value& value) {
                    return field(value.as_object(), "kind") == "ParmVarDecl";
                });
                const auto full = ctor ? qualified : qualified + "::" + name;
                symbols.members[name].try_emplace(arity, location(method, path, signature(method, full)));
            };
            for (const auto& entry : children(node)) {
                const auto& method = entry.as_object();
                const auto kind = field(method, "kind");
                if (kind == "AccessSpecDecl") accessible = field(method, "access") == "public";
                if (!accessible) continue;
                if (kind == "UsingDecl" || kind == "UnresolvedUsingValueDecl") {
                    // A dependent base can expose a public method through
                    // using Base::name without repeating its signature.
                    const auto exposed = field(method, "name");
                    const auto name = std::string(exposed.substr(exposed.rfind(':') + 1));
                    if (identifier(name) && !name.starts_with('_'))
                        symbols.members[name].try_emplace(0, location(method, symbols.declaration.path, qualified + "::" + name));
                } else if (kind == "FunctionTemplateDecl") {
                    for (const auto& child : children(method)) add(child.as_object());
                } else add(method);
            }
        }

        void read_location(symbols& symbols, const json::object& node, const std::string& qualified) {
            const auto kind = field(node, "kind");
            if (kind == "FunctionDecl" || kind == "FunctionTemplateDecl") {
                if (symbols.declaration.path.empty()) symbols.declaration = location(node, {}, signature(node, qualified));
                return;
            }
            const json::object* definition = nullptr;
            if (kind == "CXXRecordDecl" && flag(node, "completeDefinition")) definition = &node;
            if (kind == "ClassTemplateDecl") {
                for (const auto& child : children(node)) {
                    const auto& record = child.as_object();
                    if (field(record, "kind") == "CXXRecordDecl" && flag(record, "completeDefinition")) definition = &record;
                }
            }
            if (definition) {
                symbols.declaration = location(node, {}, qualified);
                public_members(symbols, *definition, qualified);
            }
        }

        // Parse Make's escaped spaces and continuations from the dependency
        // list. Only application headers may contribute new public bindings.
        std::set<std::string> dependencies(std::string_view bytes) {
            std::set<std::string> files;
            std::string path;
            for (std::size_t i = bytes.find(':') + 1; i < bytes.size(); ++i) {
                const char c = bytes[i];
                if (c == '\\' && i + 1 < bytes.size()) {
                    if (bytes[i + 1] == '\n') ++i;
                    else if (bytes[i + 1] == ' ' || bytes[i + 1] == '#' || bytes[i + 1] == '\\') path += bytes[++i];
                    else path += c;
                } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                    if (!path.empty()) files.insert(fs::absolute(path).lexically_normal().generic_string());
                    path.clear();
                } else path += c;
            }
            return files;
        }

        // When a local file pulls in the STL, filter the dump by declaration
        // roots listed by Clang. Tokens are used only to bound those queries,
        // never to derive C++ types, accessibility or the namespace of a call.
        std::set<std::string> filters(const std::set<std::string>& headers, const std::string& names) {
            std::set<std::string> candidates;
            for (const auto& path : headers) {
                std::ifstream input(path, std::ios::binary);
                std::string bytes(std::istreambuf_iterator<char>(input), {});
                const std::string_view text(bytes);
                std::visit([&](const auto& tokens) {
                    auto word = [&](std::size_t i) { return text.substr(tokens.starts[i], tokens.lengths[i]); };
                    for (std::size_t i = 1; i < tokens.kinds.size(); ++i) {
                        const auto before = word(i - 1);
                        if (before == "class" || before == "struct" || before == "namespace" ||
                            (i + 1 < tokens.kinds.size() && tokens.kinds[i + 1] == token_kind::open_parenthesis))
                            candidates.emplace(word(i));
                    }
                }, lex({0, text}));
            }
            std::istringstream lines(names);
            std::set<std::string> result;
            for (std::string line; std::getline(lines, line);) {
                if (line.ends_with('\r')) line.pop_back();
                if (line != "std" && candidates.contains(line) && identifier(line)) result.insert(std::move(line));
            }
            return result;
        }
    }

    c_origin symbols::origin(const std::string& member, std::size_t arity) const {
        const auto found = members.find(member);
        if (found == members.end()) return member.empty() ? declaration : c_origin{};
        const auto exact = found->second.find(arity);
        return exact != found->second.end() ? exact->second : found->second.begin()->second;
    }

    const symbols& locate(cpp_header_environment& env, const std::string& qualified, const language_pack& language) {
        auto [slot, added] = env.locations.try_emplace(qualified);
        auto& symbols = slot->second;
        if (!added || !env.editor || env.index.direct_headers.empty()) return symbols;
        const auto split = qualified.rfind("::");
        const auto name = split == qualified.npos ? qualified : qualified.substr(split + 2);
        // Clang's filter matches substrings. A qualified suffix works even
        // when an STL implementation inserts an inline namespace.
        const auto filter = qualified.starts_with("std::") ? "::" + name : qualified;
        try {
            query(env.command, filter, *env.index.direct_headers.begin(), env.includes, language, [&](const json::object& root) {
                if (field(root, "name") == name) read_location(symbols, root, qualified);
            });
        } catch (const std::runtime_error&) {
            // A name filter can match an entire SDK. The optional navigation
            // metadata must not prevent the typed query from succeeding.
        }
        return symbols;
    }

    void read_declarations(cpp_header_environment& env, const std::string& names, const language_pack& language) {
        auto& api = env.declarations;
        auto& index = env.index;
        const auto& command = env.command;
        const auto& includes = env.includes;
        if (env.editor) {
            for (auto& record : api.classes) {
                const auto& symbols = locate(env, record.qualified, language);
                if (!symbols.declaration.path.empty()) {
                    record.origin = symbols.declaration;
                    record.origin.spelling += "<T>";
                }
                for (auto& op : record.operations) op.origin = symbols.origin(op.name, op.parameters.size());
            }
        }
        const auto& first = *index.direct_headers.begin();
        auto files = dependencies(run_clang(command, clang_query::dependencies, first, language, includes));
#ifdef __APPLE__
        // Apple Clang lists its SDK manifest in both -MM and -H, even
        // for an empty translation unit. Confirm the driver's own path
        // before excluding it from the set of user-provided headers.
        if (files.size() == 1 && files.begin()->ends_with(".sdk/SDKSettings.json")) {
            const auto implicit = dependencies(run_clang(command, clang_query::dependencies, first, language, "\n"));
            if (implicit == files) files.clear();
        }
#endif
        env.system_headers_only = files.empty();
        if (files.empty()) return;
        index.dependencies.insert(files.begin(), files.end());
        // Small user headers retain full completion, parameter names and exact
        // locations. Larger headers are handled by the expression resolver.
        const bool small = names.size() <= 16000;
        if (!small && files.size() > 24) return;
        const auto roots = small ? std::set<std::string>{""} : filters(files, names);
        if (roots.size() > 12) return;
        for (const auto& root : roots) {
            if (!root.empty() && root.size() < 3) continue;
            try {
                query(command, root, first, includes, language, [&](const json::object& node) {
                    if (root.empty() || field(node, "name") == root) read_node(env, node, files, {}, {});
                });
            } catch (const std::runtime_error&) {
                // Use the name index and typed queries when a full dump is
                // unavailable or too large for this declaration.
                continue;
            }
        }
    }
} // namespace mamba::cpp
