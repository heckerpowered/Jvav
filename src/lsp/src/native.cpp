#include <analysis.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    const analysis::layout_builtin* analysis::layout_operation(std::string_view name) {
        const auto found = std::ranges::find(layout_operations, name, &layout_builtin::name);
        return found == std::end(layout_operations) ? nullptr : found;
    }

    std::optional<analysis::field_name> analysis::find_field(type_symbol receiver, std::string_view name) const {
        if (is_struct_pointer(receiver)) receiver = pointee(receiver);
        if (!is_struct_type(receiver) && !is_class_type(receiver)) return {};
        const auto& record = context.declarations.native_definition(receiver);
        const auto found = std::ranges::find_if(record.fields, [&](const auto& field) { return field.first == name; });
        if (found == record.fields.end()) return {};
        const auto ordinal = static_cast<std::size_t>(found - record.fields.begin());
        return field_name{ { record.file_index, record.node_index }, ordinal, receiver };
    }

    type_symbol analysis::binding_type(const name_target& target) const {
        if (const auto* local = std::get_if<binding_name>(&target)) {
            const auto& file = files[local->file_index];
            const auto kind = file.locals.at(local->offset).kind;
            if (kind != binding_kind::local && kind != binding_kind::closure_parameter) return type_symbol::error;
            const auto types = file.parameter_types.find(local->offset);
            if (types != file.parameter_types.end() && types->second.size() == 1) return *types->second.begin();
        }
        if (const auto* id = std::get_if<symbol_id>(&target)) {
            const auto& symbol = context[*id].value;
            if (const auto* param = std::get_if<parameter_symbol>(&symbol)) return param->type;
            if (const auto* var = std::get_if<variable_symbol>(&symbol)) return var->type.value_or(type_symbol::error);
        }
        if (const auto* field = std::get_if<field_name>(&target); field && field->receiver != type_symbol::error) {
            const auto& fields = context.declarations.native_definition(field->receiver).fields;
            if (field->ordinal < fields.size()) return fields[field->ordinal].second;
        }
        return type_symbol::error;
    }

    std::optional<analysis::name_target> analysis::indirect_target(std::size_t index, std::size_t node, const call_expression& call) const {
        const auto& unit = context.files[index];
        const auto bound = unit.indirect_calls.find(node);
        if (bound != unit.indirect_calls.end() && bound->second.binding) return source_binding(*bound->second.binding);
        if (!call.method || call.arguments.empty()) return {};
        const auto* receiver = unit.expression_for(call.arguments.front());
        if (!receiver) return {};
        const auto type = is_struct_pointer(receiver->type) ? pointee(receiver->type) : receiver->type;
        if (!is_struct_type(type) && !is_class_type(type)) return {};
        if (bound != unit.indirect_calls.end() && bound->second.field) {
            const auto& owner = context.declarations.native_definition(type);
            return field_name{ { owner.file_index, owner.node_index }, *bound->second.field, type };
        }
        // A wrong argument count can leave the call unbound while its receiver
        // and the callable field are already known.
        const auto field = find_field(type, call.name.text(*files[index].text));
        if (field && is_function_pointer(binding_type(*field))) return *field;
        return {};
    }

    type_symbol analysis::layout_type(std::size_t index, std::string_view spelling) const {
        const auto& unit = context.files[index];
        const auto path = path_name(spelling);
        if (const auto it = unit.record_annotations.find(path); it != unit.record_annotations.end()) return it->second;
        bool ambiguous = false;
        return context.declarations.resolve(unit.scope, path, ambiguous);
    }

    void analysis::index_layout(std::size_t index, std::size_t node, const layout_expression& layout) {
        auto& file = files[index];
        const std::string_view text = *file.text;
        const auto start = context.files[index].syntax.tree.nodes[node].span.offset;
        const auto word = text.substr(start, text.find_first_not_of("abcdefghijklmnopqrstuvwxyz", start) - start);
        if (const auto* op = layout_operation(word)) file.names.push_back({ { start, word.size() }, layout_site{ op, node }, false });
        if (!layout.field.length) return;
        auto owner = layout_type(index, layout.type.text(text));
        std::visit([&](const auto& tokens) {
            for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i] != token_kind::identifier) continue;
                const source_span id{ layout.field.offset + tokens.starts[i], tokens.lengths[i] };
                if (!is_struct_type(owner)) break;
                const auto field = find_field(owner, id.text(text));
                if (!field) break;
                file.names.push_back({ id, *field, false });
                owner = binding_type(*field);
            }
        }, lex({ layout.field.offset, layout.field.text(text) }));
    }

    void analysis::index_layout_modifiers(std::size_t index, source_span declaration, source_span identifier) {
        if (identifier.offset <= declaration.offset) return;
        auto& file = files[index];
        const std::string_view text = *file.text;
        const auto header = text.substr(declaration.offset, identifier.offset - declaration.offset);
        std::visit([&](const auto& tokens) {
            for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                const source_span span{ declaration.offset + tokens.starts[i], tokens.lengths[i] };
                if (tokens.kinds[i] == token_kind::number) file.numbers.push_back(span);
                if (const auto* op = layout_operation(span.text(text))) file.names.push_back({ span, layout_site{ op, {} }, false });
            }
        }, lex({ declaration.offset, header }));
    }

    void analysis::describe_callback(json::object& item, type_symbol type) const {
        if (!is_function_pointer(type)) return;
        const auto spelling = context.declarations.spelling(type);
        auto& label = item["labelDetails"];
        if (!label.is_object()) label = json::object{};
        label.as_object()["detail"] = ": " + spelling;
    }

    std::vector<std::string_view> analysis::callback_parameter_names(const name_target& target) const {
        // Equal callback types can document their parameters with different names.
        // Follow the declaration at this call site, never another alias of the type.
        std::size_t owner;
        source_span annotation;
        std::vector<std::string_view> initializer_names;
        if (const auto* local = std::get_if<binding_name>(&target)) {
            const auto& tree = context.files[local->file_index].syntax.tree;
            for (std::size_t i = 0; i < tree.root.index; ++i) {
                const auto* decl = std::get_if<variable_declaration>(&tree.nodes[i].value);
                if (decl && decl->name.offset == local->offset && decl->keyword == token_kind::val_keyword)
                    return lambda_parameter_names(local->file_index, decl->initializer);
            }
            return {};
        }
        if (const auto* field = std::get_if<field_name>(&target)) {
            const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
            if (!record.fields || field->ordinal >= record.fields->size()) return {};
            owner = field->owner.file_index;
            annotation = record.fields->at(field->ordinal).type;
        } else if (const auto* id = std::get_if<symbol_id>(&target)) {
            owner = id->file_index;
            const auto& symbol = context[*id].value;
            if (const auto* param = std::get_if<parameter_symbol>(&symbol)) {
                const auto& parameters = std::get<function_symbol>(context[param->function].value).parameters;
                const auto position = std::ranges::find(parameters, *id) - parameters.begin();
                const auto& fn = context.function_syntax(param->function);
                if (std::cmp_greater_equal(position, fn.parameters.size())) return {};
                annotation = fn.parameters[position].type;
            } else if (const auto* variable = std::get_if<variable_symbol>(&symbol)) {
                const auto& tree = context.files[owner].syntax.tree;
                const auto& decl = std::get<variable_declaration>(tree[variable->declaration].value);
                if (variable->read_only) initializer_names = lambda_parameter_names(owner, decl.initializer);
                if (!decl.type) return initializer_names;
                annotation = *decl.type;
            } else return {};
        } else return {};

        const auto& declarations = context.declarations;
        for (std::size_t depth = 0; depth < declarations.scalars.size(); ++depth) {
            const auto path = path_name(annotation.text(*files[owner].text));
            if (path.contains('(')) break;
            const auto alias = declarations.named_type(context.files[owner].scope, path);
            if (!alias) break;
            const auto& scalar = declarations.scalars[*alias];
            owner = scalar.file_index;
            annotation = std::get<scalar_declaration>(context.files[owner].syntax.tree.nodes[scalar.node_index].value).base;
        }
        const auto& types = context.files[owner].syntax.tree.function_types;
        const auto fn = std::ranges::find_if(types, [&](const auto& type) { return type.span.offset == annotation.offset; });
        if (fn == types.end()) return initializer_names;
        auto result = std::move(initializer_names);
        result.resize(fn->parameters.size());
        const auto& source = files[owner];
        for (std::size_t i = 0; i < result.size(); ++i) {
            const auto offset = fn->parameters[i].offset;
            const auto next = std::ranges::lower_bound(source.names, offset, {}, [](const occurrence& name) { return name.span.offset; });
            if (next == source.names.begin()) continue;
            const auto& name = *std::prev(next);
            const auto* parameter = std::get_if<contract_parameter>(&name.target);
            if (parameter && parameter->callback_type_offset == offset) result[i] = name.span.text(*source.text);
        }
        return result;
    }

    json::value analysis::native_signature_help(std::size_t index, const argument_list& list) const {
        json::array parameters;
        std::string label;
        if (list.layout) {
            label = list.layout->signature;
            if (list.layout->name == "pack" || list.layout->name == "alignas") {
                parameters.push_back(json::object{ { "label", "bytes" } });
            } else {
                parameters.push_back(json::object{ { "label", list.layout->name == "offsetof" ? "type" : "type | expression" } });
                if (list.layout->name == "offsetof") parameters.push_back(json::object{ { "label", "field" } });
            }
        } else {
            const auto& source = files[index];
            const auto* hit = list.callee ? nullptr : source.name_at(list.name_offset);
            if (!hit && !list.callee) return nullptr;
            const auto span = hit ? hit->span : context.files[index].syntax.tree[*list.callee].span;
            label = span.text(*source.text);
            const auto extra_bytes = label.size() - (source.utf16_offset(span.offset + span.length) - source.utf16_offset(span.offset));
            const auto& fn = context.declarations.signature(list.callback);
            const auto names = hit ? callback_parameter_names(hit->target) : lambda_parameter_names(index, *list.callee);
            label += fn.abi == external_abi::system ? ": extern \"system\" (" : ": (";
            for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
                if (i) label += ", ";
                const auto start = label.size() - extra_bytes;
                if (i < names.size() && !names[i].empty()) label.append(names[i]).append(": ");
                label += context.declarations.spelling(fn.parameters[i]);
                // Protocol offsets count UTF-16 code units, including the callee expression.
                parameters.push_back(json::object{ { "label", json::array{ start, label.size() - extra_bytes } } });
            }
            label += ") -> " + context.declarations.spelling(fn.result);
        }
        const auto active = parameters.empty() ? 0 : std::min(list.position, parameters.size() - 1);
        json::object item{ { "label", label }, { "parameters", std::move(parameters) }, { "activeParameter", active } };
        if (list.layout) item["documentation"] = instructions.localized(list.layout->description);
        return json::object{ { "signatures", json::array{ std::move(item) } }, { "activeSignature", 0 }, { "activeParameter", active } };
    }
} // namespace jvav
