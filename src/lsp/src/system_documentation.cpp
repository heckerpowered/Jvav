#include <analysis.h>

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
        if (!path.starts_with(root)) return {};
        path.remove_prefix(root.size());
        const auto platform = path.substr(0, path.find('/'));
        const bool kernel = path.starts_with("windows/wdk/");
        const auto display = kernel ? std::string_view("Windows WDK") : platform_name(platform);
        if (display.empty()) return {};

        const auto* view = std::get_if<documentation_view>(&request);
        const bool completion = view && *view == documentation_view::completion;
        const auto& node = definition(source);
        const auto* fn = std::get_if<function_declaration>(&node.value);
        const std::string_view text = *file.text;
        std::string_view name, library, symbol, result;
        const function_type_syntax* callback = nullptr;
        if (field) {
            const auto& record = std::get<native_type_declaration>(node.value);
            const auto& member = field->declaration(record);
            if (!member.type.text(text).contains("->")) return {};
            name = member.name.text(text);
            if (!completion) {
                const auto& types = context.files[source.file_index].syntax.tree.function_types;
                const auto it = std::ranges::find_if(types, [&](const auto& type) { return type.span.offset == member.type.offset; });
                if (it == types.end()) return {};
                callback = &*it;
                result = callback->result.text(text);
            }
        } else {
            if (!fn || !fn->external() || !fn->external()->imported) return {};
            const auto& imported = *fn->external()->imported;
            library = imported.library;
            symbol = imported.symbol;
            name = fn->name.text(text);
            result = fn->return_type ? fn->return_type->text(text) : "void";
        }

        const bool zh = instructions.chinese;
        const std::string prefix = kernel ? "wdk/" : platform == "windows" ? "windows/" : platform == "uefi" ? "uefi/" : "posix/";
        const auto key = prefix + std::string(name);
        if (const auto* parameter = std::get_if<std::string_view>(&request)) {
            if (!fn) return {};
            for (const auto& p : fn->parameters) {
                if (p.name.text(text) == *parameter) return argument_description(prefix, key, *parameter, p.type.text(text), zh);
            }
            return {};
        }
        const auto module = path.substr(path.rfind('/') + 1);
        const auto header = module.substr(0, module.rfind('.'));
        std::string docs(note(key, zh));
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
        if (completion) return docs;

        const auto count = callback ? callback->parameters.size() : fn->parameters.size();
        const auto names = callback ? callback_parameter_names(*field) : std::vector<std::string_view>{};
        if (callback && names.size() != count) return docs;
        const auto* signature = std::get_if<std::reference_wrapper<json::array>>(&request);
        // Dot calls omit the receiver in signature help.
        const auto first = signature && signature->get().size() < count ? count - signature->get().size() : 0;
        if (!signature && count) docs += zh ? "\n\n**参数**\n" : "\n\n**Parameters**\n";
        for (std::size_t i = first; i < count; ++i) {
            const auto label = callback ? names.at(i) : fn->parameters[i].name.text(text);
            if (label.empty()) continue;
            const auto type = callback ? callback->parameters[i].text(text) : fn->parameters[i].type.text(text);
            const auto description = argument_description(prefix, key, label, type, zh);
            if (signature) {
                signature->get().at(i - first).as_object()["documentation"] = json::object{ { "kind", "markdown" }, { "value", description } };
            } else {
                docs += "\n- `" + std::string(label) + "` — " + description;
            }
        }
        if (result != "void") {
            docs += zh ? "\n\n**返回值**  " : "\n\n**Return value**  ";
            const auto returns = note(key + "@return", zh);
            if (!returns.empty()) docs += returns;
            else docs += "`" + std::string(result) + "`";
        }
        if (!signature) {
            if (const auto remarks = note(key + "@note", zh); !remarks.empty()) {
                docs += zh ? "\n\n**备注**  " : "\n\n**Remarks**  ";
                docs += remarks;
            }
            docs += zh ? "\n\n**要求**  " : "\n\n**Requirements**  ";
            docs += display;
            if (kernel) {
                docs += " · `" + std::string(header) + ".h`";
            } else if (path.contains("/headers/")) {
                const auto native = path.substr(path.find("/headers/") + 9);
                docs += " · `" + std::string(native.substr(0, native.rfind('.'))) + ".h`";
            }
            if (!library.empty()) docs += " · `" + std::string(library) + "`";
            if (!symbol.empty() && symbol != name) docs += " · `" + std::string(symbol) + "`";
            if (kernel && fn && !note(key + "@learn", zh).empty()) {
                const std::string locale = zh ? "zh-cn" : "en-us";
                docs += "\n\n[Microsoft Learn](https://learn.microsoft.com/" + locale + "/windows-hardware/drivers/ddi/" +
                    std::string(note(key + "@learn", zh)) + ")";
            }
        }
        return docs;
    }
} // namespace jvav
