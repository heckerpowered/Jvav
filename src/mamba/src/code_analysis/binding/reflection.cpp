#include <code_analysis/binding/access.h>
#include <code_analysis/binding/templates.h>
#include <messages.h>

#include <algorithm>

namespace mamba {
    type_symbol reflection_element(std::string_view property) {
        using enum type_symbol;
        if (property == "functions") return reflected_function;
        if (property == "fields" || property == "all_fields") return reflected_field;
        if (property == "methods" || property == "all_methods") return reflected_method;
        if (property == "constructors" || property == "all_constructors") return reflected_constructor;
        if (property == "parameters") return reflected_parameter;
        if (property == "interfaces" || property == "variants" || property == "template_arguments" || property == "annotations") return reflected_type;
        return error;
    }
}

namespace mamba::detail {
    namespace {
        using kind = reflection_value::kind;
        using enum type_symbol;

        bound_expression flag(bool value) { return { boolean, value_category::prvalue, value }; }
        bound_expression number(std::size_t value) { return { usize_type, value_category::prvalue, sized_integer{ usize_type, std::to_string(value) } }; }
        bound_expression text(std::string_view value) { return { string, value_category::prvalue, std::make_shared<const std::string>(value) }; }

        bound_expression visibility(member_visibility permission) {
            return text(visibility_spelling(permission));
        }

        std::string_view type_kind(const declaration_index& types, type_symbol type) {
            if (type == void_type) return "void";
            if (type == boolean) return "bool";
            if (is_character(type)) return "character";
            if (is_integer(type)) return "integer";
            if (types.floating_format(type)) return "float";
            if (is_distinct_type(type)) return "distinct";
            if (is_enum_type(type)) return "enum";
            if (is_pointer(type)) return "pointer";
            if (is_function_pointer(type)) return "function";
            if (is_fixed_array(type)) return "fixed_array";
            if (is_array_type(type)) return "array";
            if (is_optional(type)) return "optional";
            if (is_string_view(type)) return "string_view";
            if (is_text(type)) return "string";
            if (is_class_type(type)) return "class";
            if (types.erased(type)) return "interface";
            if (types.is_data_enum(type)) return "data_enum";
            if (is_struct_type(type)) return types.native_definition(type).is_union ? "union" : "struct";
            return "other";
        }

        special_member declaration_of(const native_type* record, lifetime_operation operation) {
            if (!record) return special_member::implicit;
            if (operation == lifetime_operation::copy) return record->copy;
            if (operation == lifetime_operation::move) return record->move;
            return record->has_destructor ? special_member::custom : special_member::implicit;
        }

        const function_symbol& signature(const compilation_context& context, symbol_id id) {
            return std::get<function_symbol>(context[id].value);
        }
    }

    bool contains_descriptor(const declaration_index& declarations, type_symbol type) {
        std::set<type_symbol> visited;
        auto contains = [&](this auto&& visit, type_symbol input) -> bool {
            while (is_array_type(input) || is_optional(input)) input = element_type(input);
            if (is_descriptor(input)) return true;
            if (!is_native_type(input) || !visited.insert(input).second) return false;
            const auto& record = declarations.native_definition(input);
            for (const auto& argument : record.type_arguments)
                if (visit(argument.type)) return true;
            return false;
        };
        return contains(type);
    }

    constant_array template_registry::descriptor_handle(const reflection_value& item) {
        const auto key = item.identity();
        const auto existing = descriptors.find(key);
        // An annotation or a non-type argument retains its own payload for
        // for constexpr. Its declaration properties depend only on identity.
        if (existing != descriptors.end() && std::holds_alternative<std::monostate>(item.constant) &&
            std::holds_alternative<std::monostate>(existing->second->descriptor->constant)) return existing->second;
        auto handle = std::make_shared<array_value>();
        handle->descriptor = std::make_shared<reflection_value>(item);
        if (descriptors.emplace(key, handle).second) descriptor_inputs[descriptor_type(item.category)].push_back(handle);
        return handle;
    }

