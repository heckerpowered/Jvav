#include <code_analysis/binding/templates.h>
#include <messages.h>

namespace mamba::detail {
    using enum type_symbol;

    namespace {
        // Keep nested record arguments together, including a comma inside a callback.
        std::vector<std::string_view> arguments_of(std::string_view name) {
            std::vector<std::string_view> args;
            const auto open = name.find('<');
            if (open == name.npos || !name.ends_with('>')) return args;
            name = name.substr(open + 1, name.size() - open - 2);
            std::size_t first = 0, depth = 0;
            for (std::size_t i = 0; i < name.size(); ++i) {
                if (name[i] == '<' || name[i] == '(') ++depth;
                if ((name[i] == ')' || (name[i] == '>' && i && name[i - 1] != '-')) && depth) --depth;
                if (!depth && name[i] == ',') {
                    args.push_back(name.substr(first, i - first));
                    first = i + 1;
                }
            }
            args.push_back(name.substr(first));
            return args;
        }

        bool unify(substitutions& types, std::string_view name, type_symbol type) {
            if (type == error) return false;
            const auto [it, fresh] = types.types.emplace(name, type);
            return fresh || it->second == type;
        }

        type_symbol resolve(const file_semantics& owner, const substitutions& types, std::string_view name) {
            bool ambiguous = false;
            const auto type = types.resolve(owner, name, ambiguous);
            return ambiguous ? error : type;
        }

        substitutions record_types(const file_semantics& owner, const native_type_declaration& decl, type_symbol type) {
            substitutions result;
            const auto args = owner.file.record_arguments.find(type);
            if (args == owner.file.record_arguments.end()) return result;
            for (std::size_t i = 0; i < std::min(args->second.size(), decl.patterns.size()); ++i) {
                const auto name = decl.patterns[i].spelling.text(owner.source);
                const auto& arg = args->second[i];
                if (std::holds_alternative<std::monostate>(arg.value)) result.types.emplace(name, arg.type);
                else result.values.emplace(name, bound_expression{ arg.type, value_category::prvalue, arg.value });
                if (arg.scalar) result.scalars.emplace(name, *arg.scalar);
                if (arg.read_only) result.view_types.emplace(name);
            }
            return result;
        }

        const function_type_syntax* callback(const file_semantics& owner, const function_declaration& fn) {
            if (fn.parameters.size() != 2 || !fn.parameters.back().inline_block) return nullptr;
            for (const auto& type : owner.file.syntax.tree.function_types)
                if (type.span.offset == fn.parameters.back().type.offset && type.parameters.size() == 1) return &type;
            return nullptr;
        }
    }

