#include "cpp.h"
#include "project.h"
#include <code_analysis/standard_library.h>
#include <messages.h>

#include <algorithm>
#include <stdexcept>

namespace mamba::cpp {
    namespace {
        std::string space_of(const std::string& name) {
            const auto dot = name.rfind('.');
            return dot == name.npos ? "" : name.substr(0, dot);
        }

        std::string cpp_name(std::string name) {
            for (auto pos = name.find('.'); pos != name.npos; pos = name.find('.', pos + 2))
                name.replace(pos, 1, "::");
            return name;
        }

        std::string in_namespace(const std::string& name, const std::string& text) {
            const auto space = space_of(name);
            if (space.empty()) return text + "\n";
            return "namespace " + cpp_name(space) + " { " + text + " }\n";
        }

        std::string cpp_type(const std::string& name) {
            if (name == "int64") return "__INT64_TYPE__";
            if (name == "uint64") return "__UINT64_TYPE__";
            if (name == "uint32") return "__UINT32_TYPE__";
            if (name == "int" || name == "bool" || name == "float" || name == "double" || name == "void") return name;
            return "::" + cpp_name(name);
        }

        std::string scalar(type_symbol type) {
            if (type == type_symbol::void_type) return "void";
            if (type == type_symbol::integer) return "int";
            if (type == type_symbol::single) return "float";
            if (type == type_symbol::real) return "double";
            if (type == type_symbol::boolean) return "bool";
            if (type == integer_type(32, true)) return "uint32";
            if (type == integer_type(64)) return "int64";
            if (type == integer_type(64, true)) return "uint64";
            return {};
        }

        void append(std::string& list, const std::string& value) {
            if (!list.empty()) list += ", ";
            list += value;
        }

        // Both front ends keep their own aggregate calling convention. The
        // shared symbol takes scalar inputs and one output pointer per field.
        struct bridge {
            std::string cpp_signature, cpp_body;
            std::string jvav_signature, jvav_body;
            std::string cpp_abi, jvav_abi;
        };

        enum class direction { to_cpp, to_jvav };

        bridge adapt(const function& fn, const records& types, const std::string& symbol, direction target) {
            const bool to_cpp = target == direction::to_cpp;
            const std::string name(short_name(fn.name));
            std::string cpp_params, jvav_params, cpp_abi, jvav_abi, inputs, args;
            auto parameter = [&](const std::string& key, const std::string& type, bool output) {
                append(cpp_abi, cpp_type(type) + (output ? "* " : " ") + key);
                append(jvav_abi, key + ": " + type + (output ? "*" : ""));
            };
            for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
                const auto key = "arg" + std::to_string(i);
                const auto& type = fn.parameters[i];
                append(cpp_params, cpp_type(type) + " " + key);
                append(jvav_params, key + ": " + type);
                if (!types.contains(type)) {
                    parameter(key, type, false);
                    append(inputs, key);
                    append(args, key);
                    continue;
                }
                std::string members;
                for (const auto& field : types.at(type)) {
                    const auto part = key + "_" + field.name;
                    parameter(part, field.type, false);
                    append(inputs, key + "." + field.name);
                    append(members, part);
                }
                append(args, to_cpp ? cpp_type(type) + "{" + members + "}" : type + "(" + members + ")");
            }

            std::string caller, callee;
            const auto call = (to_cpp ? "::" + cpp_name(fn.name) : fn.name) + "(" + args + ")";
            const bool aggregate = types.contains(fn.result);
            if (aggregate) {
                std::string members;
                callee = (to_cpp ? "auto result = " : "val result = ") + call + (to_cpp ? ";\n" : "\n");
                for (const auto& field : types.at(fn.result)) {
                    const auto part = "out_" + field.name;
                    // Jvav bool is a value type without a raw pointer type.
                    const bool flag = field.type == "bool";
                    const auto storage = flag ? std::string("int") : field.type;
                    parameter(part, storage, true);
                    append(inputs, "&" + part);
                    append(members, flag ? part + " != 0" : part);
                    const auto zero = storage == "double" ? "0.0" : storage == "float" ? "0.0f" : "0";
                    caller += to_cpp ? "var " + part + ": " + storage + " = " + zero + "\n"
                                     : cpp_type(storage) + " " + part + "{};\n";
                    if (flag && !to_cpp)
                        callee += "if (result." + field.name + ") { *" + part + " = 1 } else { *" + part + " = 0 }\n";
                    else
                        callee += "*" + part + " = result." + field.name + (to_cpp ? ";\n" : "\n");
                }
                caller += symbol + "(" + inputs + ")" + (to_cpp ? "\n" : ";\n");
                caller += to_cpp ? "return " + fn.result + "(" + members + ")\n" : "return {" + members + "};\n";
            } else {
                const std::string prefix = fn.result == "void" ? "" : "return ";
                caller = prefix + symbol + "(" + inputs + ")" + (to_cpp ? "\n" : ";\n");
                callee = prefix + call + (to_cpp ? ";\n" : "\n");
            }

