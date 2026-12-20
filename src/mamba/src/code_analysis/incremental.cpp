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
        struct dependencies {
            std::vector<symbol_id> functions;
            std::vector<std::string> external_calls;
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

        // Callers retain symbol IDs. Even with an identical signature, adding
        // a local earlier in the defining file can change the function's ID.
        struct signature {
            struct parameter_info {
                std::string name;
                type_symbol type;
                borrow_kind borrow;
                bool has_default;
                bool operator==(const parameter_info&) const = default;
            };
            symbol_id id;
            type_symbol result;
            std::vector<parameter_info> parameters;
            bool unsafe_call;
            bool is_static;
            bool noreturn;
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
                    signature entry{ id, function.return_type, {}, syntax.unsafe_call, syntax.is_static, function.noreturn, { item.scalar } };
                    if (const auto* external = syntax.external()) {
                        entry.abi = external->abi;
                        if (external->imported) entry.mode = external->imported->mode;
                    }
                    for (const auto parameter : function.parameters) {
                        const auto& param = std::get<parameter_symbol>(context[parameter].value);
                        entry.scalars.push_back(context[parameter].scalar);
                        const auto& declared = syntax.parameters[entry.parameters.size()];
                        entry.parameters.push_back({ context[parameter].name, param.type, param.borrow, declared.default_value.has_value() });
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
        // Compare the source schema before publishing class fields and generated records.
        std::optional<declaration_index> source_schema;
        std::set<std::string, std::less<>> template_names;
        std::vector<dependencies> files;
        std::vector<detail::file_effects> effects;
    };

    incremental_compilation::incremental_compilation(language_pack language, bool trace_evaluation) :
        previous(std::make_unique<cache>()), language(std::move(language)) {
        context.trace_evaluation = trace_evaluation;
    }

    incremental_compilation::~incremental_compilation() = default;

    std::vector<std::size_t> incremental_compilation::update(std::span<const source_revision> sources, const c_header_calls& c_calls) {
        context.c_calls = c_calls;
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
            return bindings[i].emplace(detail::file_semantics{ context, context.files[i], sources[i].text }, effects);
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
        context.vector_providers.clear();
        auto reset_binding = [&](std::size_t i) -> detail::file_binding& {
            auto& file = context.files[i];
            auto syntax = std::move(file.syntax);
            file = {};
            file.syntax = std::move(syntax);
            return start_binding(i);
        };
        auto rebind = [&](std::size_t i) { reset_binding(i).bind_remaining(i); };

        detail::template_registry templates(context);
        for (std::size_t i = 0; i < sources.size(); ++i) {
            auto& cached = previous->files[i];
            const bool was_dependent = cached.uses_templates;
            if (names_changed || sources[i].previous_index != i) {
                cached.uses_templates = false;
                if (!previous->template_names.empty()) {
                    const auto text = sources[i].text;
                    // A lexical dependency also covers unfinished type annotations,
                    // qualified names and newly introduced specializations.
                    cached.uses_templates = std::visit([&](const auto& tokens) {
                        for (std::size_t j = 0; j < tokens.kinds.size(); ++j) {
                            if (tokens.kinds[j] == token_kind::identifier &&
                                previous->template_names.contains(text.substr(tokens.starts[j], tokens.lengths[j]))) return true;
                        }
                        return false;
                    }, lex({ 0, text }));
                }
            }
            const auto& file = context.files[i];
            // Inferred callback signatures, like closures, are interned during binding.
            if (!bindings[i] && (types_changed || was_dependent || cached.uses_templates || !file.receiver_calls.empty() || !file.closures.empty() || !file.function_addresses.empty() ||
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
            if (bindings[i] && !previous->template_names.empty()) templates.collect_records(i, *bindings[i]);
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
                cached.functions = std::move(bindings[i]->functions);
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
            detail::publish_functions(context, cached.functions, sources[i].text, bindings[i].has_value());
            detail::publish_constants(context, i, bindings[i].has_value());
        }

        // Resolve deferred signatures and template bodies before propagating
        // effects through the complete call graph.
        for (const auto i : rebound) templates.collect(i, *bindings[i]);
        templates.publish();
        machine::index_functions(context);
        std::vector<detail::file_binding*> active(bindings.size());
        for (const auto i : rebound) active[i] = &*bindings[i];
        detail::finish_bindings(active);
        templates.bind_bodies();
        for (const auto i : rebound) templates.index_defaults(bindings[i]->semantics);
        for (const auto i : rebound) {
            bindings[i]->bind_machine_members();
            previous->files[i].local_diagnostics = context.files[i].binding_diagnostics.size();
        }
        detail::bind_native_imports(context);
        detail::publish_closures(context, previous->effects);
        detail::infer_receivers(context);
        detail::plan_inlining(context);
        detail::infer_exceptions(context);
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