    bound_expression template_registry::sequence_constant(const reflection_value& value) {
        auto array = std::make_shared<array_value>();
        array->reflection_sequence = true;
        array->elements.reserve(value.items.size());
        for (const auto& item : value.items) {
            if (is_descriptor(value.element)) array->elements.emplace_back(descriptor_handle(item));
            else array->elements.push_back(item.constant);
        }
        return {array_of(value.element), value_category::prvalue, constant_array{std::move(array)}};
    }

    bound_expression template_registry::reflection_sequence(file_semantics& caller, node_id site, reflection_value value) {
        auto result = sequence_constant(value);
        caller.record_reflection(site, std::move(value));
        return result;
    }

    bound_expression template_registry::project_descriptor(file_semantics& caller, node_id site, type_symbol receiver, std::string_view name, std::optional<symbol_id> function, source_span access_owner) {
        // A callback is type-checked even when its source is empty. Resolve
        // declaration-dependent properties only for an actual descriptor.
        const auto element = reflection_element(name);
        const bool callable = receiver == reflected_function || receiver == reflected_method || receiver == reflected_constructor;
        type_symbol result = error;
        if (name == "annotations" && receiver != reflected_lifetime) result = array_of(element);
        else if (name == "name" && receiver != reflected_lifetime) result = string;
        else if (name == "declaring_type" && (receiver == reflected_field || receiver == reflected_lifetime || receiver == reflected_method || receiver == reflected_constructor)) result = reflected_type;
        else if (name == "visibility" && (callable || receiver == reflected_field)) result = string;
        else if (name == "parameters" && callable) result = array_of(element);
        else if (name == "return_type" && callable) result = reflected_type;
        else if (name == "is_virtual" && receiver == reflected_method) result = boolean;
        else if (name == "is_static" && (receiver == reflected_method || receiver == reflected_field)) result = boolean;
        else if (name == "type" && (receiver == reflected_field || receiver == reflected_parameter)) result = reflected_type;
        else if (name == "index" && (receiver == reflected_field || receiver == reflected_parameter)) result = usize_type;
        else if (name == "offset" && receiver == reflected_field) result = usize_type;
        else if ((name == "is_mutable" || name == "is_reference") && receiver == reflected_field) result = boolean;
        else if (name == "has_default" && receiver == reflected_parameter) result = boolean;
        else if (receiver == reflected_lifetime) {
            if (name == "is_implicit" || name == "is_defaulted" || name == "is_explicit" || name == "is_deleted" || name == "is_trivial") result = boolean;
        } else if (receiver == reflected_type) {
            if (element != error && element != reflected_function && element != reflected_parameter) result = array_of(element);
            else if (name == "kind" || name == "variant_name") result = string;
            else if (name == "base" || name == "element_type" || name == "underlying_type") result = reflected_type;
            else if (name == "copy_constructor" || name == "move_constructor" || name == "destructor") result = reflected_lifetime;
            else if (name == "size" || name == "alignment" || name == "extent" || name == "bit_width" || name == "exponent_width") result = usize_type;
            else if (name == "is_scalar" || name == "is_struct" || name == "is_distinct" || name == "is_unsigned" || name == "is_polymorphic" ||
                name == "is_trivially_destructible" || name == "is_complete" || name == "has_base" || name == "has_storage" ||
                name == "has_fieldwise_constructor" || name == "contains_reference") result = boolean;
        }
        if (result == error) {
            caller.file.binding_diagnostics.push_back({caller.file.syntax.tree[site].span, caller.file.syntax.language(msg::reflection_operation)});
            return {};
        }
        if (const auto category = descriptor_kind(result)) caller.file.reflection_kinds.insert_or_assign(site.index, *category);
        if (is_array_type(result)) caller.file.reflection_kinds.insert_or_assign(site.index, name == "annotations" ? kind::annotations : kind::sequence);
        if (caller.probing() || !owners.contains(caller.file.scope.file_index) || &caller.file != &context.files[caller.file.scope.file_index]) return {result};
        // Operand rewriting can relocate this query. Keep the table with
        // the bound expression and drop the work when the file is rebound.
        auto results = std::make_shared<compilation_unit_result::reflection_query::table>();
        caller.file.reflection_queries[site.index].projections = results;
        projection_sites.push_back({caller.file.scope.file_index, site, receiver, std::string(name), function, access_owner, results});
        return {result};
    }