            const auto result = aggregate ? std::string("void") : fn.result;
            bridge code;
            code.cpp_signature = cpp_type(fn.result) + " " + name + "(" + cpp_params + ") noexcept";
            code.jvav_signature = "noexcept fun " + name + "(" + jvav_params + "): " + fn.result;
            code.cpp_abi = "extern \"C\" " + cpp_type(result) + " " + symbol + "(" + cpp_abi + ") noexcept";
            code.jvav_abi = "fun " + symbol + "(" + jvav_abi + "): " + result;
            code.cpp_body = " {\n" + (to_cpp ? callee : caller) + "}\n";
            code.jvav_body = " {\n" + (to_cpp ? caller : callee) + "}\n";
            if (aggregate) code.jvav_body = " { unsafe " + code.jvav_body + "}\n";
            return code;
        }

        struct text_import {
            const function& fn;
            std::string space, symbol;
        };

        // A temporary string may allocate during constant evaluation. Copy its
        // bytes before destruction and mark the end independently of NULs.
        std::string text_storage(const function& fn) {
            const auto call = "::" + cpp_name(fn.name) + "()";
            return "[]() consteval {\n"
                "    constexpr auto n = " + call + ".size();\n"
                "    struct storage { char data[n + 1]; };\n"
                "    storage result{};\n"
                "    auto text = " + call + ";\n"
                "    for (__SIZE_TYPE__ i = 0; i < n; ++i) result.data[i] = text[i];\n"
                "    result.data[n] = 1;\n"
                "    return result;\n"
                "}();\n";
        }

        std::string text_section(const function& fn, std::size_t i) {
            const auto name = "jvtxt" + std::to_string(i);
            return "#ifdef __APPLE__\n"
                "__attribute__((used, section(\"__DATA," + name + "\")))\n"
                "#else\n"
                "__attribute__((used, section(\"" + name + "\")))\n"
                "#endif\n"
                "static constexpr auto jvav_" + name + " = " + text_storage(fn);
        }

        void import_text(const text_import& item, std::string_view value, translation_unit& unit, std::string& file) {
            const auto& [fn, space, symbol] = item;
            const auto name = std::string(short_name(fn.name));
            if (value.find_first_of("\r\n") == value.npos) {
                file += "constexpr noexcept fun " + name + "(): string = \"";
                for (const char c : value) {
                    if (c == '"' || c == '\\') file += '\\';
                    file += c;
                }
                file += "\"\n";
                return;
            }
            // Physical line breaks cannot be spelled in a Jvav string literal.
            // Retain the length-based runtime interface for such strings.
            unit.definitions +=
                "extern \"C\" const char* " + symbol + "(__SIZE_TYPE__* length) noexcept {\n"
                "    static constexpr auto bytes = " + text_storage(fn) +
                "    *length = sizeof(bytes.data) - 1;\n"
                "    return bytes.data;\n"
                "}\n";
            file +=
                "extern \"C\" fun " + symbol + "(length: usize*): view char8*\n"
                "noexcept fun " + name + "(): string {\n"
                "    unsafe {\n"
                "        var length: usize = 0\n"
                "        val data = " + symbol + "(&length)\n"
                "        return string(string_view(data, length))\n"
                "    }\n"
                "}\n";
        }

        bool visible(const function& fn, const translation_unit& unit) {
            auto known = [&](const std::string& type) {
                return lookup_type(type) != type_symbol::error || unit.records.contains(type);
            };
            return known(fn.result) && std::ranges::all_of(fn.parameters, known);
        }

