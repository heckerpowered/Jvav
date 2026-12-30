#include "c_headers.h"
#include "clang_tools.h"
#include "clang_ast.h"

#include <code_analysis/binding/types.h>
#include <code_analysis/lexer/lexer.h>
#include <messages.h>

#include <boost/json.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iomanip>
#include <optional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace mamba {
    namespace fs = std::filesystem;
    namespace json = boost::json;

    std::vector<std::string> c_headers(std::span<const std::string> paths, std::span<const std::string_view> sources,
                                     const language_pack& language) {
        using enum token_kind;
        std::vector<std::string> result;
        for (std::size_t file = 0; file < sources.size(); ++file) {
            const auto source = sources[file];
            if (!source.contains("import")) continue;
            const auto tokens = lex_directives(source);
            const auto text = [&](std::size_t i) { return source.substr(tokens.starts[i], tokens.lengths[i]); };
            for (std::size_t i = 0; i + 2 < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i] != import_keyword || tokens.kinds[i + 1] != identifier ||
                    text(i + 1) != "C" || tokens.kinds[i + 2] != string_literal) continue;
                const auto literal = text(i + 2);
                if (!literal.starts_with('"') || literal.size() <= 2 || literal.contains('\\') || literal.contains('\0'))
                    throw std::invalid_argument(paths[file] + ": " + language(msg::c_header_path));
                const auto name = literal.substr(1, literal.size() - 2);
                const auto local = fs::absolute(paths[file]).parent_path() / fs::path(name);
                const auto path = fs::is_regular_file(local) || name.starts_with('.') || fs::path(name).is_absolute()
                    ? local.generic_string() : std::string(name);
                if (!std::ranges::contains(result, path)) result.push_back(path);
            }
        }
        return result;
    }

    namespace {
        using namespace clang_ast;

        std::string_view trim(std::string_view s) {
            while (s.starts_with(' ')) s.remove_prefix(1);
            while (s.ends_with(' ')) s.remove_suffix(1);
            return s;
        }

        // Only expose literal object macros. Never splice preprocessor output
        // or an unevaluated C expression into the generated source.
        std::optional<std::int32_t> integer(std::string_view s) {
            s = trim(s);
            while (s.starts_with('(') && s.ends_with(')')) s = trim(s.substr(1, s.size() - 2));
            const bool negative = s.starts_with('-');
            if (negative) s.remove_prefix(1);
            int base = 10;
            if (s.starts_with("0x") || s.starts_with("0X")) {
                s.remove_prefix(2);
                base = 16;
            } else if (s.starts_with('0')) base = 8;
            std::int64_t value = 0;
            const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value, base);
            if (error != std::errc{} || end != s.data() + s.size() || value < 0) return {};
            if (negative) value = -value;
            if (value < INT32_MIN || value > INT32_MAX) return {};
            return static_cast<std::int32_t>(value);
        }

        // Clang can print restrict on the public declaration and omit it
        // on a builtin redeclaration. Each accepted spelling has the same ABI.
        struct system_prototype {
            std::string_view name, type;
            c_call_check check;
        };

        constexpr system_prototype checked_prototypes[] = {
            {"printf", "int (const char *, ...)", c_call_check::printf_format},
            {"printf", "int (const char *restrict, ...)", c_call_check::printf_format},
            {"puts", "int (const char *)", c_call_check::string},
            {"strlen", "unsigned long (const char *)", c_call_check::string},
            {"strlen", "unsigned int (const char *)", c_call_check::string},
            {"strlen", "size_t (const char *)", c_call_check::string},
            {"strcmp", "int (const char *, const char *)", c_call_check::string_pair},
            {"mach_timebase_info", "kern_return_t (mach_timebase_info_t)", c_call_check::output},
            {"clock_gettime", "int (clockid_t, struct timespec *)", c_call_check::clock_output},
            {"clock_getres", "int (clockid_t, struct timespec *)", c_call_check::clock_output},
            {"time", "time_t (time_t *)", c_call_check::time_output},
            {"gettimeofday", "int (struct timeval *restrict, void *restrict)", c_call_check::time_of_day},
            {"gettimeofday", "int (struct timeval *, void *)", c_call_check::time_of_day},
            {"read", "ssize_t (int, void *, size_t)", c_call_check::read_bytes},
            {"write", "ssize_t (int, const void *, size_t)", c_call_check::write_bytes},
        };

        struct imported_function {
            std::string declaration;
            std::optional<c_call_check> check;
        };

        class declarations {
            const language_pack& language;
            std::set<std::string_view> used;
            std::map<std::string_view, std::string_view> aliases;
            std::map<std::string_view, const json::object*> records;
            std::map<std::string_view, std::string> renamed_tags;
            std::map<std::string_view, imported_function> functions;
            std::set<std::string, std::less<>> system_headers;
            std::map<std::string, std::int32_t> constants;
            std::map<std::string, std::string> constant_aliases;
            std::set<std::string_view> active, defined;
            bool editor;
            bool apple_target = false;
            c_header_index index;
            std::string source = "namespace C\n";
            std::map<std::string, c_origin, std::less<>> origins;
            std::map<const json::object*, c_origin> positions;

            void remember(const json::object& node, std::string& file) {
                // Clang elides repeated filenames, including across siblings.
                const auto* loc = node.if_contains("loc");
                if (loc && loc->is_object()) {
                    if (const auto* expansion = loc->as_object().if_contains("expansionLoc")) loc = expansion;
                    const auto& point = loc->as_object();
                    if (auto path = field(point, "file"); !path.empty()) file = path;
                    if (const auto* byte = point.if_contains("offset"); byte && !file.empty() && !file.starts_with('<') &&
                        (editor || field(node, "kind") == "FunctionDecl" || field(node, "name") == "clockid_t"))
                        positions[&node] = {file, std::string(spelling(node)), byte->to_number<std::size_t>()};
                }
                for (const auto& child : children(node)) remember(child.as_object(), file);
            }

            bool system_declaration(const json::object& node) const {
                const auto where = positions.find(&node);
                return where != positions.end() && system_headers.contains(where->second.path);
            }

            void mark(std::string_view name, std::size_t offset) {
                if (auto found = origins.find(name); found != origins.end()) index.origins.emplace(offset, found->second);
            }

            bool wanted(std::string_view name) const {
                return used.contains(name) || (editor && !name.starts_with('_') && identifier(name));
            }

            bool incomplete(std::string_view name) const {
                const auto found = records.find(name);
                return found != records.end() && !found->second->contains("completeDefinition");
            }

            // C tags have their own namespace. Choose the Jvav spelling before
            // converting any prototype, including ones preceding the definition.
            void name_records(const std::vector<const json::object*>& prototypes) {
                std::set<std::string_view> ordinary;
                for (const auto* node : prototypes) ordinary.insert(field(*node, "name"));
                for (const auto& [name, value] : constants) ordinary.insert(name);
                for (const auto& [name, type] : aliases) {
                    if (!type.starts_with("struct ") || type.substr(7) != name) ordinary.insert(name);
                }
                // Prefer a typedef for the record itself. A pointer typedef
                // (e.g. mach_timebase_info_t) cannot name the value type.
                for (const auto& [name, type] : aliases) {
                    if (!type.starts_with("struct ")) continue;
                    const auto tag = type.substr(7);
                    if (ordinary.contains(tag) && records.contains(tag) && !records.contains(name) && identifier(name))
                        renamed_tags.try_emplace(tag, name);
                }
                for (const auto& [tag, node] : records) {
                    if (!ordinary.contains(tag) || renamed_tags.contains(tag)) continue;
                    auto& name = renamed_tags[tag];
                    name = "struct_" + std::string(tag);
                    while (ordinary.contains(name) || records.contains(name)) name += '_';
                    ordinary.insert(name);
                }
            }

            std::string_view record_name(std::string_view tag) const {
                const auto it = renamed_tags.find(tag);
                return it == renamed_tags.end() ? tag : std::string_view(it->second);
            }

            bool record(std::string_view tag) {
                const auto name = record_name(tag);
                if (defined.contains(name)) return true;
                const auto where = records.find(tag);
                if (where == records.end() || !identifier(name)) return false;
                const auto& node = *where->second;
                // Bind the final name, leaving a chosen typedef's own location
                // intact and the original tag free for an ordinary identifier.
                if (editor && !origins.contains(name) && positions.contains(&node)) {
                    auto& origin = origins[std::string(name)] = positions.at(&node);
                    if (name != tag) {
                        origin.identifier = tag;
                        origin.spelling = "struct " + std::string(tag);
                    }
                }
                if (!node.contains("completeDefinition")) {
                    mark(name, source.size() + 7);
                    source += "struct " + std::string(name) + "\n";
                    defined.insert(name);
                    return true;
                }
                if (!active.insert(name).second) return false;
                std::string body;
                std::map<std::size_t, c_origin> fields;
                bool valid = true;
                for (const auto& item : children(node)) {
                    const auto& member = item.as_object();
                    const auto kind = field(member, "kind");
                    if (kind == "FullComment") continue;
                    const auto key = field(member, "name");
                    if (kind != "FieldDecl" || member.contains("isBitfield") || !identifier(key)) {
                        valid = false;
                        break;
                    }
                    const auto field_type = spelling(member);
                    const auto type = field_type.ends_with(']') ? array_type(field_type) : convert(field_type);
                    if (type.empty() || field_type.starts_with("const ")) {
                        valid = false;
                        break;
                    }
                    if (editor && positions.contains(&member)) fields.emplace(body.size() + 8, positions.at(&member));
                    body += "    var " + std::string(key) + ": " + type + "\n";
                }
                active.erase(name);
                if (!valid || body.empty()) return false;
                mark(name, source.size() + 7);
                source += "struct " + std::string(name) + " {\n";
                for (auto& [at, place] : fields) index.origins.emplace(source.size() + at, std::move(place));
                source += body + "}\n";
                defined.insert(name);
                return true;
            }

            std::string array_type(std::string_view type) {
                const auto bracket = type.find('[');
                if (bracket == type.npos) return {};
                const auto length = integer(type.substr(bracket + 1, type.size() - bracket - 2));
                if (!length || *length <= 0) return {};
                const auto element = convert(type.substr(0, bracket));
                if (element.empty() || element.ends_with('*')) return {};
                return element + "[" + std::to_string(*length) + "]";
            }

            std::string base_type(std::string_view type) {
                if (type == "void" || type == "float" || type == "double" || type == "char" || type == "int") return std::string(type);
                if (type == "_Bool" || type == "bool") return "bool";
                if (type == "unsigned char") return "uint8";
                if (type == "signed char") return "int8";
                if (type == "short") return "int16";
                if (type == "unsigned short") return "uint16";
                if (type == "unsigned int") return "uint32";
                if (type == "long") return index.calls.long_width == 64 ? "int64" : "int";
                if (type == "unsigned long") return index.calls.long_width == 64 ? "uint64" : "uint32";
                if (type == "long long") return "int64";
                if (type == "unsigned long long") return "uint64";
                if (type.starts_with("struct ")) {
                    const auto tag = type.substr(7);
                    return record(tag) ? std::string(record_name(tag)) : "";
                }
                return {};
            }

            // Resolve aliases from the outermost pointer inwards. Each const
            // qualifies the object reached through the preceding pointer.
            std::string convert(std::string_view type, bool alias = false) {
                std::array<bool, max_pointer_depth> views{};
                unsigned pointers = 0;
                for (unsigned depth = 0; depth <= 32; ++depth) {
                    type = trim(type);
                    if (type.ends_with("*restrict")) type = trim(type.substr(0, type.size() - 8));
                    if (type.ends_with("*const")) {
                        if (pointers) views[pointers - 1] = true;
                        type.remove_suffix(5);
                    }
                    if (type.ends_with('*')) {
                        if (pointers == views.size()) return {};
                        ++pointers;
                        type.remove_suffix(1);
                        continue;
                    }
                    if (type.starts_with("const ")) {
                        if (pointers) views[pointers - 1] = true;
                        type.remove_prefix(6);
                        continue;
                    }
                    if (const auto it = aliases.find(type); it != aliases.end()) {
                        type = it->second;
                        continue;
                    }
                    // A typedef can name an incomplete tag, but C cannot pass it by value.
                    if (!pointers && !alias && type.starts_with("struct ") && incomplete(type.substr(7))) return {};
                    auto result = base_type(type);
                    if (result.empty()) return {};
                    while (pointers) {
                        if (views[--pointers]) {
                            if (result.ends_with('*')) result += " view";
                            else result.insert(0, "view ");
                        }
                        result += '*';
                    }
                    return result;
                }
                return {};
            }

            // Clang prints a C callback parameter as R (* [nullability])(A, B).
            // Accept only prototypes whose components have a native callback ABI.
            std::string callback_type(std::string_view type) {
                for (unsigned depth = 0; depth < 32; ++depth) {
                    const auto alias = aliases.find(type);
                    if (alias == aliases.end()) break;
                    type = alias->second;
                }
                const auto open = type.find("(*");
                const auto close = type.find(")(");
                if (open == type.npos || close == type.npos || close < open + 2 || !type.ends_with(')')) return {};
                const auto qualifier = trim(type.substr(open + 2, close - open - 2));
                if (!qualifier.empty() && qualifier != "_Nonnull" && qualifier != "_Nullable" && qualifier != "_Null_unspecified") return {};
                auto component = [&](std::string_view part) {
                    auto value = convert(part);
                    if (!value.ends_with('*') && value != "void" && lookup_type(value) == type_symbol::error) return std::string{};
                    return value;
                };
                const auto result = component(type.substr(0, open));
                auto list = trim(type.substr(close + 2, type.size() - close - 3));
                if (list.empty() || result.empty()) return {};
                std::string parameters;
                if (list != "void") {
                    while (!list.empty()) {
                        const auto comma = list.find(',');
                        auto input = component(list.substr(0, comma));
                        if (input.empty() || input == "void") return {};
                        if (!parameters.empty()) parameters += ", ";
                        parameters += input;
                        if (comma == list.npos) break;
                        list.remove_prefix(comma + 1);
                    }
                }
                return "extern \"C\" (" + parameters + ") -> " + result;
            }

            static bool external_prototype(const json::object& node) {
                const auto name = field(node, "name");
                if (node.contains("isImplicit") || node.contains("inline") ||
                    field(node, "storageClass") == "static" || name == "main") return false;
                const auto symbol = field(node, "mangledName");
                if (!symbol.empty() && symbol != name && symbol != "_" + std::string(name)) return false;
                const auto signature = spelling(node);
                return signature.contains('(') && signature.ends_with(')') && !signature.ends_with("()");
            }

            void function(const json::object& node) {
                const auto name = field(node, "name");
                if (!wanted(name)) return;
                const auto signature = spelling(node);
                const auto open = signature.find('(');
                const auto result = convert(signature.substr(0, open));
                if (result.empty()) return;
                std::string arguments;
                unsigned index = 0;
                for (const auto& item : children(node)) {
                    const auto& argument = item.as_object();
                    if (field(argument, "kind") != "ParmVarDecl") continue;
                    auto type = convert(spelling(argument));
                    if (type.empty()) type = callback_type(spelling(argument));
                    if (type.empty()) return;
                    if (index) arguments += ", ";
                    arguments += "arg" + std::to_string(index++) + ": " + type;
                }
                if (node.contains("variadic")) {
                    if (!index) return;
                    arguments += ", ...";
                }
                const auto declaration = "    fun " + std::string(name) + "(" + arguments + "): " + result + "\n";
                if (editor && positions.contains(&node)) {
                    auto& origin = origins[std::string(name)] = positions.at(&node);
                    origin.spelling.insert(open, std::string(name));
                }
                std::optional<c_call_check> check;
                if (system_declaration(node)) {
                    for (const auto& prototype : checked_prototypes)
                        if (prototype.name == name && prototype.type == signature) check = prototype.check;
                }
                const auto [it, added] = functions.try_emplace(name, imported_function{declaration, check});
                if (!added && it->second.declaration != declaration) throw std::runtime_error(language(msg::c_header_conflict, name));
                // A local redeclaration cannot inherit a system header's guarantee.
                if (!added && it->second.check != check) it->second.check.reset();
            }

            void enumeration(const json::object& node) {
                std::optional<std::int32_t> value = 0;
                for (const auto& item : children(node)) {
                    const auto& member = item.as_object();
                    if (field(member, "kind") != "EnumConstantDecl") continue;
                    if (!children(member).empty())
                        value = integer(field(children(member).front().as_object(), "value"));
                    if (!value) continue;
                    const auto name = field(member, "name");
                    constants.emplace(name, *value);
                    if (editor && positions.contains(&member)) origins[std::string(name)] = positions.at(&member);
                    if (*value == INT32_MAX) value.reset();
                    else ++*value;
                }
            }

        public:
            declarations(std::span<const std::string_view> sources, const language_pack& language) : language(language), editor(sources.empty()) {
                // System headers can declare thousands of names, including
                // keywords. Only materialize names the program can refer to.
                for (auto source : sources) {
                    std::visit([&](const auto& tokens) {
                        for (std::size_t i = 0; i < tokens.kinds.size(); ++i)
                            if (tokens.kinds[i] == token_kind::identifier)
                                used.insert(source.substr(tokens.starts[i], tokens.lengths[i]));
                    }, lex({0, source}));
                }
            }

            bool needs_locations() const {
                return editor || used.contains("clockid_t") ||
                    std::ranges::any_of(checked_prototypes, [&](const auto& p) { return used.contains(p.name); });
            }

            void macros(const std::string& definitions) {
                std::istringstream input(definitions);
                std::string file;
                std::size_t row = 0;
                for (std::string line; std::getline(input, line); ++row) {
                    if (line.starts_with("# ")) {
                        std::istringstream marker(line.substr(2));
                        // A forced include enters the file from Clang's built-in buffer.
                        // Keep it distinct from nested headers with the same basename.
                        const bool from_driver = file.empty();
                        if (marker >> row >> std::quoted(file)) {
                            if (file.empty() || file.starts_with('<')) {
                                file.clear();
                            } else {
                                if (editor) index.dependencies.insert(file);
                                int flag;
                                bool entering = false;
                                while (marker >> flag) {
                                    if (flag == 1) entering = true;
                                    if (flag == 3 && entering) system_headers.insert(file);
                                }
                                if (editor && from_driver && entering) index.direct_headers.insert(file);
                            }
                            if (row) --row;
                        }
                        continue;
                    }
                    if (line.starts_with("#undef ")) {
                        constants.erase(line.substr(7));
                        constant_aliases.erase(line.substr(7));
                        continue;
                    }
                    if (!line.starts_with("#define ")) continue;
                    const auto space = line.find(' ', 8);
                    if (space == line.npos) continue;
                    const auto name = std::string_view(line).substr(8, space - 8);
                    const auto text = trim(std::string_view(line).substr(space + 1));
                    if (file.empty()) {
                        if (name == "__APPLE__") apple_target = true;
                        const auto width = text == "8" ? 64u : text == "4" ? 32u : 0u;
                        if (name == "__SIZEOF_LONG__" && !index.calls.long_width) index.calls.long_width = width;
                        if (name == "__SIZEOF_SIZE_T__" && !index.calls.size_width) index.calls.size_width = width;
                    }
                    if (editor && file.empty()) continue;
                    if (const auto number = integer(text)) {
                        constants[std::string(name)] = *number;
                    } else if (wanted(name) && identifier(text)) {
                        constant_aliases[std::string(name)] = text;
                    } else continue;
                    if (editor) origins[std::string(name)] = {file, line, 0, row};
                }
            }

            c_header_index generate(const json::object& tree) {
                std::string file;
                if (needs_locations()) remember(tree, file);
                std::map<std::string_view, const json::object*> anonymous;
                std::vector<const json::object*> prototypes;
                for (const auto& item : children(tree)) {
                    const auto& node = item.as_object();
                    const auto kind = field(node, "kind");
                    const auto name = field(node, "name");
                    if (kind == "RecordDecl" && field(node, "tagUsed") == "struct") {
                        if (node.contains("completeDefinition")) {
                            if (name.empty()) anonymous[field(node, "id")] = &node;
                            else records[name] = &node;
                        } else if (!name.empty()) records.try_emplace(name, &node);
                    } else if (kind == "TypedefDecl") {
                        if (editor && wanted(name)) {
                            used.insert(name);
                            if (positions.contains(&node)) origins[std::string(name)] = positions.at(&node);
                        }
                        aliases[name] = spelling(node);
                        // Darwin's SDK uses an anonymous enum compatible with
                        // unsigned int. Never assume this layout for user enums.
                        if (apple_target && name == "clockid_t" && spelling(node) == "enum clockid_t" && system_declaration(node))
                            aliases[name] = "unsigned int";
                        for (const auto& type : children(node)) {
                            const auto* tag = type.as_object().if_contains("ownedTagDecl");
                            if (!tag) continue;
                            const auto found = anonymous.find(field(tag->as_object(), "id"));
                            if (found != anonymous.end()) records[name] = found->second;
                        }
                    } else if (kind == "EnumDecl") enumeration(node);
                    else if (kind == "FunctionDecl" && external_prototype(node)) prototypes.push_back(&node);
                }
                // Some SDK constants (e.g. CLOCK_MONOTONIC) are single-name
                // macros referring to an enumerator declared in the AST.
                for (const auto& [name, target] : constant_aliases) {
                    if (const auto value = constants.find(target); value != constants.end() && !constant_aliases.contains(target))
                        constants.try_emplace(name, value->second);
                }
                name_records(prototypes);
                for (const auto* node : prototypes) function(*node);
                for (const auto& [tag, node] : records)
                    if (wanted(record_name(tag))) record(tag);
                for (const auto name : used) {
                    if (auto it = aliases.find(name); it != aliases.end()) {
                        const auto type = convert(it->second, true);
                        if (!type.empty() && type != name && type != "void" && !defined.contains(name)) {
                            mark(name, source.size() + 6);
                            source += "using " + std::string(name) + " = " + type + "\n";
                        }
                    }
                }
                for (const auto& [name, value] : constants) {
                    if (!wanted(name)) continue;
                    mark(name, source.size() + 14);
                    source += "constexpr val " + name + ": int = " + std::to_string(value) + "\n";
                }
                if (!functions.empty()) {
                    source += "extern \"C\" {\n";
                    for (const auto& [name, function] : functions) {
                        const auto offset = source.size() + 8;
                        mark(name, offset);
                        if (function.check) index.calls.declarations.emplace(offset, *function.check);
                        source += function.declaration;
                    }
                    source += "}\n";
                }
                index.source = std::move(source);
                return std::move(index);
            }
        };
    }

    std::vector<std::string> c_system_include_paths(const language_pack& language) {
        return clang_include_paths({clang_driver(language, false), "-x", "c", "-std=gnu17"}, language);
    }

    c_header_index read_c_headers(std::span<const std::string> includes, std::span<const std::string> flags,
        std::string_view triple, const language_pack& language, std::span<const std::string_view> sources) {
        if (includes.empty()) return {};
        std::vector<std::string> command{clang_driver(language, false), "-x", "c", "-std=gnu17"};
        if (!triple.empty()) command.push_back("--target=" + std::string(triple));
        for (std::size_t i = 0; i < flags.size(); ++i) {
            const auto& option = flags[i];
            if (option.starts_with("-I") || option.starts_with("-D") || option.starts_with("-U"))
                command.push_back(option.size() == 2 ? option + flags[++i] : option);
            else if (option.starts_with("-march=") || option.starts_with("-mcpu=")) command.push_back(option);
        }
        for (const auto& header : includes) {
            if (header.starts_with('@') || header.starts_with('-')) throw std::invalid_argument(language(msg::c_header_path));
            command.insert(command.end(), {"-include", header});
        }

        declarations bindings(sources, language);
        const auto macros = bindings.needs_locations() ? clang_query::macro_locations : clang_query::macros;
        // The editor needs both complete outputs before it can publish the
        // first binding. The queries share only immutable driver arguments.
        // Keep batch compilation sequential and preserve macro errors first.
        // Parse while Clang is writing. The arena must outlive the future
        // even when the macro query fails before the AST is ready.
        json::monotonic_resource arena;
        auto declarations_query = [&] {
            json::parse_options options;
            options.max_depth = 512;
            json::stream_parser parser({}, options);
            parser.reset(&arena);
            boost::system::error_code error;
            stream_c_declarations(command, includes.front(), language, [&](std::string_view chunk) {
                // Drain malformed output so the driver can exit and report
                // its own failure before we diagnose an incomplete dump.
                if (!error) parser.write(chunk, error);
            });
            if (!error) parser.finish(error);
            if (error) throw std::runtime_error(language(msg::c_header_ast, includes.front()));
            return parser.release();
        };
        std::future<json::value> pending;
        if (sources.empty()) pending = std::async(declarations_query);
        bindings.macros(run_clang(command, macros, includes.front(), language));
        const auto tree = pending.valid() ? pending.get() : declarations_query();
        if (!tree.is_object() || field(tree.as_object(), "kind") != "TranslationUnitDecl")
            throw std::runtime_error(language(msg::c_header_ast, includes.front()));
        return bindings.generate(tree.as_object());
    }
} // namespace mamba