    void template_registry::bind_projections() {
        // A projection may introduce another descriptor, e.g. parameter.type.
        // Each site sees each declaration once, including later instantiations.
        if (projection_sites.empty() || binding_projections) return;
        binding_projections = true;
        struct reset {
            bool& active;
            ~reset() { active = false; }
        } guard{binding_projections};
        bool changed;
        do {
            changed = false;
            for (std::size_t i = 0; i < projection_sites.size(); ++i) {
                auto& site = projection_sites[i];
                const auto results = site.results.lock();
                if (!results) continue;
                auto& inputs = descriptor_inputs[site.receiver];
                auto& caller = owners.at(site.file)->semantics;
                auto& file = caller.file;
                const member_access_scope access{context, file, caller.source, site.function, site.access_owner};
                while (site.processed < inputs.size()) {
                    const auto descriptor = inputs[site.processed++]->descriptor;
                    auto visible = [&](const reflection_value& item) {
                        if (item.category == kind::field) return access.allows(context.declarations.native_definition(item.owner), item.index, descriptor->owner);
                        return access.allows(item.function, descriptor->owner);
                    };
                    const auto member = reflect(caller, site.node, *descriptor, site.property, visible, true);
                    if (member.type != error) results->emplace(descriptor->identity(), member.constant);
                    changed = true;
                }
            }
        } while (changed);
    }