        std::optional<function> export_function(const compilation_context& compilation, symbol_id id,
            const records& types) {
            const auto& symbol = compilation[id];
            const auto& decl = compilation.function_syntax(id);
            const auto& signature = std::get<function_symbol>(symbol.value);
            if (symbol.name == "main" || symbol.scalar || decl.external() || decl.contracts.file_private ||
                decl.owner.length || decl.extension || decl.unsafe_call || decl.is_lambda || decl.template_origin ||
                !decl.patterns.empty() || decl.has_constant_parameters() || decl.evaluation == evaluation_policy::immediate ||
                !signature.is_noexcept() || decl.contracts.constrains_inputs() || !cpp_identifier_path(symbol.name)) return {};
            auto translate = [&](type_symbol type) {
                if (!is_struct_type(type)) return scalar(type);
                const auto& name = compilation.declarations.native_definition(type).name;
                return types.contains(name) ? name : std::string{};
            };
            function fn{ symbol.name, translate(signature.return_type) };
            if (fn.result.empty()) return {};
            for (const auto argument : signature.parameters) {
                const auto& value = compilation[argument];
                const auto& parameter = std::get<parameter_symbol>(value.value);
                const auto type = translate(parameter.type);
                if (type.empty() || value.scalar || parameter.borrow != borrow_kind::none || parameter.inline_block) return {};
                fn.parameters.push_back(type);
            }
            return fn;
        }

