#include <code_analysis/binding/templates.h>
#include <messages.h>

namespace mamba::detail {
    using enum type_symbol;

    namespace {
        function_symbol& signature(compilation_context& context, symbol_id id) {
            return std::get<function_symbol>(context.files[id.file_index].symbols[id.index].value);
        }

        type_symbol receiver_type(compilation_context& context, symbol_id id) {
            return std::get<parameter_symbol>(context[signature(context, id).parameters.front()].value).type;
        }

        void register_dispatch(function_symbol& base, type_symbol type, symbol_id method) {
            if (std::ranges::any_of(base.dispatch_targets, [&](const auto& e) { return e.first == type; })) return;
            base.dispatch_targets.emplace_back(type, method);
        }

        bool covers(member_visibility access, member_visibility inherited) {
            using enum member_visibility;
            return access == inherited || access == public_ || inherited == private_ ||
                (access == protected_internal && inherited != public_) ||
                (inherited == private_protected && access != private_);
        }
    }

    void template_registry::resolve_bases(file_semantics& owner, const substitutions& values, const native_type_declaration& decl, type_symbol type) {
        auto& types = context.declarations;
        auto& file = owner.file;
        auto report = [&](source_span site, auto key, auto... args) {
            file.binding_diagnostics.push_back(binding_diagnostic::at(site, file.syntax.language, key, args...));
        };
        std::set<std::string> seen;
        for (const auto bound : decl.interfaces) {
            const auto name = path_name(bound.text(owner.source));
            bool ambiguous = false;
            const auto spec = file.scope.lookup(interfaces, name.substr(0, name.find('<')), ambiguous);
            if (!seen.insert(name).second) {
                report(bound, msg::duplicate_declaration, name);
                continue;
            }
            if (spec != interfaces.end() && spec->second.declaration->structural) {
                if (decl.is_interface) report(bound, msg::invalid_base, name);
                continue;
            }
            const auto base = values.resolve(owner, name, ambiguous);
            if (base == error || ambiguous) {
                report(bound, ambiguous ? msg::ambiguous_name : msg::unknown_type, name);
                continue;
            }
            if (!is_native_type(base)) {
                report(bound, msg::invalid_base, name);
                continue;
            }
            auto& parent = types.mutable_definition(base);
            auto& record = types.mutable_definition(type);
            if (parent.object || parent.incomplete || parent.opaque_class || parent.is_union || !parent.variants.empty() || record.is_union) {
                report(bound, msg::invalid_base, name);
            } else if (types.subtype(base, type)) {
                report(bound, msg::inheritance_cycle, name);
            } else if (parent.is_interface) {
                if (record.has_derived && is_struct_type(type)) record.polymorphic = true;
                if (std::ranges::contains(record.implemented_interfaces, base)) report(bound, msg::duplicate_declaration, name);
                else record.implemented_interfaces.push_back(base);
            } else if (record.is_interface) {
                report(bound, msg::invalid_base, name);
            } else if (is_class_type(base) != is_class_type(type)) {
                report(bound, msg::mixed_inheritance);
            } else if (record.base != error) {
                report(bound, msg::multiple_bases);
            } else if (parent.final_) {
                report(bound, msg::final_base, name);
            } else {
                record.base = base;
                parent.has_derived = true;
                record.layout = {};
                if (is_struct_type(type)) {
                    record.polymorphic |= parent.polymorphic || !parent.implemented_interfaces.empty();
                    if (record.polymorphic) {
                        for (auto root = base; root != error; root = types.native_definition(root).base) {
                            auto& ancestor = types.mutable_definition(root);
                            ancestor.polymorphic = true;
                            ancestor.layout = {};
                        }
                    }
                }
            }
        }
        const auto base = types.native_definition(type).base;
        if (!decl.initialized_base) {
            if (base != error) report(decl.name, msg::missing_base_constructor);
        } else if (base == error) report(decl.name, msg::invalid_super);
        else if (decl.initialized_base->length) {
            bool ambiguous = false;
            if (values.resolve(owner, path_name(decl.initialized_base->text(owner.source)), ambiguous) != base)
                report(*decl.initialized_base, msg::invalid_super);
        }
    }

    bool template_registry::overrides(symbol_id method, symbol_id inherited, bool check_result) const {
        const auto& fn = signature(context, method);
        const auto& base = signature(context, inherited);
        const auto& impl = context.function_syntax(method);
        const auto& contract = context.function_syntax(inherited);
        if (fn.parameters.size() != base.parameters.size()) return false;
        for (std::size_t i = 1; i < fn.parameters.size(); ++i) {
            const auto& target = context[fn.parameters[i]];
            const auto& source = context[base.parameters[i]];
            const auto& p = std::get<parameter_symbol>(target.value);
            const auto& q = std::get<parameter_symbol>(source.value);
            if (p.type != q.type || target.scalar != source.scalar || p.view_type != q.view_type ||
                p.borrow != q.borrow || p.reference != q.reference || p.inline_block != q.inline_block ||
                p.requires_constant != q.requires_constant) return false;
        }
        if (!check_result) return true;
        return context.declarations.reference_conversion(fn.return_type, base.return_type) && context[method].scalar == context[inherited].scalar &&
            impl.result_reference == contract.result_reference && (impl.result_reference != borrow_kind::mut || fn.return_type == base.return_type) &&
            covers(impl.visibility, contract.visibility) && impl.unsafe_call == contract.unsafe_call &&
            (contract.receiver_access != borrow_kind::view || impl.receiver_access != borrow_kind::mut) &&
            !impl.has_constant_parameters() && impl.evaluation != evaluation_policy::immediate;
    }