    bool template_registry::check_interface(file_semantics& owner, const substitutions& values,
                                            type_symbol type, source_span bound) {
        const auto text = path_name(bound.text(owner.source));
        bool ambiguous = false;
        const auto found = owner.file.scope.lookup(interfaces, text.substr(0, text.find('<')), ambiguous);
        if (found == interfaces.end() || ambiguous) return false;
        const auto& entry = found->second;
        const auto args = arguments_of(text);
        if (!args.empty() && args.size() != entry.declaration->patterns.size()) return false;
        substitutions expected;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto name = entry.declaration->patterns[i].spelling.text(entry.owner->semantics.source);
            if (!unify(expected, name, resolve(owner, values, args[i]))) return false;
        }
        bool explicit_match = false;
        return implements(entry, type, expected, explicit_match);
    }

    void template_registry::validate_implementations(type_symbol type) {
        const auto& record = context.declarations.native_definition(type);
        if (!owners.contains(record.file_index)) return;
        auto& owner = owners.at(record.file_index)->semantics;
        const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[{ record.node_index }].value);
        if (decl.interfaces.empty()) return;
        const auto types = record_types(owner, decl, type);
        std::set<std::string> seen;
        for (const auto bound : decl.interfaces) {
            const auto name = path_name(bound.text(owner.source));
            const auto base = name.substr(0, name.find('<'));
            bool ambiguous = false;
            const auto found = owner.file.scope.lookup(interfaces, base, ambiguous);
            if (found == interfaces.end()) {
                owner.file.binding_diagnostics.push_back({ bound, owner.file.syntax.language(
                    ambiguous ? msg::ambiguous_name : msg::unknown_type, base) });
            } else if (!seen.insert(found->first).second) {
                owner.file.binding_diagnostics.push_back({ bound, owner.file.syntax.language(msg::duplicate_declaration, base) });
            } else if (!check_interface(owner, types, type, bound)) {
                owner.file.binding_diagnostics.push_back({ bound, owner.file.syntax.language(
                    msg::interface_mismatch, context.declarations.spelling(type), name) });
            }
        }
    }

    bool template_registry::implements(const interface_entry& entry, type_symbol type,
                                       substitutions& types, bool& explicit_match) {
        const auto& decl = *entry.declaration;
        const auto& spec = entry.owner->semantics;
        const auto key = std::pair{ &decl, type };
        if (type == error || matching.size() >= 64 || std::ranges::contains(matching, key)) return false;
        matching.push_back(key);
        struct guard {
            decltype(matching)& stack;
            ~guard() { stack.pop_back(); }
        } pop{ matching };
        types.types.emplace("Self", type);
        explicit_match = false;
        const bool indexed = is_array_type(type) || is_fixed_array(type) || context.declarations.span_pointer(type) != error;
        if (!indexed && !is_class_type(type) && !is_struct_type(type)) return false;
        // Resolving a dependent return type may append a new native record.
        const auto* record = is_array_type(type) || is_fixed_array(type) ? nullptr : &context.declarations.native_definition(type);
        const auto record_name = record ? record->name : std::string{};
        if (record && !owners.contains(record->file_index)) return false;
        auto& owner = record ? owners.at(record->file_index)->semantics : entry.owner->semantics;
        const native_type_declaration empty{};
        const auto& syntax = record ? std::get<native_type_declaration>(owner.file.syntax.tree[{ record->node_index }].value) : empty;
        const auto actual = record_types(owner, syntax, type);
        for (const auto bound : syntax.interfaces) {
            const auto text = path_name(bound.text(owner.source));
            bool ambiguous = false;
            const auto found = owner.file.scope.lookup(interfaces, text.substr(0, text.find('<')), ambiguous);
            if (found == interfaces.end() || found->second.declaration != &decl) continue;
            explicit_match = true;
            const auto args = arguments_of(text);
            if (!args.empty() && args.size() != decl.patterns.size()) return false;
            for (std::size_t i = 0; i < args.size(); ++i)
                if (!unify(types, decl.patterns[i].spelling.text(spec.source), resolve(owner, actual, args[i]))) return false;
        }
        if (!decl.structural && !explicit_match) return false;

        auto match = [&](std::string_view name, type_symbol provided) {
            if (provided == error) return false;
            for (const auto& p : decl.patterns)
                if (p.spelling.text(spec.source) == name) return unify(types, name, provided);
            for (const auto& p : decl.associated)
                if (p.name.text(spec.source) == name) return unify(types, name, provided);
            return resolve(spec, types, name) == provided;
        };
        // Only declared members witness requirements. In particular, lookup
        // here never re-enters the search for a default implementation.
        for (const auto& required : decl.requirements) {
            const auto name = required.name.text(spec.source);
            const auto result = required.return_type ? path_name(required.return_type->text(spec.source)) : "void";
            if (indexed && name == "iterator" && required.parameters.empty()) {
                if (!match(result, indexed_iterator(type))) return false;
                continue;
            }
            if (context.declarations.vector_element(type) != error && name == "size" && required.parameters.empty()) {
                if (!match(result, usize_type)) return false;
                continue;
            }
            const auto method = method_key(record_name, name);
            std::vector<const function_declaration*> candidates;
            if (const auto group = context.overloads.find(method); group != context.overloads.end()) {
                for (const auto id : group->second) candidates.push_back(&context.function_syntax(id));
            } else if (const auto id = context.find_function(method)) {
                candidates.push_back(&context.function_syntax(*id));
            } else if (!published) {
                // Record constraints can be needed before the method index exists.
                const auto& tree = owner.file.syntax.tree;
                for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto* candidate = std::get_if<function_declaration>(&tree[node].value);
                    if (candidate && candidate->owner.length && !candidate->extension && !candidate->interface_default &&
                        candidate->owner.offset == syntax.name.offset && candidate->name.text(owner.source) == name)
                        candidates.push_back(candidate);
                }
            }
            auto satisfies = [&](const function_declaration& fn) {
                if (!fn.has_receiver() || fn.parameters.size() != required.parameters.size() + 1 ||
                    fn.patterns.size() != syntax.patterns.size() || fn.unsafe_call != required.unsafe_call ||
                    (required.declared_noexcept && !fn.declared_noexcept) || (required.declared_pure && !fn.declared_pure) ||
                    (required.receiver_access == borrow_kind::view && fn.receiver_access == borrow_kind::mut)) return false;
                for (std::size_t i = 0; i < required.parameters.size(); ++i) {
                    const auto& p = required.parameters[i];
                    const auto& q = fn.parameters[i + 1];
                    if (p.borrow != q.borrow || p.requires_constant != q.requires_constant || q.pack ||
                        !match(path_name(p.type.text(spec.source)), resolve(owner, actual, path_name(q.type.text(owner.source))))) return false;
                }
                return match(result, fn.return_type ? resolve(owner, actual, path_name(fn.return_type->text(owner.source))) : void_type);
            };
            if (candidates.size() == 1) {
                if (!satisfies(*candidates.front())) return false;
                continue;
            }
            // Associated types deduced by a rejected overload must not constrain
            // the next one. A requirement must identify a unique witness.
            const auto previous = types;
            std::optional<substitutions> selected;
            for (const auto* candidate : candidates) {
                types = previous;
                if (!satisfies(*candidate)) continue;
                if (selected) return false;
                selected = std::move(types);
            }
            if (!selected) return false;
            types = std::move(*selected);
        }
        for (const auto& assoc : decl.associated) {
            const auto it = types.types.find(assoc.name.text(spec.source));
            if (it == types.types.end()) return false;
            const auto bound = path_name(assoc.type.text(spec.source));
            bool ambiguous = false;
            const auto nested = spec.file.scope.lookup(interfaces, bound.substr(0, bound.find('<')), ambiguous);
            if (nested == interfaces.end() || ambiguous) return false;
            const auto& target = nested->second;
            const auto args = arguments_of(bound);
            if (args.size() != target.declaration->patterns.size()) return false;
            substitutions inner;
            auto formal = [&](std::size_t i) { return target.declaration->patterns[i].spelling.text(target.owner->semantics.source); };
            for (std::size_t i = 0; i < args.size(); ++i) {
                auto t = resolve(spec, types, args[i]);
                if (t != error) inner.types.emplace(formal(i), t);
            }
            bool declared = false;
            if (!implements(target, it->second, inner, declared)) return false;
            for (std::size_t i = 0; i < args.size(); ++i) {
                const auto value = inner.types.find(formal(i));
                if (value == inner.types.end() || !match(args[i], value->second)) return false;
            }
        }
        return std::ranges::all_of(decl.patterns, [&](const auto& p) { return types.types.contains(p.spelling.text(spec.source)); });
    }

    std::optional<template_registry::default_match> template_registry::find_default(
            file_semantics& caller, type_symbol receiver, std::string_view member, bool& ambiguous) {
        if ((is_class_type(receiver) || is_struct_type(receiver)) &&
            context.functions.contains(method_key(context.declarations.native_definition(receiver).name, member))) return {};
        std::optional<default_match> best;
        bool declared = false;
        for (const auto& [path, entry] : interfaces) {
            const auto method = defaults.find(method_key(path, member));
            if (method == defaults.end()) continue;
            substitutions types;
            bool direct = false;
            if (!implements(entry, receiver, types, direct)) continue;
            if (!direct) {
                if (declared) continue;
                const auto& scope = caller.file.scope;
                const auto local = interfaces.find(qualify(scope.name, short_name(path)));
                if (local != interfaces.end()) {
                    if (local->first != path) continue;
                } else if (!std::ranges::contains(scope.imports, entry.owner->semantics.file.scope.name)) {
                    continue;
                }
            }
            if (best && direct == declared) {
                ambiguous = true;
                continue;
            }
            declared = direct;
            ambiguous = false;
            best.emplace(method->second, std::move(types));
        }
        if (ambiguous) return {};
        return best;
    }

    void template_registry::index_defaults(file_semantics& caller) {
        if (defaults.empty()) return;
        std::set<std::string_view> names;
        for (const auto& [key, method] : defaults) names.insert(method.name.text(method.owner->semantics.source));
        std::set<type_symbol> types;
        for (const auto& expression : caller.file.expressions) {
            if (!expression) continue;
            const auto type = expression->type;
            if (is_struct_type(type) || is_class_type(type) || is_array_type(type) || is_fixed_array(type))
                types.insert(type);
        }
        for (const auto& symbol : caller.file.symbols) {
            if (const auto* param = std::get_if<parameter_symbol>(&symbol.value)) types.insert(param->type);
            if (const auto* variable = std::get_if<variable_symbol>(&symbol.value); variable && variable->type)
                types.insert(*variable->type);
        }
        for (auto type : types) {
            if (!is_struct_type(type) && !is_class_type(type) && !is_array_type(type) && !is_fixed_array(type)) continue;
            for (auto name : names) {
                bool ambiguous = false;
                if (auto found = find_default(caller, type, name, ambiguous))
                    caller.file.interface_methods[type].push_back(found->method.id);
            }
        }
    }

    type_symbol template_registry::block_input(file_semantics& caller, type_symbol receiver, source_span method) {
        bool ambiguous = false;
        auto found = find_default(caller, receiver, method.text(caller.source), ambiguous);
        if (!found) {
            caller.file.binding_diagnostics.push_back({ method, ambiguous ?
                caller.file.syntax.language(msg::ambiguous_name, method.text(caller.source)) :
                caller.file.syntax.language(msg::unknown_member, context.declarations.spelling(receiver), method.text(caller.source)) });
            return error;
        }
        const auto& owner = found->method.owner->semantics;
        const auto* type = callback(owner, context.function_syntax(found->method.id));
        const auto input = type ? resolve(owner, found->types, path_name(type->parameters.front().text(owner.source))) : error;
        if (input == error || input == void_type || is_fixed_array(input)) {
            caller.file.binding_diagnostics.push_back({ method, caller.file.syntax.language(msg::vector_iteration) });
            return error;
        }
        return input;
    }

    std::optional<symbol_id> template_registry::default_method(file_semantics& caller, type_symbol receiver,
            const call_expression& call, const substitutions* bindings, bool& ambiguous, bound_expression* probe) {
        const auto name = call.protocol_member.empty() ? call.name.text(caller.source) : call.protocol_member;
        auto found = find_default(caller, receiver, name, ambiguous);
        if (!found) return {};
        const auto& origin = found->method;
        auto& owner = origin.owner->semantics;
        auto& types = found->types;
        const auto& fn = context.function_syntax(origin.id);
        const auto* block = callback(owner, fn);
        if (bool(block) != iteration_instruction(call.instruction) || call.arguments.size() != fn.parameters.size() ||
            call.template_arguments.size() >= fn.patterns.size()) return {};
        types.types.emplace(fn.owner.text(owner.source), receiver);
        for (std::size_t i = 1; i < fn.patterns.size(); ++i) {
            const auto param = fn.patterns[i].spelling.text(owner.source);
            if (i <= call.template_arguments.size()) {
                const auto arg = template_type(caller, call.template_arguments[i - 1], bindings);
                if (!unify(types, param, arg.type)) return {};
            }
            for (std::size_t j = 1; j < fn.parameters.size(); ++j) {
                const auto span = block ? block->result : fn.parameters[j].type;
                if (span.text(owner.source) != param) continue;
                const auto* value = caller.file.expression_for(call.arguments[j]);
                if (!value || !unify(types, param, value->type)) return {};
            }
            if (!types.types.contains(param)) return {};
        }
        if (std::ranges::any_of(fn.parameters, &parameter::inline_block) && !block) return {};
        if (fn.constraint) {
            constraint_check check;
            if (!evaluate(owner, types, *fn.constraint, check)) return {};
        }
        if (block) {
            function_signature signature;
            signature.parameters.push_back(resolve(owner, types, path_name(block->parameters.front().text(owner.source))));
            signature.result = resolve(owner, types, path_name(block->result.text(owner.source)));
            const auto* body = caller.file.expression_for(call.arguments.back());
            if (!body || signature.parameters.front() == error || signature.parameters.front() == void_type ||
                signature.result == error || (signature.result != void_type && (signature.result != body->type || body->scalar))) return {};
            types.types.emplace(path_name(block->span.text(owner.source)), context.declarations.intern_signature(signature));
        }
        if (caller.probing()) {
            if (!probe || block) return {};
            for (std::size_t i = 1; i < fn.parameters.size(); ++i) {
                const auto* value = caller.file.expression_for(call.arguments[i]);
                const auto expected = resolve(owner, types, path_name(fn.parameters[i].type.text(owner.source)));
                if (!value || expected == error || value->type != expected) return {};
            }
            probe->type = fn.return_type ? resolve(owner, types, path_name(fn.return_type->text(owner.source))) : void_type;
            return origin.id;
        }
        auto key = context[origin.id].name + "$default";
        for (const auto& [param, type] : types.types)
            key += "$" + std::to_string(static_cast<std::size_t>(type));
        if (const auto it = default_instances.find(key); it != default_instances.end()) return it->second;
        if (count >= 4096) {
            caller.file.binding_diagnostics.push_back({ call.name, caller.file.syntax.language(msg::template_limit, name) });
            return {};
        }
        const auto id = origin.owner->declare_instance(origin.id, key, types);
        owner.file.instantiation_sites.emplace(id.index, instantiation_site{ caller.file.scope.file_index, call.name, active_instance });
        context.functions.emplace(key, id);
        default_instances.emplace(key, id);
        ++count;
        pending.push_back({ origin, id, std::move(types) });
        return id;
    }
}