        void declare_callback(translation_unit& unit, const function& fn, const bridge& code,
            const std::set<std::string>& jvav_records) {
            // The user's record definitions may occur anywhere in this
            // translation unit. Defer inline bodies until they are complete.
            auto forward = [&](const std::string& type) {
                if (unit.records.contains(type) && !jvav_records.contains(type) && unit.forwarded.insert(type).second)
                    unit.declarations += in_namespace(type, "struct " + std::string(short_name(type)) + ";");
            };
            forward(fn.result);
            for (const auto& type : fn.parameters) forward(type);
            unit.declarations += in_namespace(fn.name, code.cpp_signature + ";");
        }
    }

    std::vector<source> project::imports(std::span<const std::string_view> sources) {
        user_files = sources.size();
        // Publish simple Jvav types before Clang reads any C++ signatures.
        const auto syntax = parse_sources(sources, {}, language);
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (syntax[i].has_errors()) continue;
            const auto& tree = syntax[i].tree;
            std::string space;
            for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto& value = tree[node].value;
                if (const auto* directive = std::get_if<namespace_directive>(&value); directive && !directive->is_import)
                    space = path_name(directive->name.text(sources[i]));
                const auto* record = std::get_if<native_type_declaration>(&value);
                if (!record || record->is_class || record->is_union || !record->patterns.empty() ||
                    !record->fields || record->fields->empty()) continue;
                const auto name = qualify(space, record->name.text(sources[i]));
                if (!cpp_identifier_path(name)) continue;
                std::vector<field> fields;
                std::string definition = "struct " + std::string(short_name(name)) + " { ";
                for (const auto& item : *record->fields) {
                    const std::string key(item.name.text(sources[i]));
                    const auto type = scalar(lookup_type(path_name(item.type.text(sources[i]))));
                    if (type.empty() || type == "void" || !cpp_identifier_path(key)) break;
                    fields.push_back({ key, type });
                    definition += cpp_type(type) + " " + key + "; ";
                }
                if (fields.size() != record->fields->size()) continue;
                header += in_namespace(name, definition + "};");
                types.emplace(name, std::move(fields));
                jvav_records.insert(name);
            }
        }

        write_header();
        auto scan = command;
        scan.insert(scan.end(), { "-include", (directory / "jvav.h").string() });
        std::set<std::string> published;
        std::map<std::string, std::string> files;
        std::map<translation_unit*, std::vector<text_import>> texts;
        for (auto& unit : units) {
            read_declarations(cpp_module_source(unit.path) ? command : scan, unit, types, language);
            for (const auto& fn : unit.functions) {
                if (!visible(fn, unit)) continue;
                // A named Jvav namespace cannot import the empty namespace.
                auto global_record = [&](const std::string& type) { return types.contains(type) && !type.contains('.'); };
                if (fn.name.contains('.') && (global_record(fn.result) || std::ranges::any_of(fn.parameters, global_record))) continue;
                auto space = space_of(fn.name);
                if (space.empty()) space = unit.module_name;
                const auto imported = qualify(space, std::string(short_name(fn.name)));
                if (!published.insert(imported).second) throw std::invalid_argument(language(msg::cpp_conflict, imported));
                const auto symbol = "jvav_cpp_import_" + std::to_string(published.size());
                if (fn.result == "string") {
                    texts[&unit].push_back({ fn, space, symbol });
                    files.try_emplace(space);
                    continue;
                }
                const auto code = adapt(fn, types, symbol, direction::to_cpp);
                unit.definitions += code.cpp_abi + code.cpp_body;
                files[space] += "extern \"C\" " + code.jvav_abi + "\n" + code.jvav_signature + code.jvav_body;
            }
        }
        for (const auto& [name, fields] : types) {
            if (jvav_records.contains(name)) continue;
            auto& file = files[space_of(name)];
            file += "struct " + std::string(short_name(name)) + " {\n";
            for (const auto& item : fields) file += "var " + item.name + ": " + item.type + "\n";
            file += "}\n";
        }
        if (!texts.empty()) {
            // Resolve callback signatures before compiling C++ bodies. This
            // preliminary binding is discarded before publishing any values.
            auto declarations = files;
            for (const auto& [unit, items] : texts) {
                for (const auto& item : items)
                    declarations[item.space] += "noexcept fun " + std::string(short_name(item.fn.name)) + "(): string = \"\"\n";
            }
            std::vector<std::string_view> inputs(sources.begin(), sources.end());
            for (auto& [space, text] : declarations) {
                if (!space.empty()) text.insert(0, "namespace " + space + "\n");
                inputs.push_back(text);
            }
            const auto target = windows_x64 ? source_target::windows : native_source_target();
            for (const auto& file : standard_library_for(inputs, {}, target)) inputs.push_back(file.text);
            const auto preliminary = analyze_sources(inputs, {}, language);
            for (const auto& [unit, items] : texts) {
                auto probe = *unit;
                probe.definitions.clear();
                for (const auto& [name, id] : preliminary.functions) {
                    if (id.file_index >= user_files) continue;
                    const auto fn = export_function(preliminary, id, types);
                    if (!fn || !visible(*fn, probe)) continue;
                    declare_callback(probe, *fn, adapt(*fn, types, {}, direction::to_jvav), jvav_records);
                }
                for (std::size_t i = 0; i < items.size(); ++i)
                    probe.definitions += text_section(items[i].fn, i);
                const auto values = constant_texts(probe, items.size());
                for (std::size_t i = 0; i < items.size(); ++i)
                    import_text(items[i], values[i], *unit, files[items[i].space]);
            }
        }
        std::vector<source> result;
        for (auto& [space, text] : files) {
            if (!space.empty()) text.insert(0, "namespace " + space + "\n");
            result.push_back({ "<C++ " + space + ">", std::move(text) });
        }
        return result;
    }

    std::vector<source> project::exports(const compilation_context& compilation) {
        std::string wrappers;
        std::size_t number = 0;
        const bool has_main = compilation.find_function("main").has_value() ||
            std::ranges::any_of(units, &translation_unit::has_main);
        std::string entry;
        for (const auto& [name, id] : compilation.functions) {
            if (id.file_index >= user_files) continue;
            const auto fn = export_function(compilation, id, types);
            if (!fn) continue;
            if (!has_main && name.ends_with(".main") && fn->parameters.empty() &&
                (fn->result == "int" || fn->result == "void")) {
                if (!entry.empty()) throw std::invalid_argument(language(msg::cpp_main));
                entry = "noexcept fun main(): int {\n";
                entry += fn->result == "int" ? "return " + name + "()\n" : name + "()\nreturn 0\n";
                entry += "}\n";
                continue;
            }
            const auto symbol = "jvav_cpp_export_" + std::to_string(++number);
            const auto code = adapt(*fn, types, symbol, direction::to_jvav);
            bool used = false;
            for (auto& unit : units) {
                if (!visible(*fn, unit)) continue;
                declare_callback(unit, *fn, code, jvav_records);
                unit.definitions += code.cpp_abi + ";\n" + in_namespace(name, "inline " + code.cpp_signature + code.cpp_body);
                used = true;
            }
            if (used) {
                if (types.contains(fn->result)) wrappers += "unsafe ";
                wrappers += "noexcept " + code.jvav_abi + code.jvav_body;
            }
        }
        wrappers += entry;
        if (wrappers.empty()) return {};
        return { { "<Jvav exports>", std::move(wrappers) } };
    }
}
