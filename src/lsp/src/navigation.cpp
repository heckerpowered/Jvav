#include <analysis.h>
#include <code_analysis/binding/operations.h>

#include <algorithm>
#include <array>
#include <cctype>

namespace jvav {
    using namespace mamba;

    // A separate binding is cheap for small modules of ordinary functions
    // and constants. Richer dependencies need the original workspace context.
    static std::optional<documents> reference_sources(const documents& sources, std::set<std::string_view> needed) {
        std::multimap<std::string_view, documents::const_iterator> providers;
        for (auto it = sources.begin(); it != sources.end(); ++it)
            if (it->second.index) providers.emplace(it->second.index->scope.name, it);
        std::vector<std::string_view> pending(needed.begin(), needed.end());
        documents group;
        constexpr std::size_t max_bytes = 256 * 1024;
        std::size_t bytes = 0;
        while (!pending.empty()) {
            const auto [first, last] = providers.equal_range(pending.back());
            pending.pop_back();
            for (auto it = first; it != last; ++it) {
                const auto& [path, source] = *it->second;
                const auto& index = *source.index;
                bytes += source.text()->size();
                if (bytes > max_bytes || index.default_hash || index.extensions || index.declares_types || path.starts_with("jvav-stdlib:")) return {};
                group.emplace(path, source).first->second.index_only = false;
                for (const auto& name : index.scope.imports)
                    if (needed.insert(name).second) pending.push_back(name);
                for (const auto& name : index.preview_qualifiers)
                    if (needed.insert(name).second) pending.push_back(name);
            }
        }
        return group;
    }

    std::optional<json::array> analysis::workspace_references(const documents& sources, const std::string& uri, const json::value& params) const {
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri || found->index_only || found->occurrences != occurrence_state::current) return {};
        const auto* query = found->name_at(byte_offset(found - files.begin(), params.at("position")));
        if (!query || !query->selections.empty()) return {};
        const auto* id = std::get_if<symbol_id>(&query->target);
        if (!id) return {};
        const auto& provider = files[id->file_index];
        const auto& scope = context.files[id->file_index].scope;
        if ((provider.index_only && !provider.uri.starts_with("jvav-stdlib:")) || scope.name.starts_with("cpp.")) return {};
        const auto& symbol = context[*id];
        auto name = symbol.name_span;
        const bool function = std::holds_alternative<function_symbol>(symbol.value);
        bool top_level = true;
        bool getter = false;
        if (function) {
            const auto& fn = context.function_syntax(*id);
            // Constructors, operators and template families can be selected
            // without spelling their name. A named extension getter cannot.
            getter = fn.extension && fn.accessor_name.starts_with("$get$");
            if (!getter && ((fn.owner.length && !fn.is_static) || fn.extension || !fn.accessor_name.empty())) return {};
            if (fn.is_lambda || fn.template_origin || !fn.patterns.empty() ||
                fn.overloaded_operator != token_kind::bad_token || fn.constructor != constructor_kind::none || fn.destructor) return {};
            name = fn.name;
            top_level = !fn.owner.length && symbol.name == qualify(scope.name, name.text(*provider.text));
        } else {
            // A file constant has no implicit uses. Require its actual global
            // entry to exclude locals, pattern bindings and captured variables.
            if (!std::holds_alternative<variable_symbol>(symbol.value)) return {};
            const auto entry = context.constants.find(qualify(scope.name, name.text(*provider.text)));
            if (entry == context.constants.end() || entry->second != *id) return {};
        }
        const auto spelling = name.text(*provider.text);
        if (spelling.empty() || query->span.text(*found->text) != spelling) return {};

