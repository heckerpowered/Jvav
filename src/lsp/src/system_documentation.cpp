#include <analysis.h>
#include <microsoft.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    namespace {
        // Look up prose only. The declaration in the selected sysroot owns the
        // parameter order, types, native entry point and library.
        std::string_view note(std::string_view key, bool chinese) {
            using namespace std::string_view_literals;
            struct entry {
                std::string_view key;
                std::string_view english;
                std::string_view chinese;
            };
            static constexpr entry entries[] = {
#include "system_documentation.inc"
            };
            const auto it = std::ranges::lower_bound(entries, key, {}, &entry::key);
            if (it == std::end(entries) || it->key != key) return {};
            return chinese ? it->chinese : it->english;
        }

        std::string_view platform_name(std::string_view target) {
            if (target == "darwin") return "macOS";
            if (target == "ios") return "iOS";
            if (target == "linux") return "Linux";
            if (target == "android") return "Android";
            if (target == "windows") return "Windows";
            if (target == "uefi") return "UEFI";
            return {};
        }

        std::string ascii_lower(std::string value) {
            for (auto& c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            return value;
        }

        std::string argument_description(const std::string& prefix, const std::string& key, std::string_view name, std::string_view type, bool chinese) {
            const auto suffix = "." + std::string(name);
            auto text = note(key + suffix, chinese);
            if (text.empty()) text = note(prefix + "*" + suffix, chinese);
            if (!text.empty()) return std::string(text);
            if (type.contains("->")) return chinese ? "回调函数。调用约定和参数类型须与声明一致。" : "Callback with the calling convention and parameter types shown in the declaration.";
            if (type.ends_with("**")) return chinese ? "指向指针的地址。内层指针的类型为 `" + std::string(type.substr(0, type.size() - 1)) + "`。" :
                "Address of a `" + std::string(type.substr(0, type.size() - 1)) + "` pointer.";
            if (type.starts_with("view ") && type.ends_with('*'))
                return chinese ? "指向只读数据的指针。" : "Pointer to read-only data.";
            if (type.ends_with('*') && type != "void*") return chinese ? "指向 `" + std::string(type.substr(0, type.size() - 1)) + "` 的指针。" :
                "Pointer to `" + std::string(type.substr(0, type.size() - 1)) + "`.";
            if (type == "void*") return chinese ? "无类型地址。调用方须保证所指对象的布局和生存期满足接口要求。" :
                "Untyped address. The caller supplies storage with the layout and lifetime required by the API.";
            return "`" + std::string(type) + "`";
        }
    }

    std::string analysis::system_documentation(std::variant<template_source, field_name> target, documentation_request request) const {
        const auto* field = std::get_if<field_name>(&target);
        const auto source = field ? field->owner : std::get<template_source>(target);
        const auto& file = files[source.file_index];
        constexpr std::string_view root = "jvav-stdlib:/stdlib/system/";
        std::string_view path = file.uri;
        path = path.starts_with(root) ? path.substr(root.size()) : std::string_view{};
        auto platform = path.substr(0, path.find('/'));
        const auto* view = std::get_if<documentation_view>(&request);
        auto* candidate = std::get_if<std::reference_wrapper<json::object>>(&request);
        const bool completion = candidate || (view && *view == documentation_view::completion);
        const auto& node = definition(source);
        const auto* fn = std::get_if<function_declaration>(&node.value);
        const std::string_view text = *file.text;
        std::string_view name, library, symbol, result;
        const function_type_syntax* callback = nullptr;
        const bool zh = instructions.chinese;
        // Header imports expose the original source URI. Require an SDK
        // installation path so a project's own windows.h cannot opt in by name.
        std::string kit;
        if (file.uri == header_uri || file.uri == cpp_header_uri) {
            source_span id{};
            if (fn) id = fn->name;
            else if (const auto* type = std::get_if<native_type_declaration>(&node.value)) id = type->name;
            else if (const auto* type = std::get_if<enum_declaration>(&node.value)) id = type->name;
            else if (const auto* variable = std::get_if<variable_declaration>(&node.value)) id = variable->name;
            if (id.length) {
                if (const auto* origin = header_at(source.file_index, id)) {
                    auto uri = ascii_lower(origin->uri);
                    if (uri.contains("/windows%20kits/") || uri.contains("/windows kits/") || uri.contains("/microsoft.windows.sdk.cpp/") ||
                        uri.contains("/microsoft.windows.wdk.") || uri.contains("/win32metadata/")) {
                        kit = std::move(uri);
                        path = kit;
                        platform = "windows";
                    }
                }
            }
        }
        const bool kernel = path.starts_with("windows/wdk/") || path.contains("/km/") || path.contains("/wdf/");
        auto display = kernel ? std::string_view("Windows WDK") : platform_name(platform);
        const auto module = path.substr(path.rfind('/') + 1);
        const auto header = module.substr(0, module.rfind('.'));
        static constexpr char microsoft_learn[] = "\n\nMicrosoft Learn";
        microsoft::article page;
        std::string_view deferred_entry;
        std::string deferred_dll;
        if (field) {
            if (display.empty()) return {};
            const auto& record = std::get<native_type_declaration>(node.value);
            const auto& member = field->declaration(record);
            name = member.name.text(text);
            if (platform == "windows") {
                const auto owner = record.name.text(text);
                auto type = microsoft::lookup_system(kernel, "type", header, owner, zh);
                if (auto value = type.field(name); !value.empty() && view)
                    return std::string(value) + type.attribution();
                if (owner.ends_with("Vtbl"))
                    page = microsoft::lookup_system(kernel, "fn", header, std::string(owner.substr(0, owner.size() - 4)) + "." + std::string(name), zh);
            }
            if (!member.type.text(text).contains("->")) return {};
            if (!completion) {
                const auto& types = context.files[source.file_index].syntax.tree.function_types;
                const auto it = std::ranges::find_if(types, [&](const auto& type) { return type.span.offset == member.type.offset; });
                if (it == types.end()) return {};
                callback = &*it;
                result = callback->result.text(text);
            }
        } else {
            if (!fn && platform == "windows" && view) {
                std::string_view category = "type";
                if (const auto* record = std::get_if<native_type_declaration>(&node.value)) name = record->name.text(text);
                else if (const auto* type = std::get_if<enum_declaration>(&node.value)) name = type->name.text(text);
                else if (const auto* variable = std::get_if<variable_declaration>(&node.value)) {
                    category = "constant";
                    name = variable->name.text(text);
                } else return {};
                auto type = microsoft::lookup_system(kernel, category, header, name, zh);
                auto value = category == "constant" ? type.field(name) : type.section("description");
                if (value.empty()) return {};
                std::string result(value);
                if (!completion && !type.section("remarks").empty()) {
                    result += zh ? "\n\n**备注**  " : "\n\n**Remarks**  ";
                    result += type.section("remarks");
                }
                return result + type.attribution();
            }
            if (!fn) return {};
            if (fn->external() && fn->external()->imported) {
                const auto& imported = *fn->external()->imported;
                library = imported.library;
                symbol = imported.symbol;
            } else if (kit.empty()) return {};
            name = fn->name.text(text);
            result = fn->return_type ? fn->return_type->text(text) : "void";
            const auto entry = symbol.empty() ? name : symbol;
            if (platform == "windows") {
                // A single letter can match thousands of imports. Keep a stable
                // catalog key independent of the lifetime of this snapshot.
                if (candidate) deferred_entry = entry;
                else page = microsoft::lookup_system(kernel, "fn", header, entry, zh);
            } else if (display.empty()) {
                // For an explicit extern declaration the export name alone
                // cannot distinguish a system routine from a user's DLL.
                auto dll = ascii_lower(std::string(library));
                if (!dll.ends_with(".dll") && !dll.ends_with(".sys") && !dll.ends_with(".exe") && !dll.ends_with(".drv")) return {};
                if (candidate) {
                    deferred_dll = std::move(dll);
                    deferred_entry = entry;
                } else {
                    page = microsoft::lookup("dll/" + dll + "/" + std::string(entry), zh);
                    if (page.english.empty()) return {};
                }
                display = "Windows";
                platform = "windows";
            }
        }

        const std::string prefix = kernel ? "wdk/" : platform == "windows" ? "windows/" : platform == "uefi" ? "uefi/" : "posix/";
        const auto key = prefix + std::string(name);
        const auto attribution = page.attribution();
        const auto describe = [&](std::string_view label, std::string_view type, std::size_t index, std::size_t count) {
            auto value = page.parameter(label, index, count);
            if (!value.empty()) return value;
            return argument_description(prefix, key, label, type, zh);
        };
        if (const auto* parameter = std::get_if<std::string_view>(&request)) {
            if (!fn) return {};
            for (std::size_t i = 0; i < fn->parameters.size(); ++i) {
                const auto& p = fn->parameters[i];
                if (p.name.text(text) == *parameter) return describe(*parameter, p.type.text(text), i, fn->parameters.size()) + attribution;
            }
            return {};
        }
        std::string docs(page.section("description"));
        if (docs.empty()) docs = note(key, zh);
        if (docs.empty()) {
            const auto topic = note(prefix + "@" + std::string(header), zh);
            if (!topic.empty()) docs = topic;
            else if (field) docs = zh ? "协议或系统表中的回调" : "Protocol or system table callback";
            else docs = zh ? "系统接口" : "System API";
            docs += " · ";
            docs += display;
            if (!library.empty()) docs += " · `" + std::string(library) + "`";
            if (!symbol.empty() && symbol != name) docs += " · `" + std::string(symbol) + "`";
        }
        if (!deferred_entry.empty()) {
            json::object key{{"kernel", kernel}, {"header", header}, {"entry", deferred_entry}, {"zh", zh}, {"fallback", std::move(docs)}};
            if (!deferred_dll.empty()) key["dll"] = std::move(deferred_dll);
            candidate->get()["data"] = json::object{{"microsoft", std::move(key)}};
            return {};
        }
        if (completion) return docs.substr(0, docs.find("\n\n")) + attribution;

        const auto count = callback ? callback->parameters.size() : fn->parameters.size();
        const auto names = callback ? callback_parameter_names(*field) : std::vector<std::string_view>{};
        if (callback && names.size() != count) return docs + attribution;
        const auto* signature = std::get_if<std::reference_wrapper<json::array>>(&request);
        // Dot calls omit the receiver in signature help.
        const auto first = signature && signature->get().size() < count ? count - signature->get().size() : 0;
        if (!signature && count) docs += zh ? "\n\n**参数**\n" : "\n\n**Parameters**\n";
        for (std::size_t i = first; i < count; ++i) {
            const auto label = callback ? names.at(i) : fn->parameters[i].name.text(text);
            if (label.empty()) continue;
            const auto type = callback ? callback->parameters[i].text(text) : fn->parameters[i].type.text(text);
            const auto description = describe(label, type, i, count);
            if (signature) {
                signature->get().at(i - first).as_object()["documentation"] = json::object{ { "kind", "markdown" }, { "value", description } };
            } else {
                docs += "\n- `" + std::string(label) + "` — " + description;
            }
        }
        if (result != "void") {
            docs += zh ? "\n\n**返回值**  " : "\n\n**Return value**  ";
            auto returns = page.section("returns");
            if (returns.empty()) returns = note(key + "@return", zh);
            if (!returns.empty()) docs += returns;
            else docs += "`" + std::string(result) + "`";
        }
        if (!signature) {
            auto remarks = page.section("remarks");
            if (remarks.empty()) remarks = note(key + "@note", zh);
            if (!remarks.empty()) {
                docs += zh ? "\n\n**备注**  " : "\n\n**Remarks**  ";
                docs += remarks;
            }
            docs += zh ? "\n\n**要求**  " : "\n\n**Requirements**  ";
            docs += display;
            if (kernel || !kit.empty()) {
                docs += " · `" + std::string(header) + ".h`";
            } else if (path.contains("/headers/")) {
                const auto native = path.substr(path.find("/headers/") + 9);
                docs += " · `" + std::string(native.substr(0, native.rfind('.'))) + ".h`";
            }
            if (!library.empty()) docs += " · `" + std::string(library) + "`";
            if (!symbol.empty() && symbol != name) docs += " · `" + std::string(symbol) + "`";
            if (page.english.empty() && kernel && fn && !note(key + "@learn", zh).empty()) docs += microsoft_learn;
        }
        return docs + attribution;
    }
} // namespace jvav
