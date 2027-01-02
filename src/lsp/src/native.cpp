#include <analysis.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    std::string analysis::builtin_member::reflection_signature(const declaration_index& declarations) const {
        if (name == "get_all") return "get_all<T>(): iterable<T>";
        const auto element = reflection_element(name);
        if (element == type_symbol::error || method()) return signature();
        return std::string(name) + ": iterable<" + declarations.spelling(element) + ">";
    }

    std::span<const analysis::builtin_member> analysis::reflection_members(reflection_kind kind) {
        static constexpr builtin_member name{"name", "string", "The declaration name at compile time."};
        static constexpr builtin_member visibility{"visibility", "string", "The declared access modifier. A descriptor does not grant access."};
        static constexpr builtin_member parent{"declaring_type", "type", "The type that declares this member."};
        static constexpr builtin_member type{"type", "type", "The static type of the declaration."};
        static constexpr builtin_member result{"return_type", "type", "The declared result type."};
        static constexpr builtin_member parameters{"parameters", "sequence", "Parameters in declaration order, excluding the receiver."};
        static constexpr builtin_member is_static{"is_static", "bool", "Whether the member belongs to the type itself."};
        static constexpr builtin_member metadata{"annotations", "annotations", "Compile-time annotations on this declaration."};
        static constexpr builtin_member types[] = {
            name, metadata, {"size", "usize", "Storage size in bytes."}, {"alignment", "usize", "Required alignment in bytes."},
            {"kind", "string", "Category of the declared type after resolving aliases."},
            {"is_scalar", "bool", "Whether the type is a scalar, including distinct values."},
            {"is_struct", "bool", "Whether the type is an ordinary struct."},
            {"has_fieldwise_constructor", "bool", "Whether a struct has a constructor that directly initializes every field without an init block. Access is checked separately."},
            {"is_distinct", "bool", "Whether the type has a distinct nominal identity."},
            {"is_unsigned", "bool", "Whether the integer or character type is unsigned."},
            {"bit_width", "usize", "Number of bits in the integer, character or floating-point value."},
            {"exponent_width", "usize", "Number of exponent bits in a binary floating-point type."},
            {"is_polymorphic", "bool", "Whether the declaration uses virtual dispatch."},
            {"has_storage", "bool", "Whether the value has a known nonzero storage size."},
            {"variants", "sequence", "Payload types in declaration order for a data enum."},
            {"variant_name", "string", "The identifier of a concrete data enum case, or an empty string for other types."},
            {"is_complete", "bool", "Whether the type definition is complete."},
            {"is_trivially_destructible", "bool", "Whether destruction needs no special lifetime handling."},
            {"contains_reference", "bool", "Whether any field, including a nested field, is a non-owning reference."},
            {"has_base", "bool", "Whether the declaration has a direct base."},
            {"underlying_type", "type", "Representation type of a distinct value or ordinary enum."},
            {"element_type", "type", "Pointee, array element or optional payload type."},
            {"extent", "usize", "Element count of a fixed array."},
            {"copy_constructor", "lifetime", "Copy operation on the stored value."},
            {"move_constructor", "lifetime", "Move operation on the stored value."},
            {"destructor", "lifetime", "Destruction of the stored value."},
            {"fields", "sequence", "Accessible fields in declaration order, starting with the base type."},
            {"all_fields", "sequence", "All fields, including inaccessible fields."},
            {"methods", "sequence", "Accessible methods, including inherited implementations."},
            {"all_methods", "sequence", "All methods, including inaccessible methods."},
            {"constructors", "sequence", "Constructors accessible at this site."},
            {"all_constructors", "sequence", "All constructors, including inaccessible constructors."},
            {"base", "type", "The direct base type."}, {"interfaces", "sequence", "Implemented interfaces."},
            {"template_arguments", "sequence", "The arguments of this template instance."}
        };
        static constexpr builtin_member lifetime[] = {
            parent, {"is_implicit", "bool", "Whether the operation was declared implicitly."},
            {"is_defaulted", "bool", "Whether the declaration explicitly requested the default implementation."},
            {"is_explicit", "bool", "Whether copying requires an explicit constructor call."},
            {"is_deleted", "bool", "Whether the operation is unavailable, including through a subobject."},
            {"is_trivial", "bool", "Whether the operation requires no special lifetime handling."}
        };
        static constexpr builtin_member fields[] = {
            name, metadata, type, parent, visibility, is_static, {"index", "usize", "The field index in the declaring type."}, {"is_mutable", "bool", "Whether the field permits writes."},
            {"is_reference", "bool", "Whether the field refers to a storage location."},
            {"offset", "usize", "Byte offset from the start of the declaring struct."},
            {"get", "T", "Reads the selected field through the supplied receiver.", "(obj)"},
            {"set", "void", "Writes the selected field through a writable receiver.", "(obj, value)"}
        };
        static constexpr builtin_member methods[] = {
            name, metadata, result, parameters, parent, visibility, is_static, {"is_virtual", "bool", "Whether this method uses virtual dispatch."},
            {"invoke", "T", "Calls this method with its usual dispatch rules.", "(obj, args...)"}
        };
        static constexpr builtin_member constructors[] = {
            name, metadata, result, parameters, parent, visibility, {"invoke", "T", "Constructs a value with this constructor.", "(args...)"}
        };
        static constexpr builtin_member functions[] = {
            name, metadata, result, parameters, {"invoke", "T", "Calls this function.", "(args...)"}
        };
        static constexpr builtin_member iterator{"iterator", "iterator<T>", "Returns a fresh iterator positioned before the first element. Calling this method again starts an independent traversal.", "()"};
        static constexpr builtin_member annotations[] = {
            {"length", "usize", "Number of annotations."}, iterator,
            {"has", "bool", "Checks for an annotation of type T.", "<T>()"},
            {"get", "T", "Gets the only annotation of type T.", "<T>()"},
            {"get_all", "sequence", "Gets annotations of type T in source order.", "<T>()"}
        };
        static constexpr builtin_member arguments[] = {name, metadata, type, {"index", "usize", "The parameter index in the declaration."}, {"has_default", "bool", "Whether this parameter has a default argument."}};
        static constexpr builtin_member sequence[] = {{"length", "usize", "The number of elements known at compile time."}, iterator};
        switch (kind) {
            case reflection_kind::type: return types;
            case reflection_kind::lifetime: return lifetime;
            case reflection_kind::field: return fields;
            case reflection_kind::method: return methods;
            case reflection_kind::constructor: return constructors;
            case reflection_kind::parameter: return arguments;
            case reflection_kind::sequence: return sequence;
            case reflection_kind::annotations: return annotations;
            case reflection_kind::function: return functions;
        }
        return {};
    }

    void analysis::index_reflection(std::size_t index) const {
        auto& file = files[index];
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const std::string_view text = *file.text;
        file.descriptors.clear();
        file.reflection_sequences.clear();
        file.descriptor_scopes = unit.reflection_bindings;
        if (unit.reflection_kinds.empty() && file.descriptor_scopes.empty() && !text.contains("typeof") && !text.contains("current_package")) return;
        for (const auto& [node, kind] : unit.reflection_kinds) {
            if (node >= tree.nodes.size()) continue;
            const auto span = tree.nodes[node].span;
            const auto end = span.offset + span.length;
            file.descriptors.emplace(end, kind);
            if (kind == reflection_kind::sequence || kind == reflection_kind::annotations) {
                if (const auto* value = unit.expression_for({node}); value && is_array_type(value->type))
                    file.reflection_sequences.emplace(end, value->type);
            }
        }

        // Expanded loops replace their bodies with ordinary field accesses
        // and calls. The written descriptor API stays the same across every
        // iteration, including a sequence with no elements.
        std::map<std::size_t, const syntax_node*> originals;
        for (const auto& [node, syntax] : tree.original_nodes) originals.try_emplace(node.index, &syntax);
        auto original = [&](std::size_t node) -> const syntax_node& {
            const auto it = originals.find(node);
            return it != originals.end() ? *it->second : tree.nodes[node];
        };
        std::map<std::size_t, source_span> accesses;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& syntax = original(i);
            source_span member{};
            if (const auto* layout = std::get_if<layout_expression>(&syntax.value); layout && layout->reflect) {
                file.descriptors.emplace(syntax.span.offset + syntax.span.length, reflection_kind::type);
            } else if (const auto* loop = std::get_if<pack_iteration>(&syntax.value); loop && loop->input && !loop->limit) {
                const auto input = original(loop->input->index).span.text(text);
                if (const auto kind = descriptor_kind(reflection_element(short_name(input))))
                    file.descriptor_scopes.push_back({loop->element, original(loop->body.index).span, *kind});
            } else if (const auto* access = std::get_if<qualified_name_expression>(&syntax.value)) {
                member = access->member;
                if (!unit.symbol_for({i}) && access->qualifier.text(text) == "current_package" && member.text(text) == "functions") {
                    static constexpr builtin_member functions{"functions", "sequence", "Ordinary top-level functions visible in this package at compile time."};
                    file.names.push_back({member, member_access{type_symbol::reflection, &functions}, false});
                    file.descriptors.emplace(member.offset + member.length, reflection_kind::sequence);
                    file.reflection_sequences.emplace(member.offset + member.length, array_of(type_symbol::reflected_function));
                }
            }
            else if (const auto* op = std::get_if<unary_expression>(&syntax.value); op && op->operation == token_kind::dot) member = op->operator_span;
            else if (const auto* call = std::get_if<call_expression>(&syntax.value)) {
                const auto name = short_name(call->name.text(text));
                member = { call->name.offset + call->name.length - name.size(), name.size() };
            }
            if (member.length) accesses.emplace(member.offset, member);
        }
        for (const auto& [offset, member] : accesses) {
            const auto dot = text.substr(0, offset).find_last_not_of(" \t\r\n");
            if (dot == text.npos || text[dot] != '.') continue;
            const auto end = text.substr(0, dot).find_last_not_of(" \t\r\n") + 1;
            const auto kind = reflection_at(index, end);
            if (!kind) continue;
            const auto members = reflection_members(*kind);
            const auto found = std::ranges::find(members, member.text(text), &builtin_member::name);
            if (found == members.end()) continue;
            file.names.push_back({member, member_access{type_symbol::reflection, &*found}, false});
            if (found->type == "type") file.descriptors.emplace(offset + member.length, reflection_kind::type);
            if (found->type == "lifetime") file.descriptors.emplace(offset + member.length, reflection_kind::lifetime);
            if (found->type == "annotations") file.descriptors.emplace(offset + member.length, reflection_kind::annotations);
            if (found->type == "sequence") file.descriptors.emplace(offset + member.length, reflection_kind::sequence);
            if (found->type == "sequence" || found->type == "annotations") {
                const auto element = reflection_element(found->name);
                if (element != type_symbol::error) file.reflection_sequences.emplace(offset + member.length, array_of(element));
            }
        }
    }

    std::optional<reflection_kind> analysis::reflection_at(std::size_t index, std::size_t end) const {
        const auto& file = files[index];
        if (const auto it = file.descriptors.find(end); it != file.descriptors.end()) return it->second;
        const std::string_view text = *file.text;
        const auto start = text.substr(0, end).find_last_not_of(identifier_characters) + 1;
        const auto name = text.substr(start, end - start);
        if (name.empty()) return {};
        const compilation_unit_result::reflection_binding* closest = nullptr;
        for (const auto& binding : file.descriptor_scopes) {
            if (start < binding.scope.offset || end > binding.scope.offset + binding.scope.length) continue;
            if ((binding.name.length ? binding.name.text(text) : "it") != name) continue;
            if (!closest || closest->scope.length > binding.scope.length) closest = &binding;
        }
        if (closest) return closest->kind;
        return {};
    }

    const analysis::layout_builtin* analysis::layout_operation(std::string_view name) {
        const auto found = std::ranges::find(layout_operations, name, &layout_builtin::name);
        return found == std::end(layout_operations) ? nullptr : found;
    }

    std::optional<analysis::field_name> analysis::find_field(type_symbol receiver, std::string_view name) const {
        if (is_optional(receiver)) receiver = element_type(receiver);
        if (is_struct_pointer(receiver)) receiver = pointee(receiver);
        receiver = context.declarations.field_owner(receiver, name);
        if (!is_native_type(receiver)) return {};
        const auto& record = context.declarations.native_definition(receiver);
        if (const auto it = record.properties.find(name); it != record.properties.end())
            return field_name{ { record.file_index, record.node_index }, it->second, receiver, false, true };
        const auto found = std::ranges::find_if(record.fields, [&](const auto& field) { return field.first == name; });
        if (found == record.fields.end()) {
            const auto mapped = std::ranges::find(record.mapped_fields, name, &mapped_field::name);
            if (mapped == record.mapped_fields.end()) return {};
            return field_name{ { record.file_index, record.node_index }, mapped->declaration, receiver, true };
        }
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
            const auto& record = context.declarations.native_definition(field->receiver);
            if (field->property) {
                const auto& decl = std::get<native_type_declaration>(definition(field->owner).value);
                const auto& member = field->declaration(decl);
                const auto name = member.name.text(*files[field->owner.file_index].text);
                for (const auto& [key, type] : record.fields)
                    if (key == name) return type;
                const auto getter = method_key(record.name, "$get$" + std::string(name));
                if (const auto it = context.functions.find(getter); it != context.functions.end())
                    return std::get<function_symbol>(context[it->second].value).return_type;
                bool ambiguous = false;
                if (member.type.length) return context.declarations.resolve(context.files[field->owner.file_index].scope, path_name(member.type.text(*files[field->owner.file_index].text)), ambiguous);
                return type_symbol::error;
            }
            if (field->mapped) {
                const auto it = std::ranges::find(record.mapped_fields, field->ordinal, &mapped_field::declaration);
                return it == record.mapped_fields.end() ? type_symbol::error : it->type;
            }
            const auto& fields = record.fields;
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

    void analysis::index_layout(std::size_t index, std::size_t node, const layout_expression& layout) const {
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

    void analysis::index_layout_modifiers(std::size_t index, source_span declaration, source_span identifier) const {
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
        if (!is_function_pointer(optional_base(type))) return;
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
            if (field->property || field->mapped || !record.fields || field->ordinal >= record.fields->size()) return {};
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
            auto path = path_name(annotation.text(*files[owner].text));
            if (path.contains('(')) break;
            while (path.ends_with('?')) path.pop_back();
            const auto alias = declarations.named_type(context.files[owner].scope, path);
            if (!alias) break;
            const auto& scalar = declarations.scalars[*alias];
            owner = scalar.file_index;
            annotation = std::get<scalar_declaration>(context.files[owner].syntax.tree.nodes[scalar.node_index].value).base;
        }
        const auto& types = context.files[owner].syntax.tree.function_types;
        const auto fn = std::ranges::find_if(types, [&](const auto& type) {
            if (type.span.offset == annotation.offset) return true;
            if (type.span.offset <= annotation.offset || type.span.offset + type.span.length >= annotation.offset + annotation.length) return false;
            // A grouped callback has its own suffix, as in ((n: int) -> int)?.
            const std::string_view source = *files[owner].text;
            const auto prefix = source.substr(annotation.offset, type.span.offset - annotation.offset);
            return path_name(prefix) == "(";
        });
        if (fn == types.end()) return initializer_names;
        auto result = std::move(initializer_names);
        result.resize(fn->parameters.size());
        ensure_occurrences(owner);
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
        std::string docs;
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
            if (hit) {
                if (const auto* field = std::get_if<field_name>(&hit->target))
                    docs = system_documentation(*field, std::ref(parameters));
            }
        }
        const auto active = parameters.empty() ? 0 : std::min(list.position, parameters.size() - 1);
        json::object item{ { "label", label }, { "parameters", std::move(parameters) }, { "activeParameter", active } };
        if (list.layout) item["documentation"] = instructions.localized(list.layout->description);
        else if (!docs.empty()) item["documentation"] = json::object{ { "kind", "markdown" }, { "value", std::move(docs) } };
        return json::object{ { "signatures", json::array{ std::move(item) } }, { "activeSignature", 0 }, { "activeParameter", active } };
    }
} // namespace jvav
