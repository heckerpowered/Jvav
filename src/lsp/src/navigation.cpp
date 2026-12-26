#include <analysis.h>

#include <algorithm>
#include <cctype>

namespace jvav {
    using namespace mamba;

    json::array analysis::test_cases(std::size_t index) const {
        json::array result;
        const auto& file = context.files[index];
        if (file.annotations.empty()) return result;
        const auto& tree = file.syntax.tree;
        for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto* fn = std::get_if<function_declaration>(&tree[member].value);
            if (!fn || fn->owner.length || fn->template_origin || fn->extension || !fn->parameters.empty() || !fn->patterns.empty()) continue;
            const auto group = file.annotations.find(fn->name.offset);
            if (group == file.annotations.end()) continue;
            for (const auto& annotation : group->second) {
                const auto& type = context.declarations.native_definition(annotation.type);
                if (type.name != "std.testing.test" || context.module(type.file_index) != "$std") continue;
                const auto label = fn->name.text(*files[index].text);
                result.push_back(json::object{{"name", qualify(file.scope.name, label)}, {"range", range(index, fn->name)}});
                break;
            }
        }
        return result;
    }

    json::array analysis::workspace_symbols(std::string_view query) const {
        json::array result;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& uri = files[i].uri;
            if (!uri.starts_with("file:") && !uri.starts_with("untitled:")) continue;
            auto collect = [&](this auto&& self, const json::array& items, std::string_view parent) -> void {
                for (const auto& item : items) {
                    const std::string_view name = item.at("name").as_string();
                    auto equal = [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); };
                    if (query.empty() || !std::ranges::search(name, query, equal).empty()) {
                        json::object where{{"uri", uri}, {"range", item.at("selectionRange")}};
                        result.push_back(json::object{{"name", name}, {"kind", item.at("kind")}, {"containerName", parent}, {"location", std::move(where)}});
                    }
                    if (const auto* children = item.as_object().if_contains("children")) self(children->as_array(), name);
                }
            };
            collect(symbols(i), context.files[i].scope.name);
        }
        return result;
    }

    json::value analysis::navigate(std::size_t index, const occurrence& name, std::string_view method) const {
        json::array result;
        if (method == "textDocument/documentHighlight") {
            for (const auto& hit : files[index].names) {
                if (references(hit, name)) result.push_back(json::object{{"range", range(index, hit.span)}, {"kind", hit.declaration ? 3 : 1}});
            }
            return result;
        }
        const auto* id = std::get_if<symbol_id>(&name.target);
        const auto* fn = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
        const auto item = [&](std::size_t file, source_span span, source_span selection, int kind) {
            return json::object{{"name", selection.text(*files[file].text)}, {"kind", kind}, {"uri", files[file].uri},
                {"range", range(file, span)}, {"selectionRange", range(file, selection)}, {"detail", context.files[file].scope.name}};
        };
        if (method == "textDocument/prepareCallHierarchy" || method.starts_with("callHierarchy/")) {
            if (!fn) return nullptr;
            auto function_item = [&](symbol_id target) {
                const auto& symbol = context[target];
                const auto& declaration = std::get<function_symbol>(symbol.value);
                const auto& node = context.files[target.file_index].syntax.tree[declaration.declaration];
                const auto& syntax = context.function_syntax(target);
                return item(target.file_index, node.span, symbol.name_span, syntax.owner.length || syntax.extension ? 6 : 12);
            };
            if (method == "textDocument/prepareCallHierarchy") return json::array{function_item(*id)};
            const bool incoming = method == "callHierarchy/incomingCalls";
            std::map<std::pair<std::size_t, std::size_t>, json::array> groups;
            for (std::size_t i = 0; i < files.size(); ++i) {
                if (!incoming && id->file_index != i) continue;
                const auto& unit = context.files[i];
                const auto& tree = unit.syntax.tree;
                for (const auto& [node, binding] : unit.bindings) {
                    if (node >= tree.root.index || (incoming && binding != *id)) continue;
                    const auto* call = std::get_if<call_expression>(&tree.nodes[node].value);
                    if (!call || !call->name.length || call->invoke_value || !std::holds_alternative<function_symbol>(context[binding].value)) continue;
                    const auto caller = caller_at(i, call->name.offset);
                    if (!caller || (!incoming && *caller != *id)) continue;
                    const auto target = incoming ? *caller : binding;
                    if (!context[target].name_span.length) continue;
                    groups[{target.file_index, target.index}].push_back(range(i, call->name));
                }
            }
            for (auto& [key, ranges] : groups) {
                auto other = function_item({key.first, key.second});
                result.push_back(json::object{{incoming ? "from" : "to", std::move(other)}, {"fromRanges", std::move(ranges)}});
            }
            return result;
        }
        if (method == "textDocument/implementation" && fn) {
            auto include = [&](symbol_id target) {
                if (target == *id || context.function_syntax(target).modifiers.abstract) return;
                auto where = location(target.file_index, context[target].name_span);
                if (!std::ranges::contains(result, json::value(where))) result.push_back(std::move(where));
            };
            for (const auto& [receiver, target] : fn->dispatch_targets) include(target);
            for (std::size_t i = 0; i < files.size(); ++i) {
                const auto& symbols = context.files[i].symbols;
                for (std::size_t j = 0; j < symbols.size(); ++j) {
                    const auto* candidate = std::get_if<function_symbol>(&symbols[j].value);
                    if (candidate && std::ranges::contains(candidate->overrides, *id)) include({i, j});
                }
            }
            return result;
        }

        auto type = fn ? fn->return_type : binding_type(name.target);
        if (const auto* value = std::get_if<type_symbol>(&name.target)) type = *value;
        if (const auto* member = std::get_if<enum_member>(&name.target)) type = member->type;
        while (has_array_storage(type) || is_fixed_array(type) || is_pointer(type))
            type = has_array_storage(type) ? element_type(type) : is_fixed_array(type) ? fixed_element(type) : pointee(type);
        const auto& types = context.declarations;
        if (method == "textDocument/typeDefinition") {
            if (const auto* local = std::get_if<binding_name>(&name.target)) {
                const auto& binding = files[local->file_index].locals.at(local->offset);
                if (binding.kind == binding_kind::interface_name || binding.kind == binding_kind::alias)
                    return location(local->file_index, binding.name);
            }
            if (is_native_type(type) && !types.native_definition(type).object) return selected_location(type);
            if (is_enum_type(type)) {
                const auto& entry = types.definition(type);
                const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                return location(entry.file_index, std::get<enum_declaration>(node.value).name);
            }
            if (const auto* source = std::get_if<template_source>(&name.target))
                return location(source->file_index, std::get<native_type_declaration>(definition(*source).value).name);
            if (const auto* scalar = std::get_if<scalar_name>(&name.target)) {
                const auto& entry = types.scalars.at(scalar->index);
                const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                return location(entry.file_index, std::get<scalar_declaration>(node.value).name);
            }
            return nullptr;
        }
        if (!is_native_type(type) || types.native_definition(type).object) return nullptr;
        std::set<type_symbol> seen;
        auto include = [&](type_symbol target) {
            if (!is_native_type(target) || !seen.insert(target).second) return;
            const auto& record = types.native_definition(target);
            if (record.object || record.closure_environment || record.file_index >= files.size()) return;
            const auto& node = context.files[record.file_index].syntax.tree.nodes.at(record.node_index);
            const auto* syntax = std::get_if<native_type_declaration>(&node.value);
            if (!syntax || !syntax->name.length) return;
            if (method == "textDocument/implementation") result.push_back(selected_location(target));
            else result.push_back(item(record.file_index, node.span, syntax->name, record.is_interface ? 11 : is_class_type(target) ? 5 : 23));
        };
        if (method == "textDocument/prepareTypeHierarchy") include(type);
        else if (method == "typeHierarchy/supertypes") {
            const auto& record = types.native_definition(type);
            include(record.base);
            for (auto parent : record.implemented_interfaces) include(parent);
        } else {
            for (const auto& [key, candidate] : types.types) {
                if (candidate == type || !is_native_type(candidate)) continue;
                const auto& child = types.native_definition(candidate);
                if (method == "textDocument/implementation") {
                    if (!child.is_interface && !child.abstract && types.subtype(candidate, type)) include(candidate);
                } else if (child.base == type || std::ranges::contains(child.implemented_interfaces, type)) include(candidate);
            }
        }
        return result;
    }
} // namespace jvav