        std::vector<std::size_t> matches;
        std::set<std::string_view> needed;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& file = files[i];
            const auto first = file.text->find(spelling);
            if (first == std::string::npos) continue;
            if (file.index_only && (getter || provider.index_only)) {
                // The declaration itself is already bound. Only answer from
                // this snapshot if no deferred body could mention the name.
                if (i != id->file_index || first != name.offset || file.text->find(spelling, first + spelling.size()) != std::string::npos) return {};
            }
            if (file.index_only && !file.uri.starts_with("jvav-stdlib:")) {
                if (!top_level) return {};
                const auto source = sources.find(file.uri);
                if (source == sources.end() || !source->second.index) return {};
                const auto& index = *source->second.index;
                if (index.scope.name != scope.name && !std::ranges::contains(index.scope.imports, scope.name) &&
                    !index.preview_qualifiers.contains(scope.name)) continue;
                if (function && !context.function_overloads(*id).empty()) return {};
                needed.insert(index.scope.name);
            }
            matches.push_back(i);
        }

        // Bind unopened callers with their own imports. Keep their symbol
        // IDs in a separate compilation and join on the original declaration.
        std::optional<analysis> callers;
        const occurrence* declaration = nullptr;
        if (!needed.empty()) {
            const auto group = reference_sources(sources, std::move(needed));
            if (!group || !group->contains(provider.uri)) return {};
            callers.emplace(context.files[id->file_index].syntax.language, purpose::completion);
            callers->update(*group);
            for (const auto& unit : callers->context.files) {
                if (unit.syntax.has_errors() || !unit.template_definitions.empty() ||
                    std::ranges::contains(unit.binding_diagnostics, diagnostic_severity::error, &binding_diagnostic::severity)) return {};
            }
            const auto origin = std::ranges::lower_bound(callers->files, provider.uri, {}, &file::uri);
            if (origin == callers->files.end() || origin->uri != provider.uri) return {};
            callers->ensure_occurrences(origin - callers->files.begin());
            declaration = origin->name_at(name.offset);
            if (!declaration || !declaration->declaration || !declaration->selections.empty()) return {};
        }

        const bool declarations = params.at("context").at("includeDeclaration").as_bool();
        json::array result;
        for (const auto i : matches) {
            const auto& file = files[i];
            const bool probe = file.index_only && !file.uri.starts_with("jvav-stdlib:");
            if (probe && !callers) return {};
            const auto& snapshot = probe ? *callers : *this;
            auto index = i;
            if (probe) {
                const auto source = std::ranges::lower_bound(snapshot.files, file.uri, {}, &file::uri);
                if (source == snapshot.files.end() || source->uri != file.uri) return {};
                index = source - snapshot.files.begin();
            }
            snapshot.ensure_occurrences(index);
            for (const auto& hit : snapshot.files[index].names)
                if ((declarations || !hit.declaration) && snapshot.references(hit, probe ? *declaration : *query))
                    result.push_back(snapshot.location(index, hit.span));
        }
        return result;
    }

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
                if (context.module(type.file_index) != "$std" || mamba::detail::model(context, type, "test_marker") != "test") continue;
                const auto label = fn->name.text(*files[index].text);
                result.push_back(json::object{{"name", qualify(file.scope.name, label)}, {"range", range(index, fn->name)}});
                break;
            }
        }
        return result;
    }

    json::array analysis::workspace_symbols(std::string_view query) const {
        std::array<unsigned char, 256> lower;
        for (std::size_t i = 0; i < lower.size(); ++i) lower[i] = std::tolower(static_cast<int>(i));
        auto equal = [&](unsigned char a, unsigned char b) { return lower[a] == lower[b]; };
        auto matches = [&](std::string_view name) { return query.empty() || !std::ranges::search(name, query, equal).empty(); };
        json::array result;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& uri = files[i].uri;
            if (!uri.starts_with("file:") && !uri.starts_with("untitled:")) continue;
            auto collect = [&](this auto&& self, const json::array& items, std::string_view parent) -> void {
                for (const auto& item : items) {
                    const std::string_view name = item.at("name").as_string();
                    if (matches(name)) {
                        json::object where{{"uri", uri}, {"range", item.at("selectionRange")}};
                        result.push_back(json::object{{"name", name}, {"kind", item.at("kind")}, {"containerName", parent}, {"location", std::move(where)}});
                    }
                    if (const auto* children = item.as_object().if_contains("children")) self(children->as_array(), name);
                }
            };
            collect(symbols(i, matches), context.files[i].scope.name);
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