    bound_expression template_registry::reflect(file_semantics& caller, node_id site, const reflection_value& descriptor, std::string_view property, const std::function<bool(const reflection_value&)>& visible, bool projecting) {
        const auto span = caller.file.syntax.tree[site].span;
        const auto owner = descriptor.owner;
        auto invalid = [&]() -> bound_expression {
            if (!projecting) caller.file.binding_diagnostics.push_back({ span, caller.file.syntax.language(msg::reflection_operation) });
            return {};
        };
        auto describe = [&](reflection_value value) -> bound_expression {
            if (value.sequence()) {
                value.element = reflection_element(property);
                if (projecting) return sequence_constant(value);
                return reflection_sequence(caller, site, std::move(value));
            }
            if (projecting) return {descriptor_type(value.category), value_category::prvalue, descriptor_handle(value)};
            caller.record_reflection(site, std::move(value));
            return { reflection };
        };
        auto type = [&](type_symbol value) { return describe({ kind::type, value }); };
        auto sequence = [&](std::vector<reflection_value> items) {
            return describe({ kind::sequence, owner, 0, {}, std::move(items) });
        };
        const auto& types = context.declarations;
        if (descriptor.category == kind::sequence || descriptor.category == kind::annotations) {
            if (property == "length") return number(descriptor.items.size());
            return invalid();
        }
        if (descriptor.category == kind::lifetime) {
            const auto operation = descriptor.operation;
            const auto* record = is_struct_type(owner) ? &types.native_definition(owner) : nullptr;
            const auto member = declaration_of(record, operation);
            if (property == "declaring_type") return type(owner);
            if (property == "is_implicit") return flag(member == special_member::implicit);
            if (property == "is_defaulted") return flag(member == special_member::defaulted);
            if (property == "is_explicit") return flag(operation == lifetime_operation::copy && record && record->explicit_copy);
            if (property == "is_deleted") {
                if (operation == lifetime_operation::copy) return flag(!types.can_copy(owner, true));
                if (operation == lifetime_operation::move) return flag(!types.can_move(owner));
                return flag(false);
            }
            if (property == "is_trivial") return flag(types.trivial_operation(owner, operation));
            return invalid();
        }
        if (property == "annotations") {
            reflection_value result{ kind::annotations };
            auto read = [&](std::size_t index, source_span name) {
                const auto& annotations = context.files[index].annotations;
                const auto found = annotations.find(name.offset);
                if (found == annotations.end()) return;
                for (const auto& annotation : found->second) {
                    auto& item = result.items.emplace_back(kind::type, annotation.type);
                    item.constant = annotation.arguments;
                }
            };
            if (descriptor.category == kind::type && is_enum_type(owner)) {
                const auto& record = types.definition(owner);
                const auto& syntax = context.files[record.file_index].syntax.tree[node_id{ record.node_index }];
                if (const auto* decl = std::get_if<enum_declaration>(&syntax.value)) read(record.file_index, decl->name);
            } else if (descriptor.category == kind::type || descriptor.category == kind::field || descriptor.implicit_constructor) {
                if (is_native_type(owner)) {
                    const auto& record = types.native_definition(owner);
                    const auto& syntax = context.files[record.file_index].syntax.tree[node_id{ record.node_index }];
                    if (const auto* decl = std::get_if<native_type_declaration>(&syntax.value)) {
                        if (descriptor.category == kind::type) read(record.file_index, decl->name);
                        else if (descriptor.category != kind::constructor && decl->fields && descriptor.index < decl->fields->size())
                            read(record.file_index, decl->fields->at(descriptor.index).name);
                    }
                }
            } else {
                const auto& fn = context.function_syntax(descriptor.function);
                if (descriptor.category == kind::parameter) read(descriptor.function.file_index, fn.parameters.at(descriptor.index).name);
                else if (fn.constructor == constructor_kind::none || fn.name.offset != fn.owner.offset)
                    read(descriptor.function.file_index, fn.name);
            }
            return describe(std::move(result));
        }
        if (descriptor.category == kind::type) {
            if (property == "name") return text(types.spelling(owner));
            const auto* native = is_native_type(owner) ? &types.native_definition(owner) : nullptr;
            if (property == "kind") return text(type_kind(types, owner));
            if (property == "variant_name") return text(types.is_variant(owner) ? types.enumerator_name(owner, 0) : std::string_view{});
            if (property == "is_scalar") return flag(owner == boolean || is_integer(owner) || types.floating_format(owner) || is_pointer(owner) ||
                is_function_pointer(owner) || is_enum_type(owner) || is_distinct_type(owner));
            if (property == "is_struct") return flag(type_kind(types, owner) == "struct");
            if (property == "has_fieldwise_constructor") {
                if (!native || type_kind(types, owner) != "struct" || native->base != error || native->incomplete || native->cpp_object) return flag(false);
                const auto& syntax = context.files[native->file_index].syntax.tree[node_id{ native->node_index }];
                const auto* decl = std::get_if<native_type_declaration>(&syntax.value);
                return flag(decl && decl->fieldwise_constructor);
            }
            if (property == "is_distinct") return flag(is_distinct_type(owner));
            if (property == "is_unsigned") return flag(is_unsigned_integer(owner));
            if (property == "bit_width" && is_integer(owner)) return number(integer_width(owner));
            if (property == "bit_width" || property == "exponent_width") {
                if (const auto format = types.floating_format(owner))
                    return number(property == "bit_width" ? format->width : format->exponent);
            }
            if (property == "is_polymorphic") return flag(native && native->polymorphic);
            if (property == "has_base") return flag(native && native->base != error);
            if (property == "is_trivially_destructible") return flag(owner != void_type && !types.incomplete(owner) && (!native || (!native->recursive && !native->invalid_layout)) && types.trivial_operation(owner, lifetime_operation::destroy));
            if (property == "contains_reference") return flag(types.contains_reference(owner));
            if (property == "has_storage") return flag(types.value_layout(owner).size != 0);
            if (property == "is_complete") return flag(!types.incomplete(owner) && (!native || (!native->recursive && !native->invalid_layout)));
            if (property == "underlying_type") {
                if (is_distinct_type(owner)) return type(types.representation(owner));
                if (is_enum_type(owner)) return type(integer);
                return invalid();
            }
            if (property == "element_type") {
                if (is_pointer(owner)) return type(pointee(owner));
                if (is_fixed_array(owner)) return type(fixed_element(owner));
                if (is_optional(owner) || is_array_type(owner)) return type(element_type(owner));
                return invalid();
            }
            if (property == "extent" && is_fixed_array(owner)) return number(fixed_length(owner));
            if (property == "copy_constructor" || property == "move_constructor" || property == "destructor") {
                if (owner == void_type || types.incomplete(owner) || (native && (native->recursive || native->invalid_layout))) return invalid();
                reflection_value item{ kind::lifetime, owner };
                if (property == "move_constructor") item.operation = lifetime_operation::move;
                if (property == "destructor") item.operation = lifetime_operation::destroy;
                return describe(std::move(item));
            }
            if (property == "size" || property == "alignment") {
                const auto layout = types.value_layout(owner);
                if (!layout.size) return invalid();
                return number(property == "size" ? layout.size : layout.alignment);
            }
            std::vector<reflection_value> items;
            const bool all = property.starts_with("all_");
            if (all) property.remove_prefix(4);
            const bool functions = property == "methods" || property == "constructors";
            if (property == "variants") {
                if (types.is_data_enum(owner))
                    for (const auto& field : native->fields) items.emplace_back(kind::type, field.second);
                return sequence(std::move(items));
            }
            if (property == "template_arguments") {
                const auto append = [&](const auto& arguments) {
                    for (const auto& input : arguments) {
                        auto& item = items.emplace_back(kind::type, input.type);
                        item.constant = input.value;
                    }
                };
                if (native) append(native->type_arguments);
                else if (is_distinct_type(owner)) append(types.distinct_definition(owner).type_arguments);
                return sequence(std::move(items));
            }
            if (!is_native_type(owner)) {
                if (property == "fields" || functions || property == "interfaces") return sequence({});
                return invalid();
            }
            // Resolving a template method can append records to the index.
            const auto record = types.native_definition(owner);
            if (property == "base" && record.base != error) return type(record.base);
            if (property == "interfaces") {
                for (const auto interface : record.implemented_interfaces) items.push_back({ kind::type, interface });
                return sequence(std::move(items));
            }
            auto add = [&](reflection_value item) {
                if (all || visible(item)) items.push_back(std::move(item));
            };
            if (property == "fields") {
                std::vector<type_symbol> bases;
                for (auto base = owner; base != error; base = types.native_definition(base).base) bases.push_back(base);
                for (auto it = bases.rbegin(); it != bases.rend(); ++it) {
                    const auto& parent = types.native_definition(*it);
                    if (parent.erased() || parent.cpp_object || !parent.variants.empty()) continue;
                    for (std::size_t i = 0; i < parent.fields.size(); ++i)
                        if (!parent.properties.contains(parent.fields[i].first)) add({ kind::field, *it, i });
                }
                return sequence(std::move(items));
            }
            if (!functions) return invalid();
            if (record.object) return sequence({});
            const bool constructors = property == "constructors";
            // The same effective groups drive ordinary lookup. Looking at
            // each ancestor's declarations here would repeat overridden slots.
            const auto group = context.methods.find(owner);
            if (!constructors && group != context.methods.end()) {
                for (const auto& [name, overloads] : group->second) {
                    for (const auto id : overloads) {
                        if (!context.function_syntax(id).accessor_name.empty()) continue;
                        const auto& fn = signature(context, id);
                        const auto receiver = std::get<parameter_symbol>(context[fn.parameters.front()].value).type;
                        add({ kind::method, receiver, 0, id });
                    }
                }
            }
            // A generic interface default is instantiated at the call site,
            // so it has no slot in the virtual method groups above.
            if (!constructors && !defaults.empty()) {
                std::set<type_symbol> seen;
                std::vector<type_symbol> pending{ owner };
                while (!pending.empty()) {
                    const auto current = pending.back();
                    pending.pop_back();
                    if (!seen.insert(current).second) continue;
                    const auto& parent = types.native_definition(current);
                    if (parent.base != error) pending.push_back(parent.base);
                    pending.insert(pending.end(), parent.implemented_interfaces.begin(), parent.implemented_interfaces.end());
                    if (!parent.is_interface) continue;
                    const auto prefix = method_key(parent.name, "");
                    for (auto it = defaults.lower_bound(prefix); it != defaults.end() && it->first.starts_with(prefix); ++it) {
                        const auto& method = it->second->declaration;
                        const auto name = method.name.text(method.owner->semantics.source);
                        const auto selected = find_defaults(caller, owner, name);
                        if (std::ranges::contains(selected, it->second, &default_match::method))
                            add({ kind::method, current, 0, method.id });
                    }
                }
            }
            bool declared = false;
            for (auto base = owner; base != error;) {
                const auto parent = types.native_definition(base);
                const auto& file = context.files[parent.file_index];
                const auto* declaration = std::get_if<native_type_declaration>(&file.syntax.tree[node_id{ parent.node_index }].value);
                if (!declaration) break;
                const auto prefix = method_key(parent.name, "");
                const auto offset = declaration->name.offset;
                const auto parameters = declaration->patterns.size();
                for (auto it = context.functions.lower_bound(prefix); it != context.functions.end() && it->first.starts_with(prefix); ++it) {
                    const auto id = it->second;
                    if (id.file_index != parent.file_index || file.function_arguments.contains(id.index)) continue;
                    const auto& syntax = context.function_syntax(id);
                    if (syntax.owner.offset != offset || !syntax.accessor_name.empty() || syntax.extension || syntax.destructor || syntax.interface_default || syntax.template_origin ||
                        syntax.overloaded_operator != token_kind::bad_token || syntax.patterns.size() < parameters) continue;
                    // Method parameters are supplied at invoke, independently
                    // of the arguments already fixed by the enclosing type.
                    if (syntax.patterns.size() > parameters) {
                        if (!constructors && syntax.constructor == constructor_kind::none) add({ kind::method, base, 0, id });
                        continue;
                    }
                    if (constructors) {
                        if (syntax.constructor == constructor_kind::none || syntax.constructor == constructor_kind::field_defaults) continue;
                        declared = true;
                    } else {
                        if (syntax.constructor != constructor_kind::none || (syntax.has_receiver() && group != context.methods.end())) continue;
                    }
                    const auto member = concrete_method(caller, span, base, id);
                    if (member) add({ constructors ? kind::constructor : kind::method, base, 0, *member });
                }
                if (constructors) break;
                base = parent.base;
            }
            if (constructors && !declared && !record.is_interface && !record.abstract && record.variants.empty() && !record.opaque_class) {
                // An inaccessible field with a default can be omitted. If the
                // field is required, no ordinary field-wise call is possible.
                if (!all && !record.fields.empty()) {
                    const auto& node = context.files[record.file_index].syntax.tree[node_id{ record.node_index }];
                    const auto* syntax = std::get_if<native_type_declaration>(&node.value);
                    for (std::size_t i = 0; i < record.fields.size(); ++i) {
                        if (visible({ kind::field, owner, i })) continue;
                        if (!syntax || !syntax->fields || i >= syntax->fields->size() || !syntax->fields->at(i).initializer)
                            return sequence({});
                    }
                }
                items.push_back({ kind::constructor, owner, 0, {}, {}, true });
            }
            return sequence(std::move(items));
        }

        if (descriptor.category == kind::field || (descriptor.implicit_constructor && descriptor.category == kind::parameter)) {
            const auto& record = types.native_definition(owner);
            const auto index = descriptor.index;
            const auto& [name, field] = record.fields.at(index);
            if (property == "index") return number(index);
            if (property == "name") return text(name);
            if (property == "type") return type(field);
            if (property == "declaring_type") return type(owner);
            if (property == "is_static") return flag(false);
            if (descriptor.category == kind::field && property == "is_reference") return flag(record.reference(index));
            if (descriptor.category == kind::field && property == "offset" && is_struct_type(owner)) {
                const auto layout = types.layout_of(owner);
                if (index >= layout.offsets.size()) return invalid();
                return number(layout.offsets[index]);
            }
            if (property == "has_default") {
                const auto& syntax = context.files[record.file_index].syntax.tree[node_id{ record.node_index }];
                const auto* decl = std::get_if<native_type_declaration>(&syntax.value);
                return flag(decl && decl->fields && index < decl->fields->size() && decl->fields->at(index).initializer.has_value());
            }
            if (property == "is_mutable") return flag(index < record.access.size() &&
                (record.access[index] == field_access::var || record.access[index] == field_access::mut_var || record.access[index] == field_access::mut_ref));
            if (property == "visibility") return visibility(index < record.visibility.size() ? record.visibility[index] : member_visibility::public_);
            return invalid();
        }

        const auto id = descriptor.function;
        if (descriptor.implicit_constructor) {
            if (property == "visibility") return visibility(member_visibility::public_);
            if (property == "name") return text(types.spelling(owner));
            if (property == "declaring_type" || property == "return_type") return type(owner);
            if (property != "parameters") return invalid();
            std::vector<reflection_value> items;
            const auto& record = types.native_definition(owner);
            for (std::size_t i = 0; i < record.fields.size(); ++i) items.push_back({ kind::parameter, owner, i, {}, {}, true });
            return sequence(std::move(items));
        }
        const auto& fn = signature(context, id);
        const auto& syntax = context.function_syntax(id);
        auto signature_type = [&](type_symbol resolved, std::optional<source_span> annotation) {
            if (resolved != error) return type(resolved);
            if (syntax.patterns.empty() || !owners.contains(id.file_index)) return invalid();
            if (!annotation) return syntax.deduce_result ? invalid() : type(void_type);
            const auto& definition = owners.at(id.file_index)->semantics;
            const auto name = path_name(annotation->text(definition.source));
            substitutions bindings;
            bool ambiguous = false;
            if (syntax.interface_default) {
                auto candidates = find_defaults(caller, owner, syntax.name.text(definition.source));
                const auto selected = std::ranges::find_if(candidates, [id](const auto& m) { return m.method->declaration.id == id; });
                if (selected == candidates.end()) return invalid();
                bindings = std::move(selected->types);
            } else {
                const auto args = receiver_arguments(owner);
                const auto family = families.find(context.template_key(id));
                if (family == families.end() || !family->second.primary) return invalid();
                auto patterns = family->second.primary->patterns;
                if (patterns.size() < args.size()) return invalid();
                patterns.resize(args.size());
                if (!matches(patterns, args, &bindings)) return invalid();
            }
            const auto actual = bindings.resolve(definition, name, ambiguous);
            if (actual == error || ambiguous) return invalid();
            return type(actual);
        };
        if (descriptor.category == kind::parameter) {
            const auto& symbol = context[fn.parameters.at(descriptor.index)];
            if (property == "index") return number(descriptor.index);
            if (property == "name") return text(symbol.name);
            if (property == "type") return signature_type(std::get<parameter_symbol>(symbol.value).type, syntax.parameters.at(descriptor.index).type);
            if (property == "has_default") return flag(syntax.parameters.at(descriptor.index).default_value.has_value() || fn.inherited_defaults.contains(descriptor.index));
            return invalid();
        }
        if (property == "declaring_type" && descriptor.category != kind::function) return type(owner);
        if (property == "name") {
            if (owners.contains(id.file_index)) return text(syntax.name.text(owners.at(id.file_index)->semantics.source));
            if (descriptor.category == kind::function) return text(short_name(context[id].name));
            const auto prefix = method_key(types.native_definition(owner).name, "");
            auto name = std::string_view(context[id].name);
            if (name.starts_with(prefix)) name.remove_prefix(prefix.size());
            return text(name.substr(0, name.find('$')));
        }
        if (property == "visibility") return visibility(syntax.visibility);
        if (property == "is_virtual" && descriptor.category != kind::function) return flag(syntax.modifiers.dispatch() || fn.virtual_slot || (types.native_definition(owner).is_interface && syntax.patterns.empty() && !syntax.is_static));
        if (property == "is_static") return flag(syntax.is_static);
        if (property == "return_type") return signature_type(fn.return_type, syntax.return_type);
        if (property == "parameters") {
            std::vector<reflection_value> items;
            for (std::size_t i = syntax.has_receiver(); i < fn.parameters.size(); ++i) items.push_back({ kind::parameter, owner, i, id });
            return sequence(std::move(items));
        }
        return invalid();
    }
}
