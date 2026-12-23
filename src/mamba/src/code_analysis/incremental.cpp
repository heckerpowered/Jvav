#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/flow/closures.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/inlining.h>
#include <code_analysis/incremental.h>

#include <code_analysis/parser/parse_members.h>
#include <code_analysis/binding/templates.h>

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace mamba {
    namespace {
        struct source_names {
            std::set<std::string, std::less<>> identifiers;
            std::vector<std::string> directives;
            bool qualified = false;

            explicit source_names(std::string_view text) {
                std::visit([&](const auto& tokens) {
                    for (std::size_t j = 0; j < tokens.kinds.size(); ++j) {
                        if (tokens.kinds[j] == token_kind::namespace_keyword || tokens.kinds[j] == token_kind::import_keyword) {
                            const auto start = tokens.starts[j];
                            if (j + 1 < tokens.kinds.size() && tokens.kinds[j + 1] == token_kind::identifier) {
                                ++j;
                                while (j + 2 < tokens.kinds.size() && tokens.kinds[j + 1] == token_kind::dot &&
                                    tokens.kinds[j + 2] == token_kind::identifier) j += 2;
                            }
                            directives.emplace_back(text.substr(start, tokens.starts[j] + tokens.lengths[j] - start));
                            continue;
                        }
                        if (tokens.kinds[j] == token_kind::dot) qualified = true;
                        if (tokens.kinds[j] == token_kind::identifier)
                            identifiers.emplace(text.substr(tokens.starts[j], tokens.lengths[j]));
                    }
                }, lex({ 0, text }));
            }

            source_names() = default;
        };

        struct dependencies {
            std::vector<symbol_id> functions;
            std::vector<std::string> external_calls;
            source_names names;
            std::size_t local_diagnostics = 0;
            bool uses_templates = false;

            bool affected_by(const compilation_context& context, const std::unordered_set<std::string>& names) const {
                // A new declaration can resolve a missing call or turn a
                // previously unique declaration into a duplicate.
                for (const auto& name : external_calls) {
                    if (names.contains(name)) return true;
                }
                for (const auto id : functions) {
                    if (names.contains(context[id].name)) return true;
                }
                return false;
            }
        };

        // Only ordinary functions can be replaced without allocating project-wide
        // slots for types, template instances, callbacks or machine declarations.
        bool ordinary_functions(const compilation_unit_result& file) {
            // The heap provider is validated across the entire namespace,
            // including files with no explicit calls to the provider.
            if (file.scope.name == "std.memory.resource") return false;
            const auto& tree = file.syntax.tree;
            if (file.syntax.has_errors() || !tree.annotations.empty() || !tree.concepts.empty() || !tree.interfaces.empty() ||
                !tree.function_types.empty() || !file.function_addresses.empty() || !file.closures.empty() ||
                !file.indirect_calls.empty() || !file.instruction_calls.empty() || !file.receiver_calls.empty() ||
                !file.syntax.machines.architectures.empty() || !file.syntax.machines.instructions.empty() ||
                tree.nodes.size() != tree.root.index + 1 ||
                std::ranges::any_of(tree.nodes, [](const auto& node) { return bool(node.query); })) return false;
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            if (!unit.link_libraries.empty()) return false;
            for (const auto node : unit.members) {
                const auto& value = tree[node].value;
                if (std::holds_alternative<namespace_directive>(value)) continue;
                const auto* fn = std::get_if<function_declaration>(&value);
                if (!fn || !fn->body() || fn->extension || fn->owner.length || fn->overloaded_operator != token_kind::bad_token || !fn->patterns.empty() || fn->constraint ||
                    fn->is_lambda || fn->contracts.batch || fn->has_constant_parameters() || fn->inlining != inline_policy::none ||
                    fn->contracts.file_private || !fn->machine_target.empty() || fn->is_instruction ||
                    std::ranges::any_of(fn->parameters, [](const auto& p) { return p.default_value.has_value(); })) return false;
            }
            return true;
        }

        // Callers retain symbol IDs. Even with an identical signature, adding
        // a local earlier in the defining file can change the function's ID.
        struct signature {
            struct parameter_info {
                std::string name;
                type_symbol type;
                borrow_kind borrow;
                bool reference;
                bool has_default;
                bool operator==(const parameter_info&) const = default;
            };
            symbol_id id;
            type_symbol result;
            borrow_kind result_reference;
            reference_sources sources;
            std::vector<parameter_info> parameters;
            bool unsafe_call;
            bool is_static;
            member_visibility visibility;
            bool noreturn;
            bool deduce_result;
            std::vector<std::optional<std::size_t>> scalars;
            std::optional<external_abi> abi{};
            import_mode mode = import_mode::linked;

            bool operator==(const signature&) const = default;
        };

        struct exports {
            std::unordered_map<std::string, std::vector<signature>> declarations;

            void collect(const compilation_context& context, std::span<const symbol_id> functions) {
                for (const auto id : functions) {
                    const auto& item = context[id];
                    const auto& function = std::get<function_symbol>(item.value);
                    const auto& syntax = context.function_syntax(id);
                    signature entry{ id, function.return_type, syntax.result_reference, syntax.contracts.result_sources, {}, syntax.unsafe_call, syntax.is_static, syntax.visibility, function.noreturn, syntax.deduce_result, { item.scalar } };
                    if (const auto* external = syntax.external()) {
                        entry.abi = external->abi;
                        if (external->imported) entry.mode = external->imported->mode;
                    }
                    for (const auto parameter : function.parameters) {
                        const auto& param = std::get<parameter_symbol>(context[parameter].value);
                        entry.scalars.push_back(context[parameter].scalar);
                        const auto& declared = syntax.parameters[entry.parameters.size()];
                        entry.parameters.push_back({ context[parameter].name, param.type, param.borrow, param.reference, declared.default_value.has_value() });
                    }
                    declarations[item.name].push_back(std::move(entry));
                }
            }

            std::unordered_set<std::string> changes_from(const exports& old) const {
                std::unordered_set<std::string> names;
                for (const auto& [name, before] : old.declarations) {
                    const auto after = declarations.find(name);
                    if (after == declarations.end() || after->second != before) names.insert(name);
                }
                for (const auto& [name, after] : declarations) {
                    if (!old.declarations.contains(name)) names.insert(name);
                }
                return names;
            }
        };
    } // namespace

    struct incremental_compilation::cache {
        purpose target = purpose::full;
        // Compare the source schema before publishing class fields and generated records.
        std::optional<declaration_index> source_schema;
        std::set<std::string, std::less<>> template_names;
        std::vector<dependencies> files;
        std::vector<detail::file_effects> effects;

        // Close over both lookup directions. A callee can affect its callers'
        // inferred contracts even when its published parameter types stay put.
        // The lexical check also covers incomplete calls and uses as values.
        std::vector<std::size_t> connected_files(const compilation_context& context, std::size_t changed, const source_names& edit) const {
            std::vector<std::size_t> pending;
            std::vector<bool> seen(files.size());
            auto include = [&](std::size_t i) {
                if (!seen[i]) pending.push_back(i);
                seen[i] = true;
            };
            include(changed);
            for (std::size_t n = 0; n < pending.size(); ++n) {
                const auto i = pending[n];
                const auto& file = context.files[i];
                const auto& cached = files[i];
                if (cached.names.qualified || cached.uses_templates || !ordinary_functions(file)) return {};
                const auto& scope = file.scope;
                // Include actual bound targets as well as the names below.
                // An implicit call need not spell its implementation's name.
                for (const auto& [node, id] : file.bindings) {
                    if (id.file_index >= files.size()) return {};
                    include(id.file_index);
                }
                for (std::size_t j = 0; j < files.size(); ++j) {
                    if (seen[j]) continue;
                    for (const auto id : cached.functions) {
                        if (files[j].names.identifiers.contains(short_name(context[id].name))) {
                            include(j);
                            break;
                        }
                    }
                }
                auto resolve = [&](std::string_view space, std::string_view word) {
                    const auto name = qualify(space, word);
                    if (context.declarations.types.contains(name) || context.constants.contains(name) || context.instructions.contains(name)) return false;
                    const auto fn = context.functions.find(name);
                    if (fn != context.functions.end()) {
                        include(fn->second.file_index);
                        for (const auto id : context.function_overloads(fn->second)) include(id.file_index);
                    }
                    return true;
                };
                auto follow = [&](const source_names& names) {
                    for (const auto& word : names.identifiers) {
                        if (template_names.contains(word) || word.starts_with("__") || !resolve(scope.name, word)) return false;
                        for (const auto& space : scope.imports)
                            if (!resolve(space, word)) return false;
                    }
                    return true;
                };
                if (!follow(cached.names) || (i == changed && !follow(edit))) return {};
            }
            std::ranges::sort(pending);
            return pending;
        }

        std::vector<std::size_t> update_independent(incremental_compilation& session, std::span<const source_revision> sources) {
            auto& context = session.context;
            if (sources.size() != files.size() || sources.size() < 2) return {};
            std::optional<std::size_t> changed;
            for (std::size_t i = 0; i < sources.size(); ++i) {
                if (sources[i].previous_index == i) continue;
                if (changed || sources[i].previous_index) return {};
                changed = i;
            }
            if (!changed) return {};
            const auto& original = files[*changed];
            if (original.functions.empty() || original.names.qualified || original.uses_templates) return {};
            const source_names names(sources[*changed].text);
            if (names.qualified || names.directives != original.names.directives) return {};
            auto group = connected_files(context, *changed, names);
            if (group.empty() || group.size() == sources.size()) return {};
            // Preserve embedded file indices. The ordinary compiler runs all its
            // analyses on this group before we commit any part of the revision.
            std::vector<source_revision> local(group.back() + 1);
            for (const auto i : group) local[i] = {sources[i].text, {}, sources[i].dependency, sources[i].module, sources[i].index_only};
            incremental_compilation edit(session.language, context.trace_evaluation, target);
            // An import still needs its namespace even when no declaration
            // from that namespace is used in this group.
            (void)edit.bind(local, {}, context.declarations.namespaces);
            exports before, after;
            for (const auto i : group) {
                const auto& file = context.files[i];
                const auto& updated = edit.context.files[i];
                if (!ordinary_functions(updated) || file.scope.name != updated.scope.name || file.scope.imports != updated.scope.imports) return {};
                before.collect(context, files[i].functions);
                after.collect(edit.context, edit.previous->files[i].functions);
            }
            if (before.declarations != after.declarations) return {};
            for (const auto i : group) {
                context.files[i] = std::move(edit.context.files[i]);
                files[i] = std::move(edit.previous->files[i]);
                effects[i] = std::move(edit.previous->effects[i]);
            }
            return group;
        }
    };

    incremental_compilation::incremental_compilation(language_pack language, bool trace_evaluation, purpose target) :
        previous(std::make_unique<cache>()), language(std::move(language)) {
        context.trace_evaluation = trace_evaluation;
        previous->target = target;
    }

    incremental_compilation::~incremental_compilation() = default;

    std::vector<std::size_t> incremental_compilation::update(std::span<const source_revision> sources, const c_header_calls& c_calls) {
        if (context.c_calls == c_calls) {
            auto local = previous->update_independent(*this, sources);
            if (!local.empty()) return local;
        }
        return bind(sources, c_calls, {});
    }

    std::vector<std::size_t> incremental_compilation::bind(std::span<const source_revision> sources, const c_header_calls& c_calls, std::set<std::string, std::less<>> namespaces) {
        context.c_calls = c_calls;
        context.modules.clear();
        std::set<std::size_t> index_only;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            context.modules.emplace_back(sources[i].module);
            if (sources[i].index_only) index_only.insert(i);
        }
        exports before;
        std::vector<compilation_unit_result> next(sources.size());
        std::vector<std::size_t> changed;
        std::vector<std::string_view> texts;
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            if (i >= sources.size() || sources[i].previous_index != i || previous->files[i].uses_templates) {
                before.collect(context, previous->files[i].functions);
            }
        }

        // Only syntax survives a move. All symbol IDs embed the file index.
        for (std::size_t i = 0; i < sources.size(); ++i) {
            const auto old = sources[i].previous_index;
            if (!old) {
                changed.push_back(i);
                texts.push_back(sources[i].text);
                next[i].syntax.language = language;
            } else if (*old == i) {
                next[i] = std::move(context.files[i]);
                next[i].evaluated = {};
                next[i].evaluation_steps.clear();
                next[i].instances.clear();
                next[i].binding_diagnostics.resize(previous->files[i].local_diagnostics);
            } else {
                next[i].syntax = std::move(context.files.at(*old).syntax);
            }
        }
        context.files = std::move(next);
        context.functions.clear();
        context.overloads.clear();
        previous->files.resize(sources.size());
        previous->effects.resize(sources.size());

        std::vector<std::optional<detail::file_binding>> bindings(sources.size());
        auto start_binding = [&](std::size_t i) -> detail::file_binding& {
            auto& effects = previous->effects[i];
            effects = {};
            auto& binding = bindings[i].emplace(detail::file_semantics{ context, context.files[i], sources[i].text }, effects);
            binding.signatures_only = sources[i].dependency && (previous->target == purpose::completion || sources[i].index_only);
            return binding;
        };
        for (const auto i : changed) start_binding(i);
        if (!texts.empty()) {
            auto bind = [&](std::size_t slot, node_id member, std::span<const syntax_node> nodes) {
                const auto i = changed[slot];
                bindings[i]->bind_parsed_member(i, member, nodes);
            };
            auto parsed = detail::parse_members(texts, {}, bind, language);
            for (std::size_t slot = 0; slot < changed.size(); ++slot) {
                context.files[changed[slot]].syntax = std::move(parsed[slot]);
            }
        }

        // Instances are numbered in demand order. Rebuild producers and potential
        // consumers together, including calls that failed deduction last time.
        std::set<std::string, std::less<>> template_names;
        bool has_records = false;
        declaration_index declarations;
        declarations.namespaces = std::move(namespaces);
        pending_types pending;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            auto& tree = context.files[i].syntax.tree;
            auto& members = std::get<compilation_unit>(tree.nodes[tree.root.index].value).members;
            while (!members.empty() && members.back().index > tree.root.index) members.pop_back();
            tree.nodes.resize(tree.root.index + 1);
            for (const auto& decl : tree.concepts) template_names.emplace(decl.name.text(sources[i].text));
            for (const auto& decl : tree.interfaces) {
                template_names.emplace(decl.name.text(sources[i].text));
                for (const auto& fn : decl.requirements) template_names.emplace(fn.name.text(sources[i].text));
                for (auto id : decl.defaults)
                    template_names.emplace(std::get<function_declaration>(tree[id].value).name.text(sources[i].text));
            }
            if (std::ranges::any_of(tree.nodes, [](const auto& n) { return bool(n.query); }))
                template_names.emplace("requires");
            for (const auto node : members) {
                const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                const auto* record = std::get_if<native_type_declaration>(&tree[node].value);
                if (fn && (fn->extension || !fn->patterns.empty())) template_names.emplace(fn->name.text(sources[i].text));
                if (fn && fn->constructor != constructor_kind::none) template_names.emplace(fn->owner.text(sources[i].text));
                if (record && (record->is_class || !record->patterns.empty())) {
                    template_names.emplace(record->name.text(sources[i].text));
                    has_records = true;
                }
            }
            declarations.collect(i, sources[i].text, context.files[i].syntax.tree, pending);
        }
        declarations.resolve_types(pending);
        // Enum identities and ordinal constants can be embedded anywhere in
        // bound expressions. Keep syntax and refresh bindings on a schema edit.
        const bool types_changed = declarations != (previous->source_schema ? *previous->source_schema : context.declarations);
        if (has_records) {
            previous->source_schema = declarations;
            // Aliases still pending here may expose a specialization without
            // its template name appearing in a consumer's source.
            for (const auto& [index, ref] : pending.aliases)
                template_names.emplace(short_name(declarations.scalars[index].name));
            // A non-template factory can expose a generated record without its
            // caller ever spelling the type. Include such signatures by name.
            const auto record_names = template_names;
            for (std::size_t i = 0; i < sources.size(); ++i) {
                const auto& tree = context.files[i].syntax.tree;
                auto depends = [&](source_span span) {
                    const auto type = path_name(span.text(sources[i].text));
                    return type.contains('<') || record_names.contains(short_name(type.substr(0, type.find_first_of("*[?"))));
                };
                for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                    if (fn && ((fn->return_type && depends(*fn->return_type)) ||
                        std::ranges::any_of(fn->parameters, depends, &parameter::type)))
                        template_names.emplace(fn->name.text(sources[i].text));
                }
            }
        } else previous->source_schema.reset();
        const bool names_changed = template_names != previous->template_names;
        previous->template_names = std::move(template_names);
        context.declarations = std::move(declarations);
        context.class_destructors.clear();
        context.copy_constructors.clear();
        context.move_constructors.clear();
        context.methods.clear();
        context.method_templates.clear();
        context.virtual_tables.clear();
        auto reset_binding = [&](std::size_t i) -> detail::file_binding& {
            auto& file = context.files[i];
            auto syntax = std::move(file.syntax);
            syntax.tree.restore();
            file = {};
            file.syntax = std::move(syntax);
            return start_binding(i);
        };
        auto rebind = [&](std::size_t i) { reset_binding(i).bind_remaining(i); };

        detail::template_registry templates(context);
        for (std::size_t i = 0; i < sources.size(); ++i) {
            auto& cached = previous->files[i];
            const bool was_dependent = cached.uses_templates;
            if (sources[i].previous_index != i) cached.names = source_names(sources[i].text);
            // A lexical dependency also covers unfinished type annotations,
            // qualified names and newly introduced specializations.
            if (names_changed || sources[i].previous_index != i)
                cached.uses_templates = std::ranges::any_of(cached.names.identifiers, [&](const auto& name) { return previous->template_names.contains(name); });
            const auto& file = context.files[i];
            // Inferred callback signatures, like closures, are interned during binding.
            if (!bindings[i] && (!file.syntax.tree.annotations.empty() || !file.reflection_kinds.empty() || !file.syntax.tree.original_nodes.empty() || types_changed || was_dependent || cached.uses_templates || !file.receiver_calls.empty() || !file.closures.empty() || !file.function_addresses.empty() ||
                std::ranges::any_of(file.syntax.tree.nodes, [](const auto& node) {
                    if (const auto* fn = std::get_if<function_declaration>(&node.value))
                        return std::ranges::any_of(fn->parameters, [](const auto& p) { return p.default_value.has_value(); });
                    const auto* call = std::get_if<call_expression>(&node.value);
                    // Synthesized defaults were trimmed along with instances.
                    return call && (call->method || call->defaults_used);
                }) ||
                sources[i].previous_index != i || !file.template_definitions.empty() ||
                !file.function_arguments.empty() || !file.record_arguments.empty())) reset_binding(i);
            if (bindings[i]) templates.collect_concepts(*bindings[i]);
        }
        for (std::size_t i = 0; i < bindings.size(); ++i)
            if (bindings[i]) templates.collect_records(i, *bindings[i]);
        templates.publish_records(pending);
        exports after;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (!bindings[i]) continue;
            bindings[i]->bind_remaining(i);
            after.collect(context, bindings[i]->functions);
        }
        auto names = after.changes_from(before);
        // These signatures are still pending. In particular, an error in
        // the old body can become a valid inferred type on this edit.
        for (const auto& binding : bindings) {
            if (!binding) continue;
            for (const auto id : binding->functions)
                if (context.function_syntax(id).deduce_result) names.insert(context[id].name);
        }
        // Folded values are embedded in their callers. Invalidate both the
        // removed and introduced names when a source revision changes.
        for (const auto& [name, id] : context.constants)
            if (id.file_index >= bindings.size() || bindings[id.file_index]) names.insert(name);
        const auto old_constants = std::exchange(context.constants, {});
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            if (!bindings[i]) continue;
            const auto& file = context.files[i];
            const auto& tree = file.syntax.tree;
            for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* var = std::get_if<variable_declaration>(&tree[node].value);
                if (var && var->requires_constant) names.insert(qualify(file.scope.name, var->name.text(sources[i].text)));
            }
        }
        for (const auto& [name, forms] : context.instructions) names.insert(name);
        for (const auto& file : context.files) {
            for (const auto& ins : file.syntax.machines.instructions) names.insert(qualify(file.scope.name, ins.id.text));
        }
        // An inferred result or a constant can depend on another export.
        // Invalidate the transitive consumers before publishing signatures.
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [name, id] : old_constants) {
                if (id.file_index < bindings.size() && !names.contains(name) &&
                    previous->files[id.file_index].affected_by(context, names))
                    changed |= names.insert(name).second;
            }
            for (std::size_t i = 0; i < bindings.size(); ++i) {
                const auto& cached = previous->files[i];
                if (bindings[i] || !cached.affected_by(context, names)) continue;
                for (const auto id : cached.functions) {
                    if (context.function_syntax(id).deduce_result) changed |= names.insert(context[id].name).second;
                }
            }
        }
        std::vector<std::size_t> rebound;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            auto& cached = previous->files[i];
            const auto& machines = context.files[i].syntax.machines;
            // A target can acquire new overloads, inherited members and
            // helper signatures in another file without changing its own text.
            const bool machine_file = !machines.architectures.empty() || !machines.instructions.empty();
            if (!bindings[i] && (machine_file || (!names.empty() && cached.affected_by(context, names)))) rebind(i);
            if (bindings[i]) {
                rebound.push_back(i);
                cached.external_calls.clear();
                for (const auto& [name, calls] : bindings[i]->pending_calls) {
                    if (name.contains('.')) {
                        cached.external_calls.push_back(name);
                        bool ambiguous = false;
                        const auto qualifier = std::string_view(name).substr(0, name.rfind('.'));
                        const auto& scope = context.files[i].scope;
                        const auto imported = scope.imported_namespace(qualifier, ambiguous);
                        if (!imported.empty()) cached.external_calls.push_back(qualify(imported, short_name(name)));
                        // Keep the member key even for a call that failed before the method was added.
                        const auto type = context.declarations.resolve(scope, qualifier, ambiguous);
                        if (is_struct_type(type) || is_class_type(type))
                            cached.external_calls.push_back(method_key(context.declarations.native_definition(type).name, short_name(name)));
                    } else {
                        const auto& scope = context.files[i].scope;
                        cached.external_calls.push_back(qualify(scope.name, name));
                        for (const auto& imported : scope.imports) cached.external_calls.push_back(qualify(imported, name));
                    }
                }
            }
            detail::publish_functions(context, bindings[i] ? bindings[i]->functions : cached.functions, sources[i].text, bindings[i].has_value());
            detail::publish_constants(context, i, bindings[i].has_value());
        }

        // Resolve deferred signatures and template bodies before propagating
        // effects through the complete call graph.
        for (const auto i : rebound) templates.collect(i, *bindings[i]);
        templates.publish();
        machine::index_functions(context);
        std::vector<detail::file_binding*> active(bindings.size());
        for (const auto i : rebound) active[i] = &*bindings[i];
        detail::finish_bindings(active, templates);
        templates.bind_bodies();
        for (const auto i : rebound) templates.index_defaults(bindings[i]->semantics);
        for (const auto i : rebound) {
            // Inferred fields can still refine generated constructor
            // signatures until all default and template bodies are bound.
            previous->files[i].functions = std::move(bindings[i]->functions);
            bindings[i]->bind_machine_members();
            const auto& scope = context.files[i].scope;
            auto& calls = previous->files[i].external_calls;
            for (const auto& key : bindings[i]->semantics.operator_lookups) {
                calls.push_back(qualify(scope.name, key));
                for (const auto& imported : scope.imports) calls.push_back(qualify(imported, key));
            }
            previous->files[i].local_diagnostics = context.files[i].binding_diagnostics.size();
        }
        detail::bind_native_imports(context, index_only);
        detail::publish_closures(context, previous->effects);
        detail::infer_receivers(context);
        detail::check_construction(context);
        detail::bind_lifetimes(context, [&](std::size_t i) -> std::string_view { return sources[i].text; });
        if (previous->target == purpose::completion) return rebound;
        detail::plan_inlining(context);
        detail::infer_exceptions(context);
        detail::check_lifetime_paths(context);
        detail::bind_heap_provider(context);
        detail::bind_loop_specializations(context, [&](std::size_t i) { return sources[i].text; });
        detail::check_purity(context, previous->effects);
        detail::check_constant_time(context, previous->effects);
        detail::evaluate_constants(context);
        machine::bind_declarations(context);
        detail::analyze_closures(context);
        return rebound;
    }
} // namespace mamba