    void template_registry::register_override(symbol_id method, symbol_id inherited, type_symbol type) {
        if (method == inherited) return;
        auto& fn = signature(context, method);
        auto& base = signature(context, inherited);
        if (!std::ranges::contains(fn.overrides, inherited)) {
            fn.overrides.push_back(inherited);
            for (std::size_t i = 1; i < base.parameters.size(); ++i) {
                const auto& contract = context.function_syntax(inherited);
                if (contract.parameters[i].default_value) fn.inherited_defaults.emplace(i, inherited);
                else if (const auto it = base.inherited_defaults.find(i); it != base.inherited_defaults.end())
                    fn.inherited_defaults.emplace(i, it->second);
            }
        }
        register_dispatch(base, type, method);
    }

    void template_registry::bind_hierarchy(type_symbol type) {
        auto& types = context.declarations;
        if (!is_native_type(type) || complete_hierarchies.contains(type) || resolving_hierarchies.contains(type)) return;
        // Instantiating a method can publish additional records and relocate native_types.
        const auto record = types.native_definition(type);
        if (record.object || record.closure_environment || !owners.contains(record.file_index)) return;
        if (!record.hierarchy() && !record.abstract && !record.is_interface && record.implemented_interfaces.empty()) return;
        auto& owner = owners.at(record.file_index)->semantics;
        auto& file = owner.file;
        const auto* syntax = std::get_if<native_type_declaration>(&file.syntax.tree[node_id{ record.node_index }].value);
        if (!syntax) return;
        const auto site = syntax->name;
        const auto receiver_parameters = syntax->patterns.size();
        resolving_hierarchies.insert(type);
        auto report = [&](source_span span, auto key, auto... args) {
            file.binding_diagnostics.push_back(binding_diagnostic::at(span, file.syntax.language, key, args...));
        };
        auto& groups = context.methods[type];
        auto& templates = context.method_templates[type];
        auto& table = context.virtual_tables[type];
        if (record.base != error) {
            bind_hierarchy(record.base);
            groups = context.methods[record.base];
            templates = context.method_templates[record.base];
            table = context.virtual_tables[record.base];
            if (types.native_definition(record.base).polymorphic) types.mutable_definition(type).polymorphic = true;
            for (std::size_t i = 0; i < record.fields.size(); ++i) {
                const auto& name = record.fields[i].first;
                if (types.field_owner(record.base, name) != error)
                    report(syntax->fields->at(i).name, msg::hidden_field, name);
            }
        }
        for (const auto contract : record.implemented_interfaces) {
            bind_hierarchy(contract);
            for (const auto& [name, methods] : context.methods[contract]) {
                for (const auto id : methods) {
                    auto& inherited = groups[name];
                    if (!std::ranges::contains(inherited, id)) inherited.push_back(id);
                }
            }
        }
        const auto inherited = groups;
        std::vector<symbol_id> own;
        const auto prefix = method_key(record.name, "");
        for (auto it = context.functions.lower_bound(prefix); it != context.functions.end() && it->first.starts_with(prefix); ++it) {
            const auto id = it->second;
            const auto& fn = context.function_syntax(id);
            if (!fn.has_receiver() || fn.extension || fn.destructor || fn.interface_default || fn.template_origin || file.function_arguments.contains(id.index) ||
                id.file_index != record.file_index || fn.owner.offset != site.offset) continue;
            if (fn.method_template() && fn.overloaded_operator == token_kind::bad_token) {
                const auto name = std::string(method_name(fn, owner.source));
                auto& overloads = templates[name];
                if (std::ranges::contains(overloads, id)) continue;
                if (std::ranges::any_of(overloads, [&](auto parent) {
                        if (parent.file_index == id.file_index && context.function_syntax(parent).owner.offset == fn.owner.offset) return false;
                        return inherited_signature(type, parent) == inherited_signature(type, id);
                    })) report(fn.name, msg::hidden_method, name);
                overloads.push_back(id);
            } else if (fn.patterns.size() == receiver_parameters) own.push_back(id);
        }
        for (const auto primary : own) {
            const auto method = concrete_method(owner, site, type, primary);
            if (!method) continue;
            const auto id = *method;
            const auto& fn = context.function_syntax(id);
            const auto name = std::string(method_name(fn, owner.source));
            auto& resolved = signature(context, id);
            auto& overloads = groups[name];
            bool matched = false;
            if (const auto found = inherited.find(name); found != inherited.end()) {
                for (const auto parent : found->second) {
                    if (!overrides(id, parent, false)) continue;
                    const auto& base = context.function_syntax(parent);
                    if (!base.modifiers.dispatch()) {
                        report(fn.name, msg::hidden_method, name);
                        continue;
                    }
                    matched = true;
                    if (base.modifiers.final_) report(fn.name, msg::final_override, name);
                    else if (!fn.modifiers.override_) {
                        report(fn.name, msg::missing_override, name);
                        if (id.file_index == file.scope.file_index && !fn.modifiers.dispatch())
                            file.binding_diagnostics.back().detail = binding_diagnostic::missing_override{resolved.declaration};
                    } else if (!overrides(id, parent, true) || std::ranges::any_of(fn.parameters, [](const auto& p) { return p.default_value.has_value(); }))
                        report(fn.name, msg::incompatible_override, name);
                    else register_override(id, parent, type);
                    std::erase(overloads, parent);
                    for (std::size_t slot = 0; slot < table.size(); ++slot) {
                        if (table[slot] != parent) continue;
                        table[slot] = id;
                        if (!resolved.virtual_slot) resolved.virtual_slot = slot;
                    }
                }
            }
            if (!matched && fn.modifiers.override_) {
                report(fn.name, msg::no_override, name);
                if (id.file_index == file.scope.file_index && !fn.modifiers.final_ && !fn.modifiers.abstract)
                    file.binding_diagnostics.back().detail = binding_diagnostic::source_problem{binding_diagnostic::source_problem::no_override, resolved.declaration};
            }
            if (fn.modifiers.dispatch() && !record.is_interface && !resolved.virtual_slot) {
                resolved.virtual_slot = table.size();
                table.push_back(id);
            }
            overloads.push_back(id);
        }
        for (auto& [name, methods] : groups) {
            // A concrete inherited implementation takes precedence over defaults.
            const auto candidates = methods;
            for (const auto id : candidates) {
                const auto contract = receiver_type(context, id);
                if (!types.erased(contract)) continue;
                for (const auto witness : candidates) {
                    if (witness == id || !overrides(witness, id, true)) continue;
                    const auto source = receiver_type(context, witness);
                    if (!types.erased(source) || types.subtype(source, contract) ||
                        (context.function_syntax(id).modifiers.abstract && !context.function_syntax(witness).modifiers.abstract)) {
                        std::erase(methods, id);
                        break;
                    }
                }
            }
            if (record.abstract || record.is_interface) continue;
            for (auto id : methods) {
                if (context.function_syntax(id).modifiers.abstract) {
                    report(site, msg::missing_abstract, record.name, name);
                    file.binding_diagnostics.back().detail = binding_diagnostic::unimplemented_method{id};
                    break;
                }
                if (!types.erased(receiver_type(context, id))) continue;
                if (std::ranges::any_of(methods, [&](auto other) { return other != id && overrides(id, other, false); })) {
                    report(site, msg::interface_conflict, name);
                    break;
                }
            }
        }
        resolving_hierarchies.erase(type);
        complete_hierarchies.insert(type);
        for (const auto other : complete_hierarchies) {
            if (record.is_interface) bind_witnesses(other, type);
            else if (!record.abstract) bind_witnesses(type, other);
        }
    }

