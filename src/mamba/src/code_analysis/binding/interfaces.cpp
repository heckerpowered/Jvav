#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/operators.h>
#include <messages.h>
#include "file_jobs.h"
#include "pattern_names.h"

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

        // Reuse the full specialization, including constant arguments,
        // distinct scalar identities and access through a view.
        bool capture_arguments(substitutions& result, std::span<const template_pattern> patterns, std::string_view source, std::span<const template_argument> arguments) {
            if (arguments.size() != patterns.size()) return false;
            for (std::size_t i = 0; i < arguments.size(); ++i) {
                const auto name = patterns[i].spelling.text(source);
                const auto& arg = arguments[i];
                if (std::holds_alternative<std::monostate>(arg.value)) {
                    if (result.values.contains(name) || !unify(result, name, arg.type)) return false;
                } else {
                    if (result.types.contains(name)) return false;
                    bound_expression value{ arg.type, value_category::prvalue, arg.value };
                    value.scalar = arg.scalar;
                    const auto [it, fresh] = result.values.emplace(name, std::move(value));
                    const auto& prior = it->second;
                    if (!fresh && template_argument{ prior.type, prior.scalar, prior.constant } != arg) return false;
                }
                if (arg.scalar) {
                    const auto [it, fresh] = result.scalars.emplace(name, *arg.scalar);
                    if (!fresh && it->second != *arg.scalar) return false;
                }
                if (arg.read_only) result.view_types.emplace(name);
            }
            return true;
        }

        substitutions record_types(const file_semantics& owner, const native_type_declaration& decl, type_symbol type) {
            substitutions result;
            const auto args = owner.file.record_arguments.find(type);
            if (args != owner.file.record_arguments.end())
                capture_arguments(result, decl.patterns, owner.source, args->second);
            return result;
        }

        bool depends_on_self(const interface_declaration& decl, std::string_view source) {
            return !decl.associated.empty() || std::ranges::any_of(decl.requirements, [&](const auto& fn) {
                return (fn.return_type && fn.return_type->text(source).contains("Self")) ||
                    std::ranges::any_of(fn.parameters, [&](const auto& p) { return p.type.text(source).contains("Self"); });
            });
        }

        const function_type_syntax* callback(const file_semantics& owner, const function_declaration& fn) {
            if (fn.parameters.size() != 2 || !fn.parameters.back().inline_block) return nullptr;
            for (const auto& type : owner.file.syntax.tree.function_types)
                if (type.span.offset == fn.parameters.back().type.offset && type.parameters.size() == 1) return &type;
            return nullptr;
        }
    }

    bool template_registry::check_interface(file_semantics& owner, const substitutions& values,
                                            type_symbol type, source_span bound, bool diagnose, std::vector<symbol_id>* witnesses) {
        const auto text = path_name(bound.text(owner.source));
        bool ambiguous = false;
        const auto found = owner.file.scope.lookup(interfaces, text.substr(0, text.find('<')), ambiguous);
        if (found == interfaces.end() || ambiguous) return false;
        const auto& entry = found->second;
        const auto args = arguments_of(text);
        const auto& declaration = *entry.declaration;
        const auto source = entry.owner->semantics.source;
        substitutions expected;
        if (!declaration.structural && !args.empty()) {
            const auto contract = resolve(owner, values, text);
            if (!is_native_type(contract)) return false;
            if (!depends_on_self(declaration, source) && context.declarations.subtype(type, contract)) return true;
            const auto& instance = context.declarations.native_definition(contract);
            if (!capture_arguments(expected, declaration.patterns, source, instance.type_arguments)) return false;
        } else {
            if (!args.empty() && args.size() != declaration.patterns.size()) return false;
            for (std::size_t i = 0; i < args.size(); ++i) {
                const auto name = declaration.patterns[i].spelling.text(source);
                if (!unify(expected, name, resolve(owner, values, args[i]))) return false;
            }
        }
        bool explicit_match = false;
        auto missing = declaration.requirements.size();
        if (implements(entry, type, expected, explicit_match, &missing, witnesses)) return true;
        if (diagnose && declaration.structural && missing < declaration.requirements.size()) {
            const auto& requirement = declaration.requirements[missing];
            const auto header = declaration.requirement_headers[missing].text(source);
            auto& file = owner.file;
            file.binding_diagnostics.push_back({ bound, file.syntax.language(msg::interface_requirement, context.declarations.spelling(type), text, header) });
            if (!requirement.return_type && declaration.patterns.empty() && declaration.associated.empty() && !header.contains("Self"))
                file.binding_diagnostics.back().detail = binding_diagnostic::missing_requirement{ std::string(header) };
        }
        return false;
    }

    void template_registry::publish_extensions() {
        // Index the complete set before resolving a receiver. Resolution can itself
        // instantiate a record whose arguments use another extension.
        for (const auto& [index, binding] : owners) {
            auto& owner = binding->semantics;
            auto& file = owner.file;
            for (const auto& block : file.syntax.tree.extensions) {
                if (block.interfaces.empty()) continue;
                extension_provider provider{ &owner, &block };
                for (const auto& p : block.patterns)
                    if (!owner.fixed_extension_argument(p.spelling)) provider.parameters.push_back(p);
                if (block.constraint && provider.parameters.empty()) {
                    file.binding_diagnostics.push_back({ block.constraint->span, file.syntax.language(msg::constraint_template) });
                    continue;
                }
                for (const auto bound : block.interfaces) {
                    const auto path = path_name(bound.text(owner.source));
                    bool ambiguous = false;
                    const auto it = file.scope.lookup(interfaces, path.substr(0, path.find('<')), ambiguous);
                    if (ambiguous || it == interfaces.end()) {
                        file.binding_diagnostics.push_back({ bound, file.syntax.language(ambiguous ? msg::ambiguous_name : msg::unknown_concept, path) });
                    } else if (!it->second.declaration->structural) {
                        file.binding_diagnostics.push_back({ bound, file.syntax.language(msg::extension_interface, path) });
                    } else {
                        provider.contracts.emplace_back(bound, &it->second);
                    }
                }
                for (const auto& member : block.methods) {
                    const auto id = file.symbol_for(member.method);
                    if (!id) continue;
                    const auto& fn = context.function_syntax(*id);
                    const auto name = fn.name.text(owner.source);
                    const bool required = std::ranges::any_of(provider.contracts, [&](const auto& contract) {
                        const auto& spec = *contract.second;
                        return std::ranges::any_of(spec.declaration->requirements, [&](const auto& method) {
                            return method.name.text(spec.owner->semantics.source) == name;
                        });
                    });
                    if (required && !fn.contracts.file_private) provider.methods.push_back(*id);
                    else if (member.override_) file.binding_diagnostics.push_back({ fn.name, file.syntax.language(msg::incompatible_override, name) });
                }
                extension_providers.push_back(std::move(provider));
            }
        }
        for (const auto& provider : extension_providers) {
            auto& owner = *provider.owner;
            const auto& block = *provider.block;
            const auto path = path_name(block.receiver.text(owner.source));
            if (!provider.parameters.empty()) {
                bool ambiguous = false;
                const auto record = owner.file.scope.lookup_type_path(records, path.substr(0, path.find('<')), ambiguous);
                if (!ambiguous && record != records.end()) {
                    generic_extensions[record->first].push_back(&provider);
                    continue;
                }
            } else if (const auto type = resolve(owner, {}, path); type != error) {
                register_extension(type, provider, {});
                continue;
            }
            owner.file.binding_diagnostics.push_back({ block.receiver, owner.file.syntax.language(msg::unknown_type, path) });
        }
        extensions_ready = true;
        for (const auto& [name, providers] : generic_extensions) {
            const auto& instances = records.at(name).records;
            // New instances run apply_extensions when their layout is complete.
            const auto count = instances.size();
            for (std::size_t i = 0; i < count; ++i) apply_extensions(instances[i].second);
        }
        while (!applied_extensions.empty()) validate_extensions(applied_extensions.begin()->first);
    }

    void template_registry::apply_extensions(type_symbol type) {
        if (!extensions_ready || generic_extensions.empty() || !is_native_type(type)) return;
        const auto& record = context.declarations.native_definition(type);
        if (record.incomplete || record.type_arguments.empty()) return;
        const auto found = generic_extensions.find(std::string_view(record.name).substr(0, record.name.find('<')));
        if (found == generic_extensions.end() || !prepared_extensions.insert(type).second) return;
        // Resolving default arguments may grow the native type table.
        const auto inputs = record.type_arguments;
        for (const auto* provider : found->second) {
            auto& owner = *provider->owner;
            const auto& block = *provider->block;
            const auto path = path_name(block.receiver.text(owner.source));
            const auto parts = arguments_of(path);
            const auto& parameters = provider->parameters;
            if (parts.size() > inputs.size()) continue;
            substitutions values;
            std::size_t slot = 0;
            for (std::size_t i = 0; i < parts.size() && slot < parameters.size(); ++i) {
                if (parts[i] != parameters[slot].spelling.text(owner.source)) continue;
                if (!capture_arguments(values, std::span(parameters).subspan(slot, 1), owner.source, std::span(inputs).subspan(i, 1))) break;
                ++slot;
            }
            if (slot != parameters.size() || resolve(owner, values, path) != type) continue;
            constraint_check check;
            if (block.constraint && !evaluate(owner, values, *block.constraint, check)) continue;
            register_extension(type, *provider, std::move(values));
        }
    }

    void template_registry::register_extension(type_symbol type, const extension_provider& provider, substitutions values) {
        auto& owner = *provider.owner;
        auto& file = owner.file;
        for (const auto& [bound, entry] : provider.contracts) {
            const auto spelling = path_name(bound.text(owner.source));
            const auto args = arguments_of(spelling);
            const auto& decl = *entry->declaration;
            interface_arguments supplied;
            for (std::size_t i = 0; i < args.size() && i < decl.patterns.size(); ++i) {
                const auto name = decl.patterns[i].spelling.text(entry->owner->semantics.source);
                supplied.emplace(name, resolve(owner, values, args[i]));
            }
            if (!explicit_extensions[&decl].try_emplace(type, std::move(supplied)).second)
                file.binding_diagnostics.push_back({ bound, file.syntax.language(msg::duplicate_declaration, spelling) });
        }
        for (const auto id : provider.methods) {
            const auto& fn = context.function_syntax(id);
            const auto name = fn.name.text(owner.source);
            const auto [other, inserted] = context.interface_extensions.emplace(extension_key(name, type, {}), id);
            if (!inserted && context[other->second].name != context[id].name)
                file.binding_diagnostics.push_back({ fn.name, file.syntax.language(msg::duplicate_declaration, name) });
        }
        applied_extensions[type].push_back({ &provider, std::move(values) });
    }

    void template_registry::validate_extensions(type_symbol type) {
        if (!extensions_ready) return;
        auto pending = applied_extensions.extract(type);
        if (pending.empty()) return;
        for (const auto& implementation : pending.mapped()) {
            const auto& provider = *implementation.provider;
            auto& owner = *provider.owner;
            auto& file = owner.file;
            std::vector<symbol_id> witnesses;
            const auto prior = file.binding_diagnostics.size();
            for (const auto& [bound, entry] : provider.contracts) {
                const auto count = file.binding_diagnostics.size();
                if (!check_interface(owner, implementation.bindings, type, bound, true, &witnesses) && file.binding_diagnostics.size() == count)
                    file.binding_diagnostics.push_back({ bound, file.syntax.language(msg::interface_mismatch, context.declarations.spelling(type), bound.text(owner.source)) });
            }
            if (file.binding_diagnostics.size() != prior) continue;
            for (const auto& member : provider.block->methods) {
                if (!member.override_) continue;
                const auto id = file.symbol_for(member.method);
                if (!id || !std::ranges::contains(provider.methods, *id) || std::ranges::contains(witnesses, *id)) continue;
                const auto name = context.function_syntax(*id).name;
                file.binding_diagnostics.push_back({ name, file.syntax.language(msg::incompatible_override, name.text(owner.source)) });
            }
        }
    }

    void template_registry::validate_implementations(type_symbol type) {
        const auto& record = context.declarations.native_definition(type);
        if (!owners.contains(record.file_index) || record.erased()) return;
        auto& owner = owners.at(record.file_index)->semantics;
        const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[{ record.node_index }].value);
        if (decl.interfaces.empty()) return;
        const auto types = record_types(owner, decl, type);
        for (const auto bound : decl.interfaces) {
            const auto name = path_name(bound.text(owner.source));
            bool ambiguous = false;
            const auto found = owner.file.scope.lookup(interfaces, name.substr(0, name.find('<')), ambiguous);
            if (found == interfaces.end()) continue;
            const auto& spec = *found->second.declaration;
            if (!spec.structural && !depends_on_self(spec, found->second.owner->semantics.source)) continue;
            const auto prior = owner.file.binding_diagnostics.size();
            if (!check_interface(owner, types, type, bound, true) && owner.file.binding_diagnostics.size() == prior)
                owner.file.binding_diagnostics.push_back({ bound, owner.file.syntax.language(msg::interface_mismatch, context.declarations.spelling(type), name) });
        }
    }

    bool template_registry::implements(const interface_entry& entry, type_symbol type,
                                       substitutions& types, bool& explicit_match, std::size_t* missing, std::vector<symbol_id>* witnesses) {
        const auto& decl = *entry.declaration;
        const auto& spec = entry.owner->semantics;
        const auto key = std::pair{ &decl, type };
        if (type == error || matching.size() >= 64 || std::ranges::contains(matching, key)) return false;
        matching.push_back(key);
        struct guard {
            decltype(matching)& stack;
            ~guard() { stack.pop_back(); }
        } pop{ matching };
        explicit_match = false;
        if (decl.structural) apply_extensions(type);
        if (const auto blocks = explicit_extensions.find(&decl); blocks != explicit_extensions.end()) {
            if (const auto it = blocks->second.find(type); it != blocks->second.end()) {
                explicit_match = true;
                for (const auto& [name, argument] : it->second)
                    if (!unify(types, name, argument)) return false;
            }
        }
        if (!is_native_type(type) && (!decl.structural || type == void_type || type == null_pointer || type == reflection)) return false;
        // Resolving a dependent return type may append a new native record.
        const auto* record = is_native_type(type) ? &context.declarations.native_definition(type) : nullptr;
        if (record && (record->object || record->closure_environment || !owners.contains(record->file_index))) return false;
        auto& owner = record ? owners.at(record->file_index)->semantics : entry.owner->semantics;
        const native_type_declaration empty{};
        const auto& syntax = record ? std::get<native_type_declaration>(owner.file.syntax.tree[{ record->node_index }].value) : empty;
        if (!decl.structural && record && !record->is_interface && record->base == error &&
            record->implemented_interfaces.empty() && syntax.interfaces.empty()) return false;
        types.types.emplace("Self", type);
        const auto actual = record_types(owner, syntax, type);
        for (const auto bound : syntax.interfaces) {
            const auto text = path_name(bound.text(owner.source));
            bool ambiguous = false;
            const auto found = owner.file.scope.lookup(interfaces, text.substr(0, text.find('<')), ambiguous);
            if (found == interfaces.end() || found->second.declaration != &decl) continue;
            explicit_match = true;
            if (!decl.structural) {
                const auto contract = resolve(owner, actual, text);
                if (!is_native_type(contract)) return false;
                const auto& instance = context.declarations.native_definition(contract);
                if (!capture_arguments(types, decl.patterns, spec.source, instance.type_arguments)) return false;
                continue;
            }
            const auto args = arguments_of(text);
            if (!args.empty() && args.size() != decl.patterns.size()) return false;
            for (std::size_t i = 0; i < args.size(); ++i)
                if (!unify(types, decl.patterns[i].spelling.text(spec.source), resolve(owner, actual, args[i]))) return false;
        }
        if (!decl.structural && !explicit_match && record) {
            std::vector<type_symbol> parents{ type };
            std::set<type_symbol> seen;
            while (!parents.empty() && !explicit_match) {
                const auto current = parents.back();
                parents.pop_back();
                if (!seen.insert(current).second) continue;
                const auto& parent = context.declarations.native_definition(current);
                if (parent.is_interface && parent.file_index == spec.file.scope.file_index &&
                    std::get<native_type_declaration>(spec.file.syntax.tree[node_id{ parent.node_index }].value).name.offset == decl.name.offset) {
                    if (!capture_arguments(types, decl.patterns, spec.source, parent.type_arguments)) return false;
                    explicit_match = true;
                }
                if (parent.base != error) parents.push_back(parent.base);
                parents.insert(parents.end(), parent.implemented_interfaces.begin(), parent.implemented_interfaces.end());
            }
        }
        if (!decl.structural && !explicit_match) return false;
        if (!decl.structural && !depends_on_self(decl, spec.source)) return true;

        auto match = [&](std::string_view name, type_symbol provided) {
            if (provided == error) return false;
            for (const auto& p : decl.patterns)
                if (p.spelling.text(spec.source) == name) return unify(types, name, provided);
            for (const auto& p : decl.associated)
                if (p.name.text(spec.source) == name) return unify(types, name, provided);
            return resolve(spec, types, name) == provided;
        };
        // Search real methods first. Interface defaults cannot satisfy their own requirements.
        for (const auto& required : decl.requirements) {
            if (missing) *missing = static_cast<std::size_t>(&required - decl.requirements.data());
            const auto name = required.name.text(spec.source);
            const auto result = required.return_type ? path_name(required.return_type->text(spec.source)) : "void";
            const method_patterns expected{ spec.source, required.patterns };
            struct witness {
                type_symbol receiver;
                node_id method;
                std::optional<symbol_id> extension{};
            };
            std::vector<witness> candidates;
            std::set<type_symbol> visited;
            for (auto base = type; is_native_type(base);) {
                const auto& info = context.declarations.native_definition(base);
                if (is_native_type(info.base) && !visited.insert(base).second) break;
                if (info.object || !owners.contains(info.file_index)) break;
                const auto method = method_key(info.name, name);
                const auto& tree = owners.at(info.file_index)->semantics.file.syntax.tree;
                auto add = [&](symbol_id id) {
                    if (id.file_index != info.file_index) return;
                    const auto& fn = context.function_syntax(id);
                    if (fn.interface_default || fn.extension || fn.template_origin) return;
                    candidates.push_back({ base, std::get<function_symbol>(context[id].value).declaration });
                };
                if (const auto group = context.overloads.find(method); group != context.overloads.end()) {
                    for (const auto id : group->second) add(id);
                } else if (const auto id = context.find_function(method)) {
                    add(*id);
                } else if (!published) {
                    // Record constraints can be needed before the method index exists.
                    const auto& parent = std::get<native_type_declaration>(tree[{ info.node_index }].value);
                    const auto source = owners.at(info.file_index)->semantics.source;
                    for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                        const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                        if (fn && fn->has_receiver() && !fn->extension && !fn->interface_default &&
                            fn->owner.offset == parent.name.offset && fn->name.text(source) == name)
                            candidates.push_back({ base, node });
                    }
                }
                base = info.base;
            }
            if (candidates.empty() && decl.structural) {
                // The concept's imports and the receiver's namespace are stable
                // across instantiations. Never use a caller's private extension.
                bool ambiguous = false;
                const auto id = context.lookup_extension(spec.file.scope, type, {}, name, ambiguous);
                if (!id || ambiguous || !owners.contains(id->file_index)) return false;
                auto add_extension = [&](symbol_id function) {
                    const auto& fn = context.function_syntax(function);
                    if (fn.extension && !fn.contracts.file_private && owners.contains(function.file_index))
                        candidates.push_back({ type, std::get<function_symbol>(context[function].value).declaration, function });
                };
                const auto group = context.function_overloads(*id);
                if (group.empty()) add_extension(*id);
                else for (auto function : group) add_extension(function);
            }
            if (candidates.empty()) return false;
            auto satisfies = [&](witness candidate) {
                const auto file = candidate.extension ? candidate.extension->file_index : context.declarations.native_definition(candidate.receiver).file_index;
                auto& provider = owners.at(file)->semantics;
                const auto& tree = provider.file.syntax.tree;
                // Resolving a dependent type can instantiate a new record and relocate syntax nodes.
                const auto fn = std::get<function_declaration>(tree[candidate.method].value);
                if (fn.visibility != member_visibility::public_ || !fn.has_receiver()) return false;
                if (fn.parameters.size() != required.parameters.size() + 1) return false;

                if (fn.unsafe_call != required.unsafe_call || fn.result_reference != required.result_reference) return false;
                if (required.declared_noexcept && !fn.declared_noexcept) return false;
                if (required.declared_pure && !fn.declared_pure) return false;
                if (required.receiver_access == borrow_kind::view && fn.receiver_access == borrow_kind::mut) return false;

                if (candidate.extension && required.patterns.empty() && !fn.patterns.empty()) {
                    // Check constrained receiver templates with the concrete
                    // parameter types, without any argument conversions.
                    compilation_unit_result scratch{};
                    scratch.scope = spec.file.scope;
                    scratch.syntax.language = spec.file.syntax.language;
                    file_semantics trial{ context, scratch, spec.source };
                    trial.templates = this;
                    trial.mode = file_semantics::binding_mode::requirement;
                    call_expression call{ required.name, {} };
                    call.method = true;
                    auto add = [&](type_symbol parameter) {
                        call.arguments.push_back({ scratch.expressions.size() });
                        scratch.syntax.tree.nodes.push_back({ required.name, name_expression{} });
                        scratch.expressions.emplace_back(bound_expression{ parameter, value_category::lvalue });
                    };
                    add(type);
                    for (std::size_t i = 0; i < required.parameters.size(); ++i) {
                        const auto& p = required.parameters[i];
                        const auto& q = fn.parameters[i + 1];
                        if (p.borrow != q.borrow || p.reference != q.reference || p.requires_constant != q.requires_constant || q.pack) return false;
                        add(resolve(spec, types, path_name(p.type.text(spec.source))));
                    }
                    const auto signature = probe_signature(trial, call, *candidate.extension, nullptr);
                    if (!signature || signature->parameters.size() != call.arguments.size()) return false;
                    for (std::size_t i = 0; i < call.arguments.size(); ++i)
                        if (signature->parameters[i].type != scratch.expressions[i]->type) return false;
                    return match(result, signature->result.type);
                }

                substitutions args;
                std::size_t inherited = 0;
                if (candidate.extension) {
                    if (!fn.patterns.empty()) {
                        const auto group = families.find(context.template_key(*candidate.extension));
                        if (group == families.end() || !group->second.primary) return false;
                        const auto& origin = group->second.primary->declaration;
                        inherited = origin.receiver_arguments;
                        if (inherited) {
                            if (inherited > fn.patterns.size() || (!is_native_type(type) && !is_distinct_type(type))) return false;
                            const auto& inputs = is_native_type(type) ? context.declarations.native_definition(type).type_arguments :
                                context.declarations.distinct_definition(type).type_arguments;
                            arguments captured(inherited);
                            if (origin.receiver_defaults > inputs.size() ||
                                !bind_receiver(captured, origin, std::span(inputs).first(inputs.size() - origin.receiver_defaults))) return false;
                            for (std::size_t i = 0; i < inherited; ++i) {
                                const auto parameter = fn.patterns[i].spelling.text(provider.source);
                                if (!unify(args, parameter, captured[i].type)) return false;
                                if (captured[i].scalar) args.scalars.emplace(parameter, *captured[i].scalar);
                                if (captured[i].read_only) args.view_types.emplace(parameter);
                            }
                            if (origin.extension) {
                                if (origin.receiver_defaults && resolve(provider, args, path_name(fn.owner.text(provider.source))) != type) return false;
                                constraint_check check;
                                if (origin.extension->constraint && !evaluate(provider, args, *origin.extension->constraint, check)) return false;
                            }
                        } else if (fn.patterns.front().spelling.text(provider.source) == fn.owner.text(provider.source)) {
                            inherited = 1;
                            if (!unify(args, fn.owner.text(provider.source), type)) return false;
                        }
                    }
                } else {
                    const auto& info = context.declarations.native_definition(candidate.receiver);
                    const auto& parent = std::get<native_type_declaration>(tree[{ info.node_index }].value);
                    inherited = parent.patterns.size();
                    args = candidate.receiver == type ? actual : record_types(provider, parent, candidate.receiver);
                }
                if (fn.patterns.size() != inherited + required.patterns.size()) return false;
                const method_patterns provided{ provider.source, std::span(fn.patterns).subspan(inherited) };
                if (provided.signature() != expected.signature()) return false;
                if (fn.constraint) {
                    if (!required.constraint) return false;
                    if (provided.normalize(path_name(fn.constraint->span.text(provider.source))) !=
                        expected.normalize(path_name(required.constraint->span.text(spec.source)))) return false;
                }

                auto compare = [&](std::string_view lhs, std::string_view rhs) {
                    const auto a = expected.normalize(lhs);
                    const auto b = provided.normalize(rhs);
                    if (!a.contains('$') && !b.contains('$')) return match(lhs, resolve(provider, args, rhs));
                    // A method template must work for every argument of the
                    // requirement. No concrete instantiation can establish it.
                    auto substitute = [&](std::string_view text, const substitutions& values) {
                        return replace_type_names(text, [&](std::string_view token) {
                            const auto found = values.types.find(token);
                            return found == values.types.end() ? std::string(token) : context.declarations.spelling(found->second);
                        });
                    };
                    return substitute(a, types) == substitute(b, args);
                };

                // The provider's first parameter is the implicit receiver.
                for (std::size_t i = 0; i < required.parameters.size(); ++i) {
                    const auto& parameter = required.parameters[i];
                    const auto& implementation = fn.parameters[i + 1];
                    if (parameter.borrow != implementation.borrow || parameter.reference != implementation.reference) return false;
                    if (parameter.requires_constant != implementation.requires_constant || parameter.pack != implementation.pack || parameter.view_pack != implementation.view_pack) return false;
                    if (!compare(parameter_type_name(parameter, spec.source), parameter_type_name(implementation, provider.source))) return false;
                }
                return compare(result, fn.return_type ? path_name(fn.return_type->text(provider.source)) : "void");
            };
            // Associated types deduced by a rejected overload must not constrain
            // the next one. A requirement must identify a unique witness.
            const auto previous = types;
            std::optional<substitutions> selected;
            auto level = error;
            for (const auto candidate : candidates) {
                if (selected && candidate.receiver != level) break;
                types = previous;
                if (!satisfies(candidate)) continue;
                if (selected) return false;
                level = candidate.receiver;
                if (witnesses && candidate.extension) witnesses->push_back(*candidate.extension);
                selected = std::move(types);
            }
            if (!selected) return false;
            types = std::move(*selected);
        }
        if (missing) *missing = decl.requirements.size();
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
        return std::ranges::all_of(decl.patterns, [&](const auto& p) {
            const auto name = p.spelling.text(spec.source);
            return types.types.contains(name) || types.values.contains(name);
        });
    }

    std::vector<template_registry::default_match> template_registry::find_defaults(file_semantics& caller, type_symbol receiver, std::optional<std::string_view> member) {
        struct selection {
            bool declared = false;
            std::vector<default_match> matches;
        };
        selection single;
        std::map<std::string_view, selection> by_name;
        for (const auto& [path, entry] : interfaces) {
            if (entry.declaration->defaults.empty()) continue;
            // For the editor index, match the receiver once per interface
            // and share the substitutions across all its default methods.
            const auto key = method_key(path, member.value_or(""));
            auto [first, last] = defaults.equal_range(key);
            if (!member) {
                while (last != defaults.end() && last->first.starts_with(key)) ++last;
            }
            if (first == last) continue;
            substitutions types;
            bool direct = false;
            if (!implements(entry, receiver, types, direct)) continue;
            if (!direct) {
                const auto& scope = caller.file.scope;
                const auto local = interfaces.find(qualify(scope.name, short_name(path)));
                if (local != interfaces.end()) {
                    if (local->first != path) continue;
                } else if (!std::ranges::contains(scope.imports, entry.owner->semantics.file.scope.name)) {
                    continue;
                }
            }
            // Explicit implementations shadow structural matches only for
            // the same member. Preserve interface order within each overload set.
            for (auto it = first; it != last; ++it) {
                const auto name = std::string_view(it->first).substr(key.size());
                if (!member && !default_names.contains(name)) continue;
                auto& group = member ? single : by_name[name];
                if (group.declared && !direct) continue;
                if (direct && !group.declared) {
                    group.matches.clear();
                    group.declared = true;
                }
                group.matches.push_back({ it->second, std::next(it) == last ? std::move(types) : types });
            }
        }
        for (auto& [name, group] : by_name)
            for (auto& match : group.matches) single.matches.push_back(std::move(match));
        return std::move(single.matches);
    }

    static std::set<type_symbol> default_receivers(const compilation_unit_result& file) {
        std::set<type_symbol> types;
        auto add = [&](type_symbol type) {
            if (is_native_type(type) || is_array_type(type) || is_fixed_array(type)) types.insert(type);
        };
        for (const auto& expression : file.expressions)
            if (expression) add(expression->type);
        for (const auto& symbol : file.symbols) {
            if (const auto* param = std::get_if<parameter_symbol>(&symbol.value)) add(param->type);
            if (const auto* variable = std::get_if<variable_symbol>(&symbol.value); variable && variable->type) add(*variable->type);
        }
        return types;
    }

    void template_registry::index_defaults(file_semantics& caller) {
        if (!defaults.empty()) index_defaults(caller, default_receivers(caller.file));
    }

    void template_registry::index_defaults(std::span<file_binding*> files) {
        if (defaults.empty()) return;
        // Matching can instantiate dependent types. Only the traversal of
        // completed expressions and symbols is independent across files.
        struct scan {
            file_semantics* caller;
            std::size_t expressions;
            std::size_t symbols;
            std::set<type_symbol> types;
        };
        std::vector<scan> scans;
        std::size_t entries = 0;
        for (auto* binding : files) {
            // Only the requesting file reads this completion index. Calls in
            // dependency templates resolve defaults directly via find_defaults.
            if (!binding || binding->signatures_only) continue;
            const auto& file = binding->semantics.file;
            scans.push_back({ &binding->semantics, file.expressions.size(), file.symbols.size(), {} });
            entries += file.expressions.size() + file.symbols.size();
        }
        const auto weight = [&](std::size_t i) { return scans[i].expressions + scans[i].symbols; };
        for_each_file_group(scans.size(), 0, entries / 2048, weight, [&](std::size_t i) {
            scans[i].types = default_receivers(scans[i].caller->file);
        });
        for (const auto& item : scans) {
            const auto& file = item.caller->file;
            // An earlier match may have appended an instance to this file.
            if (file.symbols.size() != item.symbols || file.expressions.size() != item.expressions)
                index_defaults(*item.caller);
            else index_defaults(*item.caller, item.types);
        }
    }

    void template_registry::index_defaults(file_semantics& caller, const std::set<type_symbol>& types) {
        for (auto type : types) {
            for (auto& match : find_defaults(caller, type, std::nullopt)) {
                caller.file.interface_methods[type].push_back({ match.method->declaration.id, std::move(match.types.types) });
            }
        }
    }

    std::optional<template_registry::inline_callback> template_registry::block_input(file_semantics& caller, type_symbol receiver, source_span method) {
        const auto name = method.text(caller.source);
        if (!has_interface_default(name)) return {};
        std::optional<inline_callback> signature;
        for (const auto& match : find_defaults(caller, receiver, name)) {
            const auto& origin = match.method->declaration;
            const auto& owner = origin.owner->semantics;
            const auto* block = callback(owner, context.function_syntax(origin.id));
            if (!block) continue;
            if (signature) {
                caller.file.binding_diagnostics.push_back({ method, caller.file.syntax.language(msg::ambiguous_name, name) });
                return inline_callback{ error, false };
            }
            const auto type = resolve(owner, match.types, path_name(block->parameters.front().text(owner.source)));
            signature = inline_callback{ type, path_name(block->result.text(owner.source)) == "void" };
        }
        // A non-inline callback keeps its lambda and uses ordinary call deduction.
        if (!signature) return {};
        if (signature->input == error || signature->input == void_type || is_fixed_array(signature->input)) {
            caller.file.binding_diagnostics.push_back({ method, caller.file.syntax.language(msg::vector_iteration) });
            return inline_callback{ error, false };
        }
        return signature;
    }

    std::optional<symbol_id> template_registry::default_method(file_semantics& caller, type_symbol receiver, const call_expression& source, const substitutions* bindings, default_lookup& lookup) {
        const auto reflected = lookup.reflected;
        const auto name = reflected ? context.function_syntax(*reflected).name.text(owners.at(reflected->file_index)->semantics.source) :
            source.protocol_member.empty() ? source.name.text(caller.source) : source.protocol_member;
        const auto request = source;
        auto found = find_defaults(caller, receiver, name);
        if (found.empty()) return {};
        struct match {
            const candidate* method;
            arguments actual;
            substitutions enclosing;
            call_expression call;
            std::optional<call_signature> signature;
        };
        std::vector<match> viable;
        for (auto& match : found) {
            const auto& method = *match.method;
            const auto& origin = method.declaration;
            if ((reflected && origin.id != *reflected) || probing_calls.size() >= 64 || std::ranges::contains(probing_calls, origin.id)) continue;
            lookup.candidates.push_back(origin.id);
            const auto& owner = origin.owner->semantics;
            const auto& fn = context.function_syntax(origin.id);
            const auto* block = callback(owner, fn);
            if (bool(block) != iteration_instruction(request.instruction)) continue;
            if (std::ranges::any_of(fn.parameters, &parameter::inline_block) && !block) continue;
            std::vector<std::size_t> order;
            if (!caller.argument_order(request, origin.id, order, false)) continue;
            auto call = request;
            call.order_arguments(std::move(order));
            auto enclosing = std::move(match.types);
            enclosing.types.emplace(fn.owner.text(owner.source), receiver);
            arguments actual;
            if (block) {
                // An iteration block contributes the type of its body, not
                // a function value. Its argument was bound by block_input.
                if (caller.probing() || call.template_arguments.size() > method.patterns.size()) continue;
                const auto* body = caller.file.expression_for(call.arguments.back());
                if (!body) continue;
                const auto result = path_name(block->result.text(owner.source));
                if (body->type == void_type && result != "void") continue;
                for (std::size_t i = 0; i < method.patterns.size(); ++i) {
                    pattern value;
                    if (i < call.template_arguments.size()) {
                        const auto arg = template_type(caller, call.template_arguments[i], bindings);
                        value.type = arg.type;
                        value.scalar = arg.scalar;
                    } else if (method.patterns[i].parameter == result) value.type = body->type;
                    if (value.type == error) break;
                    actual.push_back(std::move(value));
                }
                auto types = enclosing;
                if (!matches(method.patterns, actual, &types)) continue;
                function_signature signature;
                signature.parameters.push_back(resolve(owner, types, path_name(block->parameters.front().text(owner.source))));
                signature.result = resolve(owner, types, result);
                if (signature.parameters.front() == error || signature.parameters.front() == void_type || signature.result == error ||
                    (signature.result != void_type && (signature.result != body->type || body->scalar))) continue;
                enclosing.types.emplace(path_name(block->span.text(owner.source)), context.declarations.intern_signature(signature));
            } else {
                // A unique default supplies the interface's associated types
                // before the closure can contribute its own type and result.
                if (found.size() == 1 && lookup.bind_callables) lookup.bind_callables(origin.id, enclosing);
                const auto prior = caller.file.binding_diagnostics.size();
                auto args = deduce(caller, call, method, bindings, error, error, &enclosing);
                caller.file.binding_diagnostics.resize(prior);
                if (!args) continue;
                actual = std::move(*args);
            }
            std::optional<call_signature> signature;
            if (caller.probing() || found.size() > 1) {
                const auto& group = families.at(context.template_key(origin.id));
                probing_calls.push_back(origin.id);
                const auto* chosen = select(group, actual, nullptr, nullptr, &enclosing);
                probing_calls.pop_back();
                if (!chosen) continue;
                auto types = enclosing;
                if (!matches(chosen->patterns, actual, &types)) continue;
                signature = specialized_signature(chosen->declaration, types);
                if (!signature) continue;
            }
            viable.push_back({ &method, std::move(actual), std::move(enclosing), std::move(call), std::move(signature) });
        }
        if (viable.empty()) return {};
        auto* selected = &viable.front();
        if (viable.size() > 1) {
            std::vector<specialized_method> signatures;
            for (const auto& option : viable)
                signatures.push_back({ option.method->declaration.id, option.signature->parameters });
            if (!lookup.select) {
                lookup.ambiguous = true;
                return {};
            }
            const auto best = lookup.select(signatures);
            if (!best) return {};
            selected = &*std::ranges::find_if(viable, [&](const match& m) { return m.method->declaration.id == *best; });
        }
        const auto& origin = selected->method->declaration;
        const auto& call = selected->call;
        if (caller.probing()) {
            const auto& signature = selected->signature;
            if (!signature || signature->parameters.size() != call.arguments.size() || !accepts_probe_arguments(caller, call, origin.id, *signature, 1)) return {};
            lookup.probe.type = signature->result.type;
            lookup.probe.scalar = signature->result.scalar;
            return origin.id;
        }
        return instantiate_selected(caller, call, origin.id, bindings, std::move(selected->actual), nullptr, &selected->enclosing);
    }
}