    void template_registry::bind_witnesses(type_symbol type, type_symbol contract) {
        const auto& types = context.declarations;
        if (types.erased(type) || types.native_definition(type).abstract || !types.erased(contract)) return;
        const auto declared = types.implemented_interface(type, contract);
        if (declared == error) return;
        const auto& groups = context.methods.at(type);
        const auto& declared_groups = context.methods.at(declared);
        for (const auto& [name, requirements] : context.methods.at(contract)) {
            const auto implementations = groups.find(name);
            const auto declarations = declared_groups.find(name);
            if (implementations == groups.end() || declarations == declared_groups.end()) continue;
            for (const auto requirement : requirements) {
                // Variance changes the interface seen by the caller. Resolve the
                // same declaration in the implemented instance before matching.
                auto original = requirement;
                if (declared != contract) {
                    const auto& methods = declarations->second;
                    const auto source = context.function_source(requirement);
                    const auto found = std::ranges::find_if(methods, [&](symbol_id candidate) {
                        return context.function_source(candidate) == source;
                    });
                    if (found == methods.end()) continue;
                    original = *found;
                }
                for (const auto witness : implementations->second) {
                    if (context.function_syntax(witness).modifiers.abstract || !overrides(witness, original, true)) continue;
                    register_override(witness, original, type);
                    if (original != requirement) register_dispatch(signature(context, requirement), type, witness);
                    break;
                }
            }
        }
    }
}
