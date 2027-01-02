#include <library_roles.h>
#include <code_analysis/binding/allocation.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/flow/closures.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/inlining.h>
#include <code_analysis/incremental.h>
#include <messages.h>

#include <code_analysis/parser/parse_members.h>
#include <code_analysis/binding/templates.h>

#include "binding/analysis_functions.h"
#include "proof/queries.h"
#include "binding/file_jobs.h"
#include "binding/incremental_analysis.h"

#include <algorithm>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mamba {
    namespace {
        struct identifier_hash {
            using is_transparent = void;
            std::size_t operator()(std::string_view name) const { return std::hash<std::string_view>{}(name); }
        };
        using identifier_set = std::unordered_set<std::string, identifier_hash, std::equal_to<>>;

        struct source_names {
            identifier_set identifiers;
            std::vector<std::string> directives;
            std::vector<std::size_t> dots;

            // A directive can cross a lexer chunk. Keep a trailing dot as a
            // possible member access until the next path component arrives.
            enum class path_state { none, keyword, component, dot };
            path_state path = path_state::none;
            std::size_t path_start = 0;

            void collect(std::string_view text, const lexed_chunk& chunk) {
                std::visit([&](const auto& tokens) {
                    for (std::size_t j = 0; j < tokens.kinds.size(); ++j) {
                        const auto kind = tokens.kinds[j];
                        const auto start = tokens.file_offset + tokens.starts[j];
                        const auto length = tokens.lengths[j];
                        if (kind == token_kind::namespace_keyword || kind == token_kind::import_keyword) {
                            path_start = start;
                            path = path_state::keyword;
                            directives.emplace_back(text.substr(start, length));
                        } else if (kind == token_kind::identifier && (path == path_state::keyword || path == path_state::dot)) {
                            if (path == path_state::dot) dots.pop_back();
                            path = path_state::component;
                            const auto end = path_start + directives.back().size();
                            directives.back().append(text.substr(end, start + length - end));
                        } else if (kind == token_kind::dot) {
                            dots.push_back(start);
                            path = path == path_state::component ? path_state::dot : path_state::none;
                        } else {
                            path = path_state::none;
                            if (kind == token_kind::identifier) {
                                // Probe with the source slice before constructing an owning
                                // key. Parameter names repeat across generated declarations.
                                const auto name = text.substr(start, length);
                                if (!identifiers.contains(name)) identifiers.emplace(name);
                            }
                        }
                    }
                }, chunk);
            }

            explicit source_names(std::string_view text) { collect(text, lex({ 0, text })); }
            source_names() = default;
        };

        struct dependencies {
            // Scopes and some generated symbols refer to source spellings.
            // The revision passed to update() need not outlive the call.
            std::shared_ptr<const std::string> text;
            std::vector<symbol_id> functions;
            std::vector<symbol_id> constants;
            std::vector<std::string> external_calls;
            source_names names;
            std::size_t local_diagnostics = 0;
            bool uses_templates = false;
            bool provider = false;

            void record_calls(const detail::file_binding& binding) {
                const auto& scope = binding.semantics.file.scope;
                const auto& context = binding.semantics.context;
                external_calls.clear();
                for (const auto& [name, calls] : binding.pending_calls) {
                    if (name.contains('.')) {
                        external_calls.push_back(name);
                        bool ambiguous = false;
                        const auto qualifier = std::string_view(name).substr(0, name.rfind('.'));
                        const auto imported = scope.imported_namespace(qualifier, ambiguous);
                        if (!imported.empty()) external_calls.push_back(qualify(imported, short_name(name)));
                        // Keep the member key even for a call that failed before the method was added.
                        const auto type = context.declarations.resolve(scope, qualifier, ambiguous);
                        if (is_struct_type(type) || is_class_type(type))
                            external_calls.push_back(method_key(context.declarations.native_definition(type).name, short_name(name)));
                    } else {
                        external_calls.push_back(qualify(scope.name, name));
                        for (const auto& imported : scope.imports) external_calls.push_back(qualify(imported, name));
                    }
                }
            }
        };

        bool replayable_body(const function_declaration& fn) {
            return fn.body() && fn.overloaded_operator == token_kind::bad_token &&
                !fn.constraint && !fn.is_lambda && !fn.contracts.batch && !fn.has_constant_parameters() &&
                fn.inlining == inline_policy::none && fn.machine_target.empty() && !fn.is_instruction;
        }

        bool simple_defaults(const function_declaration& fn, const syntax_tree* unchanged) {
            return std::ranges::all_of(fn.parameters, [&](const auto& p) {
                if (!p.default_value) return true;
                if (!unchanged) return false;
                if (p.default_from) return true;
                const auto& value = (*unchanged)[*p.default_value].value;
                return std::holds_alternative<literal_expression>(value) || std::holds_alternative<null_expression>(value);
            });
        }

        bool ordinary_function(const function_declaration& fn, const syntax_tree* unchanged = nullptr) {
            return fn.patterns.empty() && !fn.extension && !fn.owner.length && replayable_body(fn) && simple_defaults(fn, unchanged);
        }

        bool local_template(const syntax_tree& tree, const function_declaration& fn) {
            return !fn.patterns.empty() && (!fn.owner.length || fn.extension) && fn.evaluation == evaluation_policy::ordinary &&
                !fn.resumable() && !fn.interface_default && fn.constructor == constructor_kind::none && !fn.destructor &&
                replayable_body(fn) && simple_defaults(fn, &tree);
        }

        // Only ordinary functions can be replaced without allocating project-wide
        // slots for types, template instances, callbacks or machine declarations.
        bool ordinary_functions(const compilation_unit_result& file, const source_names& names) {
            // The heap provider is validated across the entire namespace,
            // including files with no explicit calls to the provider.
            if (file.scope.name == library_roles::heap_module) return false;
            const auto& tree = file.syntax.tree;
            if (file.syntax.has_errors() || !tree.annotations.empty() || !tree.concepts.empty() || !tree.error_sets.empty() || !tree.interfaces.empty() || !tree.extensions.empty() ||
                !tree.function_types.empty() || !file.function_addresses.empty() || !file.closures.empty() ||
                !file.indirect_calls.empty() || !file.instruction_calls.empty() || !file.access_overloads.empty() || !file.receiver_calls.empty() || !file.forwarded_calls.empty() ||
                !file.syntax.machines.architectures.empty() || !file.syntax.machines.instructions.empty() ||
                tree.nodes.size() != tree.root.index + 1 ||
                std::ranges::any_of(tree.nodes, [](const auto& node) { return bool(node.query); })) return false;
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            if (!unit.link_libraries.empty()) return false;
            // A field read through a bound local does not name another
            // namespace. Prove this for every dot in both revisions, including
            // the tentative rebind. Qualified types and methods still fall back.
            if (!names.dots.empty()) {
                std::size_t local = 0;
                for (std::size_t i = 0; i < tree.root.index; ++i) {
                    const auto* path = std::get_if<qualified_name_expression>(&tree.nodes[i].value);
                    if (!path || !path->qualifier.length || !path->member.length || path->path_prefix || path->pattern_arity) continue;
                    if (!std::ranges::binary_search(names.dots, path->dot_offset)) continue;
                    const auto receiver = file.binding_for({i});
                    if (!receiver || receiver->file_index != file.scope.file_index || receiver->index >= file.symbols.size()) return false;
                    const auto* value = file.expression_for({i});
                    if (!value || value->type == type_symbol::error) return false;
                    const auto& binding = file.symbols[receiver->index].value;
                    if (!std::holds_alternative<parameter_symbol>(binding) && !std::holds_alternative<variable_symbol>(binding)) return false;
                    ++local;
                }
                if (local != names.dots.size()) return false;
            }
            for (const auto node : unit.members) {
                const auto& value = tree[node].value;
                if (std::holds_alternative<namespace_directive>(value)) continue;
                const auto* fn = std::get_if<function_declaration>(&value);
                if (!fn || !ordinary_function(*fn)) return false;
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
                std::optional<std::size_t> scalar;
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
            std::optional<std::size_t> result_scalar;
            std::optional<external_abi> abi{};
            import_mode mode = import_mode::linked;

            bool operator==(const signature&) const = default;
        };

        struct exports {
            std::unordered_map<std::string, std::vector<signature>> declarations;

            void collect(const compilation_context& context, std::span<const symbol_id> functions, const identifier_set* observed = nullptr, bool declared_receivers = false) {
                for (const auto id : functions) {
                    const auto& item = context[id];
                    if (observed && !observed->contains(item.name)) continue;
                    const auto& function = std::get<function_symbol>(item.value);
                    const auto& syntax = context.function_syntax(id);
                    signature entry{ id, function.return_type, syntax.result_reference, syntax.contracts.result_sources, {}, syntax.unsafe_call, syntax.is_static, syntax.visibility, function.noreturn, syntax.deduce_result, item.scalar };
                    if (const auto* external = syntax.external()) {
                        entry.abi = external->abi;
                        if (external->imported) entry.mode = external->imported->mode;
                    }
                    entry.parameters.reserve(function.parameters.size());
                    for (const auto parameter : function.parameters) {
                        const auto& param = std::get<parameter_symbol>(context[parameter].value);
                        const auto& declared = syntax.parameters[entry.parameters.size()];
                        // Before receiver inference a fresh 'this' can still
                        // be writable even if its previous body only read it.
                        const auto borrow = declared_receivers && syntax.has_receiver() && entry.parameters.empty() ? syntax.receiver_access : param.borrow;
                        entry.parameters.push_back({ context[parameter].name, param.type, borrow, param.reference, declared.default_value.has_value(), context[parameter].scalar });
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
        identifier_set template_names;
        std::vector<dependencies> files;
        std::vector<detail::file_effects> effects;

        // Template families hold pointers into the bindings. Keep their
        // addresses stable until the next change to the declaration graph.
        struct template_state {
            compilation_context& context;
            std::vector<std::optional<detail::file_binding>> bindings;
            detail::template_registry::selection_calls selections;
            detail::template_registry registry;
            detail::incremental_analysis analysis;
            std::optional<detail::analysis_functions> function_index;

            // The output of these passes lives in the context. Retain only
            // successful runs, as diagnostics are discarded at every rebind.
            struct declaration_checks {
                bool imports = false;
                bool construction = false;
                bool inlining = false;
                bool constant_time = false;
                bool machines = false;
            } clean;

            // Records requested only by the current edit follow all stable IDs.
            // This includes nested field types and implicit iterator records.
            struct local_records {
                std::size_t consumer;
                std::size_t first;
            };
            std::optional<local_records> local;
            // Keep at most one previously successful request across an
            // unresolved argument. The failed call itself remains unbound.
            std::optional<symbol_id> suspended;
            // Share one bounded budget across the variants of a single call.
            // Only the active arguments are visible to editor queries.
            struct alternatives {
                std::size_t consumer;
                static constexpr std::size_t limit = 32;
                static constexpr std::size_t max_variants = 4;
                std::size_t retained;
                struct variant {
                    symbol_id root;
                    std::vector<symbol_id> instances;
                    std::optional<symbol_id> failed_assertion{};
                };
                std::optional<variant> active;
                std::vector<variant> inactive;
                // A failed deduction can remove the local caller entirely.
                // Until that edge is proved again, no parent ID is usable.
                std::optional<source_span> detached;
                std::vector<std::size_t> providers;
                using arguments = decltype(compilation_unit_result::function_arguments)::node_type;
                std::vector<std::pair<std::size_t, arguments>> hidden;

                alternatives(std::size_t consumer, std::size_t retained) : consumer(consumer), retained(retained) {}

                static bool literal_predicate(const compilation_context& context, symbol_id id) {
                    const auto& fn = context.function_syntax(id);
                    if (fn.evaluation != evaluation_policy::immediate || !fn.parameters.empty() || !fn.body()) return false;
                    const auto& tree = context.files[id.file_index].syntax.tree;
                    const auto* block = std::get_if<block_statement>(&tree[*fn.body()].value);
                    if (!block || block->statements.size() != 1) return false;
                    const auto* result = std::get_if<return_statement>(&tree[block->statements.front()].value);
                    if (!result || !result->expression) return false;
                    const auto* literal = std::get_if<literal_expression>(&tree[*result->expression].value);
                    return literal && std::holds_alternative<bool>(literal->value);
                }

                bool track_providers(const compilation_context& context, std::span<const symbol_id> group) {
                    for (const auto id : group) {
                        const auto& provider = context.files[id.file_index];
                        if (!provider.closures.empty() || !provider.binding_diagnostics.empty()) return false;
                        // Reflection metadata belongs to specific syntax
                        // nodes. An unrelated declaration in the provider can
                        // reflect types without this specialization doing so.
                        if (!provider.reflection_kinds.empty()) {
                            const auto& fn = context.function_syntax(id);
                            if (fn.evaluation != evaluation_policy::immediate || !fn.body()) return false;
                            const auto& tree = provider.syntax.tree;
                            const auto scope = tree[std::get<function_symbol>(context[id].value).declaration].span;
                            if (std::ranges::any_of(provider.reflection_kinds, [&](const auto& item) {
                                if (item.first >= tree.nodes.size() || !scope.length) return true;
                                const auto span = tree.nodes[item.first].span;
                                return span.offset >= scope.offset && span.offset < scope.offset + scope.length;
                            })) return false;
                        }
                        if (!std::ranges::contains(providers, id.file_index)) providers.push_back(id.file_index);
                    }
                    return true;
                }

                void set_inactive_parent(compilation_context& context, std::optional<symbol_id> parent) const {
                    for (const auto& group : inactive)
                        context.files[group.root.file_index].instantiation_sites.at(group.root.index).parent = parent;
                }

                void relocate(compilation_context& context, source_span name) const {
                    if (active) context.files[active->root.file_index].instantiation_sites.at(active->root.index).call = name;
                    for (const auto& group : inactive)
                        context.files[group.root.file_index].instantiation_sites.at(group.root.index).call = name;
                }

                // Only a custom assertion in an exclusively owned instance
                // can be withdrawn with its argument variant. Other errors
                // can change ordinary callers in the same provider.
                bool track_assertions(const compilation_context& context) {
                    for (const auto i : providers) {
                        for (const auto& issue : context.files[i].binding_diagnostics) {
                            if (!active || !issue.custom_assertion || !issue.instance || !issue.argument || issue.argument->file_index != consumer ||
                                !std::ranges::contains(active->instances, *issue.instance)) return false;
                            if (active->failed_assertion && active->failed_assertion != issue.instance) return false;
                            active->failed_assertion = issue.instance;
                        }
                    }
                    return true;
                }

                void hide_inactive(compilation_context& context) {
                    for (const auto& group : inactive) {
                        for (const auto id : group.instances) {
                            auto entry = context.files[id.file_index].function_arguments.extract(id.index);
                            if (entry) hidden.emplace_back(id.file_index, std::move(entry));
                        }
                    }
                }

                void restore(compilation_context& context) {
                    for (auto& [i, entry] : hidden) context.files[i].function_arguments.insert(std::move(entry));
                    hidden.clear();
                }
            };
            std::optional<alternatives> variants;
            std::optional<symbol_id> active_variant() const {
                if (variants && variants->active) return variants->active->root;
                return {};
            }
            bool checks_pending = false;
            // Replacing this file cannot introduce a reference to it from
            // another file. A different consumer invalidates that proof.
            std::optional<std::size_t> independent;

            template_state(compilation_context& context, purpose target) :
                context(context), bindings(context.files.size()), registry(context, target == purpose::editor ? &selections : nullptr) {}
        };
        std::unique_ptr<template_state> instances;

        detail::file_binding& start_binding(template_state& state, std::size_t i, const source_revision& source) {
            auto& slot = state.bindings[i];
            slot.reset();
            auto& cached = files[i];
            cached.provider = source.dependency || source.index_only;
            auto text = source.text;
            if (target != purpose::completion) {
                if (!cached.text || source.previous_index != i) {
                    const auto& storage = source.storage;
                    cached.text = storage && storage->data() == text.data() && storage->size() == text.size()
                        ? storage : std::make_shared<const std::string>(text);
                }
                text = *cached.text;
            }
            effects[i] = {};
            auto& binding = slot.emplace(detail::file_semantics{ state.context, state.context.files[i], text }, effects[i]);
            binding.signatures_only = source.dependency && (target != purpose::full || source.index_only);
            return binding;
        }

        std::vector<bool> invalidate_callers(template_state& state, std::span<const source_revision> sources, const exports& before, const decltype(compilation_context::constants)& old_constants, const identifier_set& observed) const {
            auto& context = state.context;
            const auto& bindings = state.bindings;
            std::vector<bool> affected(bindings.size());
            // A full bind republishes every constant and has no cached
            // callers that need a comparison of old and new signatures.
            if (observed.empty() || std::ranges::all_of(bindings, [](const auto& binding) { return binding.has_value(); })) return affected;
            exports after;
            for (const auto& binding : bindings)
                if (binding) after.collect(context, binding->functions, &observed);
            auto names = after.changes_from(before);
            // These signatures are still pending. In particular, an error in
            // the old body can become a valid inferred type on this edit.
            for (const auto& binding : bindings) {
                if (!binding) continue;
                for (const auto id : binding->functions)
                    if (context.function_syntax(id).deduce_result && observed.contains(context[id].name)) names.insert(context[id].name);
            }
            // Folded values are embedded in their callers. Invalidate both the
            // removed and introduced names when a source revision changes.
            for (const auto& [name, id] : old_constants)
                if ((id.file_index >= bindings.size() || bindings[id.file_index]) && observed.contains(name)) names.insert(name);
            for (std::size_t i = 0; i < bindings.size(); ++i) {
                if (!bindings[i]) continue;
                const auto& file = context.files[i];
                const auto& tree = file.syntax.tree;
                for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto* var = std::get_if<variable_declaration>(&tree[node].value);
                    if (!var || !var->requires_constant) continue;
                    auto name = qualify(file.scope.name, var->name.text(sources[i].text));
                    if (observed.contains(name)) names.insert(std::move(name));
                }
            }
            for (const auto& [name, forms] : context.instructions) names.insert(name);
            for (const auto& file : context.files) {
                for (const auto& ins : file.syntax.machines.instructions) names.insert(qualify(file.scope.name, ins.id.text));
            }
            if (names.empty()) return affected;

            // Only folded constants and deduced results propagate a change
            // through an otherwise unchanged file. Build their reverse edges
            // once, including all producers of an overloaded name.
            std::unordered_multimap<std::string_view, std::size_t> producers;
            for (const auto& [name, id] : old_constants)
                if (id.file_index < bindings.size() && !bindings[id.file_index] && observed.contains(name)) producers.emplace(name, id.file_index);
            for (std::size_t i = 0; i < bindings.size(); ++i) {
                if (bindings[i]) continue;
                for (const auto id : files[i].functions)
                    if (context.function_syntax(id).deduce_result) producers.emplace(context[id].name, i);
            }

            std::vector<std::vector<std::size_t>> callers(bindings.size());
            std::vector<std::size_t> pending;
            auto invalidate = [&](std::size_t i) {
                if (affected[i]) return;
                affected[i] = true;
                pending.push_back(i);
            };
            for (std::size_t i = 0; i < bindings.size(); ++i) {
                if (bindings[i]) continue;
                auto depends = [&](const std::string& name) {
                    if (names.contains(name)) return true;
                    const auto [first, last] = producers.equal_range(name);
                    for (auto it = first; it != last; ++it)
                        if (it->second != i) callers[it->second].push_back(i);
                    return false;
                };
                // Adding a declaration can resolve a missing call or make a
                // previously unique function in another file a duplicate.
                if (std::ranges::any_of(files[i].external_calls, depends) ||
                    std::ranges::any_of(files[i].functions, [&](symbol_id id) { return depends(context[id].name); }))
                    invalidate(i);
            }
            for (std::size_t next = 0; next < pending.size(); ++next)
                for (const auto caller : callers[pending[next]]) invalidate(caller);
            return affected;
        }

        static void restore_provider_effects(compilation_context& context, std::size_t index, const source_revision& source) {
            if (source.effects.empty() || !source.dependency) return;
            auto& file = context.files[index];
            for (auto& symbol : file.symbols) {
                auto* fn = std::get_if<function_symbol>(&symbol.value);
                if (!fn || fn->default_inputs || file.flow_for(fn->declaration)) continue;
                const auto& decl = std::get<function_declaration>(file.syntax.tree[fn->declaration].value);
                if (decl.template_origin || decl.is_lambda || !decl.name.length) continue;
                const auto it = std::ranges::lower_bound(source.effects, decl.name.offset, {}, &indexed_effects::offset);
                if (it == source.effects.end() || it->offset != decl.name.offset || it->name != decl.name.text(source.text)) continue;
                exception_set exceptions;
                for (const auto& effect : it->exceptions) {
                    auto type = type_symbol::void_type;
                    if (!effect.enumeration.empty()) {
                        const auto entry = context.declarations.types.find(effect.enumeration);
                        if (entry == context.declarations.types.end() || !is_enum_type(entry->second) ||
                            static_cast<std::size_t>(effect.ordinal) >= context.declarations.definition(entry->second).members.size())
                            throw std::logic_error("inconsistent provider exception");
                        type = entry->second;
                    }
                    exceptions.insert({type, effect.ordinal});
                }
                fn->exceptions = std::move(exceptions);
                fn->inferred_pure = it->pure;
                fn->inferred_noalloc = it->noalloc;
                fn->inferred_isolated = it->isolated;
                fn->indexed_effects = true;
            }
        }

        void analyze(template_state& state, std::span<const source_revision> sources, const std::set<std::size_t>& index_only, std::optional<std::size_t> changed = {}, bool same_declarations = false) {
            auto& context = state.context;
            auto& analysis = state.analysis;
            const bool cacheable = state.registry.instance_count() != 0;
            const auto diagnostics = [&] {
                std::size_t count = 0;
                for (const auto& file : context.files) count += file.binding_diagnostics.size();
                return count;
            };
            const auto check_declarations = [&](bool& clean, auto run) {
                if (target != purpose::editor || !cacheable) return run();
                if (changed && same_declarations && clean) return;
                const auto start = diagnostics();
                run();
                clean = start == diagnostics();
            };
            if (analysis.static_imports.empty()) {
                analysis.static_imports.reserve(sources.size());
                for (std::size_t i = 0; i < sources.size(); ++i) {
                    analysis.static_imports.push_back(sources[i].static_imports_only);
                    if (target == purpose::editor) restore_provider_effects(context, i, sources[i]);
                }
            }
            check_declarations(state.clean.imports, [&] { detail::bind_native_imports(context, index_only); });
            // Reused files already contain their lowered closures and effects.
            // A consumer introducing a closure takes the rebuild path.
            if (!instances || state.checks_pending) detail::publish_closures(context, effects);
            state.checks_pending = false;
            // A rebound method needs its receiver mode inferred again. No
            // other file can call into an independent consumer, so this need
            // not invalidate later checks in unrelated files.
            const bool methods = changed && (!context.files[*changed].function_arguments.empty() ||
                std::ranges::any_of(files[*changed].functions, [&](auto id) { return context.function_syntax(id).has_receiver(); }));
            if (changed) {
                const auto& file = context.files[*changed];
                if (!file.access_overloads.empty() || !file.forwarded_calls.empty() ||
                    (!methods && (!file.access_writes.empty() || std::ranges::any_of(file.receiver_calls, [](const auto& call) { return call.enclosing_receiver.has_value(); })))) changed.reset();
            }
            std::optional<std::size_t> all_receivers;
            analysis.receivers.update(context, methods ? all_receivers : changed, [&](auto local) {
                if (!local) return detail::infer_receivers(context);
                // Free functions have no receiver of their own. Their only
                // obligation is to respect the already inferred callee mode.
                auto& file = context.files[*local];
                for (const auto& call : file.receiver_calls) {
                    if (call.read_only && std::get<function_symbol>(context[call.callee].value).mutable_receiver)
                        file.binding_diagnostics.push_back({ call.site, file.syntax.language(msg::mutable_receiver) });
                }
            });
            check_declarations(state.clean.construction, [&] { detail::check_construction(context); });
            const detail::source_lookup source = [&](std::size_t i) { return sources[i].text; };
            if (target == purpose::completion) return detail::bind_lifetimes(context, source);
            if (cacheable) {
                const auto types = context.erased_types;
                const auto borrows = context.erased_borrows;
                detail::bind_lifetimes(context, source, analysis, changed);
                // A new dynamic payload changes the possible copy/destructor
                // effects even in files without a reference to this consumer.
                if (types != context.erased_types || borrows != context.erased_borrows) {
                    changed.reset();
                    analysis.extension.reset();
                }
            } else detail::bind_lifetimes(context, source);
            const bool same_functions = changed && same_declarations && state.function_index && state.function_index->matches_flows(context, *changed);
            if (!same_functions) state.function_index.emplace(context);
            const auto& functions = *state.function_index;
            check_declarations(state.clean.inlining, [&] { detail::plan_inlining(context, functions.definitions); });
            detail::analyze_closures(context);
            if (cacheable) detail::infer_exceptions(context, analysis, changed, functions.resumable);
            else detail::infer_exceptions(context);
            if (cacheable) detail::check_lifetime_paths(context, analysis, changed);
            else detail::check_lifetime_paths(context);
            detail::bind_heap_provider(context);
            // An independent consumer without an allocation candidate cannot
            // change a callee's summary. The standard roots also depend on
            // their exact source, even if the declared signatures match.
            const bool reuse_allocations = same_functions && changed && context.allocations &&
                context.files[*changed].scope.name != library_roles::pages && context.files[*changed].scope.name != library_roles::allocator &&
                !std::ranges::contains(functions.allocations, *changed, &symbol_id::file_index);
            if (!reuse_allocations) detail::bind_allocation_roots(context, source);
            detail::bind_loop_specializations(context, source, functions.batches);
            if (cacheable) detail::check_purity(context, effects, functions.flows, analysis, changed);
            else detail::check_purity(context, effects, functions.flows, 0);
            check_declarations(state.clean.constant_time, [&] { detail::check_constant_time(context, effects); });
            std::vector<symbol_id> inactive_assertions;
            if (state.variants) {
                for (const auto& group : state.variants->inactive)
                    if (group.failed_assertion) inactive_assertions.push_back(*group.failed_assertion);
            }
            if (cacheable) detail::evaluate_constants(context, functions, analysis, changed, reuse_allocations, inactive_assertions);
            else detail::evaluate_constants(context, functions);
            check_declarations(state.clean.machines, [&] { machine::bind_declarations(context); });
            proof::explain_queries(context);
        }

        // Keep source node IDs for records, enums and generated constructors
        // only if the entire prefix containing those declarations is unchanged.
        static bool stable_data_declaration(const syntax_tree& tree, const syntax_value& value, std::string_view text) {
            if (std::holds_alternative<enum_declaration>(value)) return true;
            const auto literal = [&](std::optional<node_id> initializer) {
                return !initializer || std::holds_alternative<literal_expression>(tree[*initializer].value);
            };
            if (const auto* fn = std::get_if<function_declaration>(&value)) {
                if (fn->constructor == constructor_kind::none) {
                    if (!fn->owner.length || !fn->body() || fn->extension || fn->deduce_result || fn->asynchronous || fn->yielding ||
                        fn->evaluation != evaluation_policy::ordinary || fn->overloaded_operator != token_kind::bad_token ||
                        !fn->machine_target.empty() || fn->has_constant_parameters() || fn->constraint || fn->destructor) return false;
                } else if (fn->constructor != constructor_kind::field_defaults && fn->constructor != constructor_kind::primary) return false;
                return fn->patterns.empty() && std::ranges::all_of(fn->parameters, literal, &parameter::default_value);
            }
            const auto* decl = std::get_if<native_type_declaration>(&value);
            if (!decl || !decl->fields || decl->is_class || decl->is_interface || decl->is_annotation || decl->is_union ||
                !decl->patterns.empty() || !decl->interfaces.empty() || !decl->variants.empty() || decl->enum_owner.length ||
                !decl->properties.empty() || !decl->mapped_fields.empty() || !decl->lifetime_permissions.empty() ||
                decl->has_destructor || decl->explicit_copy || decl->initialized_base || !decl->fieldwise_constructor) return false;
            return std::ranges::all_of(*decl->fields, [&](const auto& field) {
                return field.type.length && !field.type.text(text).contains('<') && literal(field.initializer);
            });
        }

        // Compare all text outside ordinary bodies, including contracts,
        // modifiers and the entire source of locally replayed templates.
        std::optional<std::vector<std::string_view>> consumer_declarations(const parse_result& syntax, std::string_view text, const compilation_unit_result* prior, bool ignore_private_arguments = false) const {
            const auto& tree = syntax.tree;
            if (!syntax.lexical.diagnostics.empty() || !tree.annotations.empty() || !tree.concepts.empty() || !tree.error_sets.empty() || !tree.interfaces.empty() || !tree.extensions.empty() ||
                !tree.function_types.empty() || !syntax.machines.architectures.empty() || !syntax.machines.instructions.empty() ||
                syntax.has_constant_evaluation ||
                std::ranges::any_of(tree.nodes, [](const auto& node) {
                    return node.query || std::holds_alternative<lambda_expression>(node.value);
                })) return {};
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            if (!unit.link_libraries.empty()) return {};
            std::vector<std::string_view> parts;
            auto errors = std::ranges::count(syntax.syntax_diagnostics, diagnostic_severity::error, &syntax_diagnostic::severity);
            std::size_t start = 0;
            for (const auto node : unit.members) {
                const auto& value = tree[node].value;
                if (std::holds_alternative<namespace_directive>(value)) continue;
                if (target == purpose::editor && node.index > tree.root.index) {
                    const auto* instance = std::get_if<function_declaration>(&value);
                    if (instance && instance->template_origin) continue;
                    if (instance && prior) {
                        const auto id = prior->symbol_for(node);
                        if (id && id->file_index == prior->scope.file_index &&
                            std::get<function_symbol>(prior->symbols[id->index].value).default_inputs) continue;
                    }
                }
                if (target == purpose::editor && stable_data_declaration(tree, value, text)) {
                    // A type can follow a function. Pin the complete prefix
                    // through the last declaration that keeps source node IDs,
                    // including any earlier bodies that could shift them.
                    parts.clear();
                    start = 0;
                    continue;
                }
                const auto* fn = std::get_if<function_declaration>(&value);
                if (target == purpose::editor && fn && local_template(tree, *fn)) continue;
                if (!fn || !ordinary_function(*fn, target == purpose::editor ? &tree : nullptr) || fn->deduce_result || fn->yielding || fn->evaluation != evaluation_policy::ordinary) return {};
                if (fn->asynchronous && !fn->return_type) return {};
                const auto body = tree[*fn->body()].span;
                if (body.offset < start || body.offset + body.length > text.size()) return {};
                // Recovery inside a delimited body cannot change a declaration
                // outside it. A missing ')' can be reported on the final
                // brace itself. A missing brace or broken signature still can.
                if (errors && body.text(text).starts_with('{') && body.text(text).ends_with('}')) {
                    for (const auto& diagnostic : syntax.syntax_diagnostics) {
                        if (diagnostic.severity == diagnostic_severity::error && diagnostic.span.offset > body.offset &&
                            diagnostic.span.offset < body.offset + body.length && diagnostic.span.offset + diagnostic.span.length <= body.offset + body.length) --errors;
                    }
                }
                if (ignore_private_arguments && fn->contracts.file_private) {
                    const auto skip_arguments = [&](source_span span) {
                        const auto type = span.text(text);
                        const auto open = type.find('<');
                        if (open == type.npos || !type.ends_with('>')) return;
                        parts.push_back(text.substr(start, span.offset + open + 1 - start));
                        start = span.offset + span.length - 1;
                    };
                    for (const auto& parameter : fn->parameters) skip_arguments(parameter.type);
                    if (fn->return_type) skip_arguments(*fn->return_type);
                }
                parts.push_back(text.substr(start, body.offset - start));
                start = body.offset + body.length;
            }
            if (errors) return {};
            parts.push_back(text.substr(start));
            return parts;
        }

        static bool local_record(type_symbol type, std::size_t first) {
            return is_struct_type(type) && static_cast<std::size_t>(type) >= first_struct_type + first;
        }

        // An ordinary request can disappear if another file keeps it alive.
        // Records in the consumer's private suffix can instead be released.
        struct reusable_records {
            std::unordered_set<type_symbol> types;
            std::size_t first_local;

            reusable_records(const compilation_context& context, std::size_t index, std::size_t first) : first_local(first) {
                for (const auto& other : context.files) {
                    if (&other == &context.files[index]) continue;
                    for (const auto& [name, type] : other.record_annotations)
                        if (!other.record_arguments.contains(type)) types.insert(type);
                }
            }

            bool contains(type_symbol type) const {
                return types.contains(type) || local_record(type, first_local);
            }

            bool retains(const auto& old, const auto& next) const {
                for (const auto& [name, type] : old) {
                    if (contains(type)) continue;
                    const auto it = next.find(name);
                    if (it == next.end() || it->second != type) return false;
                }
                return true;
            }

            bool compatible_signatures(const compilation_context& context, const exports& before, const exports& after) const {
                if (before.declarations.size() != after.declarations.size()) return false;
                for (const auto& [name, signatures] : before.declarations) {
                    const auto found = after.declarations.find(name);
                    if (found == after.declarations.end() || signatures.size() != 1 || found->second.size() != 1) return false;
                    const auto& next = found->second.front();
                    if (signatures.front() == next) continue;
                    auto expected = signatures.front();
                    if (!context.function_syntax(next.id).contracts.file_private || expected.parameters.size() != next.parameters.size()) return false;
                    // While typing, an unresolved argument requests no instance.
                    const auto reusable = [&](type_symbol type) { return type == type_symbol::error || contains(type); };
                    if (reusable(expected.result) && reusable(next.result)) expected.result = next.result;
                    for (std::size_t i = 0; i < expected.parameters.size(); ++i) {
                        auto& type = expected.parameters[i].type;
                        if (reusable(type) && reusable(next.parameters[i].type)) type = next.parameters[i].type;
                    }
                    if (expected != next) return false;
                }
                return true;
            }
        };

        // Local specializations disappear on each rebind. A generated
        // call may reuse an external root already tracked at a direct call.
        // If the local body itself owns that root, its parent ID and the
        // requesting call must survive the edit together.
        bool local_instances(const compilation_context& context, const compilation_unit_result& file, std::vector<symbol_id>& nested) const {
            if (file.instantiation_sites.size() != file.function_arguments.size()) return false;
            for (const auto& [key, site] : file.instantiation_sites) {
                if (!file.function_arguments.contains(key) || site.file_index != file.scope.file_index ||
                    (site.parent && site.parent->file_index != file.scope.file_index)) return false;
            }
            const auto& tree = file.syntax.tree;
            for (auto i = tree.root.index + 1; i < tree.nodes.size(); ++i) {
                const auto id = file.binding_for({i});
                if (!id || id->file_index == file.scope.file_index) continue;
                const auto& owner = context.files[id->file_index];
                if (!owner.function_arguments.contains(id->index) || std::ranges::contains(nested, *id)) continue;
                const auto site = owner.instantiation_sites.find(id->index);
                if (site == owner.instantiation_sites.end() || site->second.file_index != file.scope.file_index) return false;
                const auto& request = site->second;
                if (!request.parent) {
                    const auto root = request_site(file, *id);
                    if (!root || root->offset != request.call.offset || root->length != request.call.length) return false;
                    continue;
                }
                // A local ID can be reused for a different generated body.
                // Verify the actual edge, including its original source span.
                if (request.parent->file_index != file.scope.file_index || !file.function_arguments.contains(request.parent->index) ||
                    request_site(file, *id) || nested.size() == template_state::alternatives::limit) return false;
                if (std::ranges::none_of(effects[file.scope.file_index].sites, [&](const auto& edge) {
                    return edge.kind == detail::effect_kind::call && edge.target == id && edge.function == *request.parent &&
                        edge.span.offset == request.call.offset && edge.span.length == request.call.length;
                })) return false;
                nested.push_back(*id);
            }
            return true;
        }

        // Compare requests in syntax order. Losing a request can invalidate
        // the first call site or the numbering of later instances even if no
        // new specialization was created.
        static auto template_calls(const compilation_context& context, const compilation_unit_result& file) {
            std::vector<symbol_id> calls;
            std::vector<type_symbol> constructors;
            for (std::size_t i = 0; i < file.syntax.tree.root.index; ++i) {
                const auto id = file.binding_for({i});
                if (id && id->file_index != file.scope.file_index && context.files[id->file_index].function_arguments.contains(id->index)) calls.push_back(*id);
                if (const auto it = file.record_constructors.find(i); it != file.record_constructors.end()) constructors.push_back(it->second);
            }
            return std::pair{std::move(calls), std::move(constructors)};
        }

        // Ordinary free functions cannot be virtual targets or special
        // members. A direct use, an address or an instruction operand in
        // another file can still depend on their inferred body contracts.
        bool independent_consumer(const compilation_context& context, std::size_t index) const {
            if (instances->independent == index) return true;
            const auto references = [index](const auto& entry) { return entry.second.file_index == index; };
            for (std::size_t i = 0; i < context.files.size(); ++i) {
                if (i == index) continue;
                const auto& other = context.files[i];
                if ((other.main_arguments && other.main_arguments->file_index == index) || (other.main_cleanup && other.main_cleanup->file_index == index)) return false;
                if (std::ranges::any_of(other.bindings, references) || std::ranges::any_of(other.function_addresses, references) ||
                    std::ranges::any_of(other.instruction_slots, references) || std::ranges::any_of(other.instruction_values, references)) return false;
                for (const auto& site : effects[i].sites)
                    if (site.target && site.target->file_index == index) return false;
            }
            instances->independent = index;
            return true;
        }

        // Shared instance numbering and evaluator budgets require a full
        // replay when either revision can specialize or execute a call.
        static bool local_constants(const compilation_context& context, const compilation_unit_result& file) {
            if (!file.instruction_calls.empty() || !file.instances.empty()) return false;
            // A late constant in a different file may be propagated after
            // this one. A cached final value would change that ordering.
            for (const auto& [node, id] : file.constant_references) {
                const auto& owner = context.files[id.file_index];
                const auto& variable = std::get<variable_symbol>(context[id].value);
                const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                if (decl.initializer.index >= owner.expressions.size()) return false;
                const auto& value = owner.expressions[decl.initializer.index];
                if (!value || std::holds_alternative<std::monostate>(value->constant)) return false;
            }
            const auto& nodes = file.syntax.tree.nodes;
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                if (std::holds_alternative<binary_expression>(nodes[i].value)) {
                    const auto* value = file.expression_for({i});
                    if (value && is_text(value->type)) return false;
                }
                if (!std::holds_alternative<call_expression>(nodes[i].value)) continue;
                const auto id = file.symbol_for({i});
                if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) continue;
                const auto& fn = context.function_syntax(*id);
                if (fn.evaluation != evaluation_policy::ordinary || fn.has_constant_parameters()) return false;
            }
            return true;
        }

        bool records_stay_local(const template_state& state, std::size_t index, std::size_t first) const {
            if (!state.registry.can_release_records(first) || !independent_consumer(state.context, index)) return false;
            for (std::size_t i = 0; i < files.size(); ++i) {
                if (i == index) continue;
                const auto& other = state.context.files[i];
                if (other.binding_diagnostics.size() != files[i].local_diagnostics) return false;
                for (const auto& [name, type] : other.record_annotations)
                    if (local_record(type, first)) return false;
            }
            return true;
        }

        using relocated_sites = std::map<std::pair<std::size_t, std::size_t>, symbol_id>;

        struct consumer_requests {
            relocated_sites moved;
            std::optional<symbol_id> unmatched;
            std::vector<symbol_id> nested;
        };

        static bool same_request(const compilation_context& context, std::size_t index, symbol_id id, const relocated_sites& moved_calls, bool failed) {
            const auto& file = context.files[index];
            const auto& owner = context.files[id.file_index];
            const auto site = owner.instantiation_sites.find(id.index);
            if (site == owner.instantiation_sites.end() || site->second.file_index != index || site->second.parent) return false;
            auto name = site->second.call;
            for (const auto& [span, target] : moved_calls)
                if (target == id) name.offset = span.first;
            const auto matches = [&](source_span span) { return span.offset == name.offset && span.length == name.length; };
            if (failed) {
                const auto origin = context.function_syntax(id).template_origin;
                if (!origin) return false;
                const auto definition = owner.template_definitions.find(origin->index);
                if (definition == owner.template_definitions.end()) return false;
                // Check the actual candidate, not the spelling of a translated error.
                if (!std::ranges::any_of(file.binding_diagnostics, [&](const auto& diagnostic) {
                    return matches(diagnostic.span) && diagnostic.severity == diagnostic_severity::error &&
                        diagnostic.candidates.size() == 1 && diagnostic.candidates.front() == definition->second.primary;
                })) return false;
            }
            for (std::size_t i = 0; i < file.syntax.tree.root.index; ++i) {
                const auto* call = std::get_if<call_expression>(&file.syntax.tree.nodes[i].value);
                if (call && matches(call->name)) return failed ? !file.binding_for({i}) : file.binding_for({i}) == id;
            }
            return false;
        }

        // A specialization may have requested helpers that other callers
        // share. Follow first-instantiation parents, then keep every subtree
        // with a live incoming call. Never detach a shared root.
        std::vector<symbol_id> exclusive_instances(const template_state& state, symbol_id root, std::size_t consumer) const {
            const auto& context = state.context;
            // A compile-time concept can create a predicate before overload
            // selection finishes. Admit only independent Boolean literals
            // owned by this same provider. A shared predicate stays live.
            auto parent = [&](symbol_id child, const instantiation_site& site) -> std::optional<symbol_id> {
                if (site.parent) return site.parent;
                if (site.file_index != root.file_index || child.file_index == consumer) return {};
                const auto found = state.selections.owners.find({child.file_index, child.index});
                if (found == state.selections.owners.end() || found->second != root ||
                    !template_state::alternatives::literal_predicate(context, child)) return {};
                return root;
            };
            std::vector<symbol_id> result{root};
            for (std::size_t j = 0; j < result.size(); ++j) {
                for (std::size_t i = 0; i < context.files.size(); ++i) {
                    for (const auto& [id, site] : context.files[i].instantiation_sites) {
                        if (parent({i, id}, site) != result[j]) continue;
                        if (result.size() == template_state::alternatives::limit) return {};
                        result.push_back({i, id});
                    }
                }
            }
            std::size_t count;
            do {
                count = result.size();
                for (std::size_t i = 0; i < effects.size(); ++i) {
                    if (i == consumer) continue;
                    for (const auto& site : effects[i].sites) {
                        if (!site.target || !std::ranges::contains(result, *site.target) || std::ranges::contains(result, site.function)) continue;
                        if (*site.target == root) return {};
                        std::erase(result, *site.target);
                    }
                }
                // Parents precede their descendants in the traversal.
                for (std::size_t j = 1; j < result.size();) {
                    const auto child = result[j];
                    const auto& site = context.files[child.file_index].instantiation_sites.at(child.index);
                    if (const auto owner = parent(child, site); !owner || !std::ranges::contains(result, *owner)) result.erase(result.begin() + j);
                    else ++j;
                }
            } while (result.size() != count);
            return result;
        }

        // A deletion can leave a single independent template request with
        // no call site. Keep its bounded, private subtree in the same cache
        // as inactive argument variants. Do not expose it to editor queries.
        bool retire_request(template_state& state, std::size_t index, symbol_id id, bool delegated) const {
            auto& context = state.context;
            const auto& sites = context.files[id.file_index].instantiation_sites;
            const auto site = sites.find(id.index);
            if (site == sites.end() || site->second.file_index != index || site->second.parent.has_value() != delegated) return false;
            if (!state.variants) {
                auto group = exclusive_instances(state, id, index);
                if (group.empty()) return false;
                auto& variants = state.variants.emplace(index, group.size());
                if (!variants.track_providers(context, group)) return false;
                variants.inactive.push_back({id, std::move(group)});
            } else {
                auto& variants = *state.variants;
                variants.inactive.push_back(std::move(*variants.active));
                variants.active.reset();
            }
            if (delegated) {
                state.variants->detached = site->second.call;
                state.variants->set_inactive_parent(context, {});
            }
            state.variants->relocate(context, {});
            state.suspended.reset();
            return true;
        }

        // The caller has exactly one template use. Require the actual bound
        // call, since a matching spelling could also name a local or an overload.
        static std::optional<source_span> request_site(const compilation_unit_result& caller, symbol_id next) {
            for (std::size_t i = 0; i < caller.syntax.tree.root.index; ++i) {
                const auto* call = std::get_if<call_expression>(&caller.syntax.tree.nodes[i].value);
                if (call && caller.binding_for({i}) == next) return call->name;
            }
            return {};
        }

        bool select_variant(template_state& state, std::size_t index, std::optional<symbol_id> old, symbol_id next, std::size_t added, bool delegated) {
            if (!old && state.variants && !added) {
                auto& variants = *state.variants;
                const auto match = std::ranges::find(variants.inactive, next, &template_state::alternatives::variant::root);
                if (match == variants.inactive.end()) return false;
                if (!delegated) {
                    const auto site = request_site(state.context.files[index], next);
                    if (!site) return false;
                    variants.relocate(state.context, *site);
                }
                variants.active.emplace(std::move(*match));
                variants.inactive.erase(match);
                return true;
            }
            const auto& context = state.context;
            if (next.file_index == index || (!delegated && !same_request(context, index, next, {}, false))) return false;
            const auto& owner = context.files[next.file_index];
            if (old) {
                const auto& previous = context.files[old->file_index].instantiation_sites;
                const auto prior = previous.find(old->index);
                const auto& current = owner.instantiation_sites.at(next.index);
                if (prior == previous.end() || prior->second.parent != current.parent || prior->second.file_index != index ||
                    prior->second.call.offset != current.call.offset || prior->second.call.length != current.call.length) return false;
            } else if (!added) return false;
            if (!added) {
                if (!state.variants) return false;
                auto& variants = *state.variants;
                const auto match = std::ranges::find_if(variants.inactive, [&](const auto& group) { return group.root == next; });
                if (match == variants.inactive.end()) return false;
                std::swap(*variants.active, *match);
                return true;
            }
            const auto origin = context.function_syntax(next).template_origin;
            if (!origin || !owner.template_definitions.contains(origin->index)) return false;
            std::vector<symbol_id> spare;
            // A delegated call retains the parent's template argument
            // mapping. A direct call can change families at the same site.
            if (delegated && (old || state.variants)) {
                const auto previous = old ? *old : state.variants->inactive.front().root;
                if (previous.file_index != next.file_index) return false;
                const auto prior = context.function_syntax(previous).template_origin;
                if (!prior || !owner.template_definitions.contains(prior->index) ||
                    owner.template_definitions.at(prior->index).primary != owner.template_definitions.at(origin->index).primary) return false;
            }
            if (old) {
                spare = exclusive_instances(state, *old, index);
                if (spare.empty()) return false;
            }
            auto active = exclusive_instances(state, next, index);
            // Any unrelated instantiation or shared root requires replay in
            // declaration order, including the original diagnostic sites.
            if (active.size() != added) return false;
            for (std::size_t i = 0; i < context.files.size(); ++i) {
                if (i == index) continue;
                if (context.files[i].binding_diagnostics.size() != files[i].local_diagnostics) return false;
            }
            if (!state.variants) state.variants.emplace(index, spare.size());
            auto& variants = *state.variants;
            // Count even helpers that later become shared. Their storage is
            // still live until the whole compilation session is replaced.
            if (variants.retained + added > 2 * template_state::alternatives::limit) return false;
            for (auto& group : variants.inactive) {
                group.instances = exclusive_instances(state, group.root, index);
                if (group.instances.empty() || (group.failed_assertion && !std::ranges::contains(group.instances, *group.failed_assertion))) return false;
            }
            if (!variants.track_providers(context, active) || !variants.track_providers(context, spare)) return false;
            variants.retained += added;
            const auto previous_failure = variants.active ? variants.active->failed_assertion : std::nullopt;
            if (previous_failure && !std::ranges::contains(spare, *previous_failure)) return false;
            variants.active.emplace(next, std::move(active));
            if (old) variants.inactive.push_back({*old, std::move(spare), previous_failure});
            else if (!variants.inactive.empty()) variants.relocate(state.context, owner.instantiation_sites.at(next.index).call);
            return true;
        }

        // A closed arithmetic body has no calls, external reads or storage
        // proofs. Its only inputs are its text and the local symbol bindings.
        // Require stable source and node coordinates so graph edges, ranges
        // and observations can move without translating any IDs.
        static bool reuse_leaf(detail::file_binding& binding, detail::member_range range, compilation_unit_result& prior, std::string_view text, detail::reused_bodies& reused) {
            auto& file = binding.semantics.file;
            const auto& tree = file.syntax.tree;
            const auto root = range.root;
            const auto id = file.symbol_for(root);
            if (!id || !prior.control_flow.contains(root.index) || prior.symbol_for(root) != id) return false;
            const auto& decl = std::get<function_declaration>(tree[root].value);
            const auto* original = std::get_if<function_declaration>(&prior.syntax.tree[root].value);
            if (!original || !original->body() || original->body()->index != decl.body()->index || prior.expressions.size() < root.index) return false;
            const auto span = tree[*decl.body()].span;
            const auto old = prior.syntax.tree[*original->body()].span;
            if (decl.resumable() || decl.unsafe_call || !decl.contracts.conditions.empty() || !decl.contracts.memory.empty() ||
                !decl.contracts.ownership.empty() || span.offset != old.offset || span.length != old.length ||
                span.text(binding.semantics.source) != old.text(text)) return false;
            const auto& fn = std::get<function_symbol>(file.symbols[id->index].value);
            auto& previous = std::get<function_symbol>(prior.symbols[id->index].value);
            const auto primitive = [](type_symbol type) { return type == type_symbol::integer || type == type_symbol::boolean; };
            if (!primitive(fn.return_type) || fn.return_type != previous.return_type || fn.parameters != previous.parameters ||
                file.symbols[id->index].scalar || file.symbols[id->index].name == "main") return false;
            for (const auto param : fn.parameters) {
                const auto& p = std::get<parameter_symbol>(file.symbols[param.index].value);
                if (!primitive(p.type) || p.reference || p.borrow != borrow_kind::none || file.symbols[param.index].scalar) return false;
            }
            for (auto i = range.first; i < root.index; ++i) {
                const auto& node = tree.nodes[i];
                const auto& value = node.value;
                const auto& previous_node = prior.syntax.tree.nodes[i];
                if (node.unsafe_context || value.index() != previous_node.value.index() ||
                    node.span.offset != previous_node.span.offset || node.span.length != previous_node.span.length) return false;
                if (std::holds_alternative<block_statement>(value) || std::holds_alternative<if_statement>(value) ||
                    std::holds_alternative<return_statement>(value)) continue;
                const auto local = file.symbol_for({i});
                if (local != prior.symbol_for({i})) return false;
                if (local) {
                    if (local->file_index != id->file_index || local->index <= id->index || file.symbols[local->index].scalar) return false;
                    if (const auto* var = std::get_if<variable_declaration>(&value)) {
                        if (var->explicit_alias || var->requires_constant || var->type) return false;
                        continue;
                    }
                    if (!std::holds_alternative<name_expression>(value)) return false;
                } else if (!std::holds_alternative<literal_expression>(value) && !std::holds_alternative<binary_expression>(value) &&
                           !std::holds_alternative<unary_expression>(value) && !std::holds_alternative<parenthesized_expression>(value)) return false;
                const auto* expr = prior.expression_for({i});
                if (!expr || !primitive(expr->type) || !primitive(expr->converted_type()) || expr->scalar) return false;
            }
            if (file.expressions.size() < tree.nodes.size()) file.expressions.resize(tree.nodes.size());
            for (auto i = range.first; i < root.index; ++i) {
                if (std::holds_alternative<variable_declaration>(tree.nodes[i].value)) {
                    const auto index = file.symbol_for({i})->index;
                    file.symbols[index].value = std::move(prior.symbols[index].value);
                }
                file.expressions[i] = std::move(prior.expressions[i]);
                if (!prior.integer_values.empty()) {
                    auto entry = prior.integer_values.extract(tree.nodes[i].span.offset);
                    if (entry) reused.integers.insert(std::move(entry));
                }
            }
            file.control_flow.insert(prior.control_flow.extract(root.index));
            binding.effects.collect(binding.semantics.context, file, tree.nodes, range);
            reused.contracts.emplace(root.index, std::move(previous.inferred));
            return true;
        }

        static std::optional<detail::template_extension> appended_bodies(const template_state& state) {
            const auto& active = state.variants->active->instances;
            detail::template_extension extension{state.variants->consumer, {}};
            std::size_t count = 0;
            for (std::size_t i = 0; i < state.context.files.size(); ++i) {
                if (i == extension.consumer) continue;
                const auto& file = state.context.files[i];
                const auto& prior = state.analysis.saved[i];
                // Default wrappers, new coroutine producers and dynamic dispatch
                // can affect old callers outside the specialization subtree.
                for (auto j = prior.symbols; j < file.symbols.size(); ++j) {
                    const auto* fn = std::get_if<function_symbol>(&file.symbols[j].value);
                    if (!fn) continue;
                    const symbol_id id{i, j};
                    if (fn->declaration.index < prior.nodes || !std::ranges::contains(active, id) ||
                        fn->default_inputs || !fn->dispatch_targets.empty() || !fn->overrides.empty()) return {};
                    const auto& decl = state.context.function_syntax(id);
                    if (decl.resumable() || decl.external() || decl.has_constant_parameters() || decl.evaluation != evaluation_policy::ordinary) return {};
                    extension.declarations[i].insert(fn->declaration.index);
                    ++count;
                }
            }
            if (count != active.size()) return {};
            return extension;
        }

        // A single local specialization can delegate its sole request to
        // another file. Compare those roots like direct calls, but prove
        // the edge in the regenerated body before reusing a detached tree.
        bool reconcile_nested_calls(template_state& state, const compilation_unit_result& file, const std::vector<symbol_id>& nested, bool first_call, bool& delegated, std::vector<symbol_id>& calls) const {
            auto& context = state.context;
            const auto detached = state.variants ? state.variants->detached : std::nullopt;
            if ((delegated || detached) && !file.function_arguments.empty()) {
                if (file.function_arguments.size() != 1) return false;
                // A new local can renumber the sole enclosing specialization.
                // Reattach its retained children provisionally. local_instances
                // below verifies the actual edge, target and unchanged call site.
                const symbol_id parent{file.scope.file_index, file.function_arguments.begin()->first};
                if (delegated) {
                    const auto root = nested.front();
                    context.files[root.file_index].instantiation_sites.at(root.index).parent = parent;
                }
                if (state.variants) state.variants->set_inactive_parent(context, parent);
                if (detached) state.variants->relocate(context, *detached);
            }
            std::vector<symbol_id> next;
            if (!local_instances(context, file, next)) return false;
            const bool first_nested = first_call && nested.empty() && !next.empty() && !state.variants;
            if (!delegated && !detached && !first_nested) return next == nested;
            if (!calls.empty() || next.size() > 1 || file.function_arguments.size() != next.size()) return false;
            if (next.empty()) return true;
            const auto root = next.front();
            if (detached) {
                const auto& site = context.files[root.file_index].instantiation_sites.at(root.index);
                if (site.call.offset != detached->offset || site.call.length != detached->length) return false;
                state.variants->detached.reset();
            }
            delegated = true;
            calls.push_back(root);
            return true;
        }

        // Stable calls before the edit keep their original instances. Only
        // the final independent call may acquire, retire or restore a tree.
        static bool isolate_trailing_call(template_state& state, std::vector<symbol_id>& before, std::vector<symbol_id>& after) {
            const bool idle = state.variants && !state.variants->active;
            const bool append = after.size() > before.size();
            const auto pinned = before.size() - (!before.empty() && !append && !idle);
            if (!pinned) return true;
            if (after.size() < pinned || after.size() > pinned + 1) return false;
            const auto prefix = std::span(before).first(pinned);
            if (!std::equal(prefix.begin(), prefix.end(), after.begin())) return false;
            if (before.size() > pinned && std::ranges::contains(prefix, before.back())) return false;
            if (after.size() > pinned && std::ranges::contains(prefix, after.back())) return false;
            if (append && !idle) {
                // A live tree now belongs to the unchanged prefix. Keep
                // other versions hidden and charge them to the same budget.
                if (state.suspended || (state.variants && state.variants->active->failed_assertion)) return false;
                if (state.variants && !state.variants->inactive.empty()) state.variants->active.reset();
                else state.variants.reset();
            }
            before.erase(before.begin(), before.begin() + pinned);
            after.erase(after.begin(), after.begin() + pinned);
            return true;
        }

        bool rebind_consumer(std::size_t index, std::span<const source_revision> sources, parse_result syntax, bool private_arguments, const consumer_requests& requests, const binding_observer& on_bound) {
            const auto& [moved_calls, unmatched, nested] = requests;
            auto& state = *instances;
            auto& context = state.context;
            auto& analysis = state.analysis;
            auto& cached = files[index];
            auto& file = context.files[index];
            const auto& source = sources[index];
            const auto signatures = context.declarations.signatures.size();
            auto [calls, constructors] = template_calls(context, file);
            if (state.suspended) calls.push_back(*state.suspended);
            bool delegated = calls.empty() && nested.size() == 1 && file.function_arguments.size() == 1;
            if (delegated) calls.push_back(nested.front());
            const auto previous_variant = state.active_variant();
            const bool previously_rejected = previous_variant && state.variants->active->failed_assertion;
            const bool idle = state.variants && !previous_variant;
            const bool clean_provider = !idle && !calls.empty() && calls.back().file_index != index &&
                (previously_rejected || context.files[calls.back().file_index].binding_diagnostics.empty());
            const bool reuse = !state.checks_pending && local_constants(context, file);
            const bool can_retain = target == purpose::editor && clean_provider && reuse && !private_arguments &&
                !state.local && independent_consumer(context, index);
            // The first template call in an independent editor buffer can
            // append its own specialization tree. There is no previous tree
            // to retain and no existing request may move or become shared.
            const bool first_call = (calls.empty() || idle) && target == purpose::editor && reuse && !private_arguments &&
                !state.local && independent_consumer(context, index);
            if (state.variants && !state.variants->active && !first_call) return false;
            if (const auto active = state.active_variant(); active && (!can_retain || active != calls.back())) return false;
            if (unmatched && (!can_retain || unmatched != calls.back() || !moved_calls.empty())) return false;
            const bool can_extend = (can_retain || first_call) && moved_calls.empty();
            const bool had_local_records = state.local.has_value();
            const auto previous_text = cached.text;
            const bool reuse_bodies = target == purpose::editor && reuse && !private_arguments && cached.functions.size() > 1 &&
                !file.syntax.has_errors() && !syntax.has_errors() && file.binding_diagnostics.empty();
            if (reuse) analysis.saved.resize(sources.size());
            const auto local_definitions = file.template_definitions.size();
            // Default evaluators live outside the source overload groups.
            // Drop their old linkage names before reusing any local IDs.
            const bool had_defaults = !file.default_evaluators.empty();
            for (const auto id : file.default_evaluators) {
                const auto found = context.functions.find(context[id].name);
                if (found == context.functions.end() || found->second != id) return false;
                context.functions.erase(found);
            }
            if (local_definitions && (private_arguments || state.local || !state.registry.release_local_functions(file))) return false;
            const auto annotations = std::move(file.record_annotations);
            exports before, after;
            before.collect(context, cached.functions, nullptr, true);
            // update_consumer requires exclusive ownership of every overload
            // set. Unpublish both the group and its concrete linkage names.
            for (const auto id : cached.functions) {
                const auto& name = context[id].name;
                const auto& fn = std::get<function_symbol>(context[id].value);
                if (!fn.overload_linkage.empty()) {
                    context.functions.erase(fn.overload_linkage);
                    context.overloads.erase(name);
                }
                context.functions.erase(name);
            }
            std::set<std::size_t> index_only;
            for (std::size_t i = 0; i < sources.size(); ++i) {
                if (sources[i].index_only) index_only.insert(i);
                auto& prior = context.files[i];
                if (reuse && i != index)
                    analysis.saved[i] = {std::move(prior.evaluated), std::move(prior.evaluation_steps), std::move(prior.instances), prior.symbols.size(), prior.syntax.tree.nodes.size()};
                prior.evaluated = {};
                prior.evaluation_steps.clear();
                prior.instances.clear();
                prior.binding_diagnostics.resize(files[i].local_diagnostics);
            }
            std::optional<compilation_unit_result> previous_file;
            if (reuse_bodies) previous_file.emplace(std::move(file));
            file = {};
            // Nothing outside this file can name the previous local records.
            // Replay its requests so dropping a root also drops dependencies
            // discovered by field resolution and interface default lookup.
            if (state.local) {
                if (!state.registry.release_records(state.local->first)) return false;
                state.local.reset();
            }
            const auto first = context.declarations.native_types.size();
            const auto count = state.registry.instance_count();
            // Local specializations are regenerated with their caller. Only
            // additions to other files consume the retained variant budget.
            const auto shared_instances = [&] { return state.registry.instance_count() - count - file.function_arguments.size(); };
            const auto records_only = [&] { return shared_instances() == context.declarations.native_types.size() - first; };
            file.syntax = std::move(syntax);
            auto& binding = start_binding(state, index, source);
            state.registry.collect_records(index, binding);
            if (previous_file) {
                binding.bind_remaining(index, [&](detail::member_range range) {
                    return reuse_leaf(binding, range, *previous_file, *previous_text, analysis.leaves);
                });
                previous_file.reset();
            } else binding.bind_remaining(index);
            after.collect(context, binding.functions, nullptr, true);
            if (!records_only()) return false;
            std::optional<reusable_records> reusable;
            const bool same_signatures = !private_arguments && before.declarations == after.declarations;
            if (private_arguments) {
                reusable.emplace(context, index, first);
                if (!reusable->compatible_signatures(context, before, after)) return false;
            } else if (!same_signatures) {
                // A new local can shift every subsequent function's symbol
                // index. Only an independent file can republish those IDs
                // without invalidating bindings in an unchanged caller.
                if (!independent_consumer(context, index)) return false;
                for (auto& [name, entries] : before.declarations) {
                    const auto found = after.declarations.find(name);
                    if (entries.size() != 1 || found == after.declarations.end() || found->second.size() != 1) return false;
                    entries.front().id = found->second.front().id;
                }
                if (before.declarations != after.declarations) return false;
            }
            cached.record_calls(binding);
            detail::publish_functions(context, binding.functions, source.text);
            if (local_definitions != binding.template_members.size()) return false;
            if (local_definitions) {
                // The same primary can move when a local is inserted above
                // it. Recollect its parameter slots before resolving calls.
                state.registry.collect(index, binding);
                for (const auto range : binding.template_members) {
                    const auto id = file.symbol_for(range.root);
                    if (!id || !file.template_definitions.contains(range.root.index)) return false;
                    detail::publish_functions(context, { &*id, 1 }, source.text);
                }
            }
            std::vector<detail::file_binding*> active(files.size());
            active[index] = &binding;
            detail::finish_bindings(active, state.registry);
            const bool extended_before_bodies = !records_only();
            if (extended_before_bodies && (!can_extend || context.declarations.native_types.size() != first)) return false;
            state.registry.bind_bodies();
            if (target != purpose::full) state.registry.index_defaults(binding.semantics);
            const bool extending = !records_only();
            if (extending && !can_extend) return false;
            if (extending && state.variants && state.variants->inactive.size() + state.variants->active.has_value() >= template_state::alternatives::max_variants) return false;
            if (signatures != context.declarations.signatures.size() ||
                !file.closures.empty() || !file.reflection_kinds.empty() || file.template_definitions.size() != local_definitions) return false;
            if (local_definitions) {
                if (!file.record_arguments.empty() || context.declarations.native_types.size() != first) return false;
            } else if (!file.function_arguments.empty()) return false;
            if (extending) {
                if (context.declarations.native_types.size() != first || shared_instances() > template_state::alternatives::limit ||
                    !file.binding_diagnostics.empty()) return false;
                state.independent.reset();
                if (!independent_consumer(context, index)) return false;
            } else if (shared_instances()) {
                if (state.variants) return false;
                if (!records_stay_local(state, index, first)) return false;
                state.local = template_state::local_records{index, first};
            }
            auto [next_calls, next_constructors] = template_calls(context, file);
            if (local_definitions && !reconcile_nested_calls(state, file, nested, first_call, delegated, next_calls)) return false;
            if (extending && !extended_before_bodies && !delegated) return false;
            // A partially typed name can bind as an ordinary function value.
            // Only addresses of specializations can keep a hidden tree live.
            if ((state.variants || can_retain) && std::ranges::any_of(file.function_addresses, [&](const auto& entry) {
                const auto id = entry.second;
                return context.files[id.file_index].function_arguments.contains(id.index);
            })) return false;
            if ((calls.size() > 1 || next_calls.size() > 1 || (idle && !calls.empty())) &&
                (calls != next_calls || unmatched || state.suspended)) {
                if (target != purpose::editor || delegated || local_definitions || !moved_calls.empty() || !can_extend ||
                    (unmatched && next_calls.size() > calls.size()) || !isolate_trailing_call(state, calls, next_calls)) return false;
            }
            const bool suspended = clean_provider && !calls.empty() && next_calls.empty() && !private_arguments && reuse && independent_consumer(context, index);
            if (unmatched && !next_calls.empty()) {
                if (next_calls.size() != 1 || (!extending && !state.variants && next_calls.front() != unmatched)) return false;
                const auto site = request_site(file, next_calls.front());
                if (!site) return false;
                if (state.variants) state.variants->relocate(context, *site);
                else context.files[unmatched->file_index].instantiation_sites.at(unmatched->index).call = *site;
            }
            if (calls != next_calls && !suspended) {
                if (!can_extend || next_calls.size() != 1) return false;
                const auto prior = calls.empty() ? std::nullopt : std::optional{calls.front()};
                if (!select_variant(state, index, prior, next_calls.front(), shared_instances(), delegated)) return false;
                if (extending) {
                    // Rebuild the receiver index only in the providers that
                    // acquired bodies. A further specialization needs replay.
                    const auto bound = state.registry.instance_count();
                    for (auto i : state.variants->providers) {
                        if (!state.bindings[i]) return false;
                        if (state.bindings[i]->signatures_only) continue;
                        context.files[i].interface_methods.clear();
                        if (target != purpose::full) state.registry.index_defaults(state.bindings[i]->semantics);
                    }
                    if (bound != state.registry.instance_count() || signatures != context.declarations.signatures.size()) return false;
                }
                state.suspended.reset();
            } else if (extending) {
                return false;
            } else if (suspended || state.suspended) {
                const auto id = calls.front();
                if (suspended && (delegated || unmatched || !same_request(context, index, id, moved_calls, true))) {
                    if (!can_retain || !moved_calls.empty() || shared_instances() || !retire_request(state, index, id, delegated)) return false;
                } else {
                    if (!suspended && !same_request(context, index, id, moved_calls, false)) return false;
                    state.suspended = suspended ? std::optional{id} : std::nullopt;
                }
            }
            // A matching byte suffix alone is insufficient. The same call
            // must still select this instance after overload resolution.
            if (!moved_calls.empty()) {
                std::size_t matched = 0;
                for (std::size_t i = 0; i < file.syntax.tree.root.index; ++i) {
                    const auto* call = std::get_if<call_expression>(&file.syntax.tree.nodes[i].value);
                    if (!call) continue;
                    const auto id = file.binding_for({i});
                    const auto found = moved_calls.find({call->name.offset, call->name.length});
                    if (found != moved_calls.end() && (id == found->second || (!id && state.suspended == found->second))) ++matched;
                }
                if (matched != moved_calls.size()) return false;
                for (const auto& [span, id] : moved_calls) {
                    if (state.active_variant() == id) state.variants->relocate(context, {span.first, span.second});
                    else context.files[id.file_index].instantiation_sites.at(id.index).call.offset = span.first;
                }
            }
            if (annotations != file.record_annotations || constructors != next_constructors) {
                if (!reusable) reusable.emplace(context, index, first);
                if (!reusable->retains(annotations, file.record_annotations) || !reusable->retains(file.record_annotations, annotations)) return false;
                const auto retained = [&](type_symbol type) { return reusable->contains(type); };
                std::erase_if(constructors, retained);
                std::erase_if(next_constructors, retained);
                if (constructors != next_constructors) return false;
            }
            cached.names = source_names(source.text);
            cached.uses_templates = std::ranges::any_of(cached.names.identifiers, [&](const auto& name) { return template_names.contains(name); });
            cached.functions = std::move(binding.functions);
            cached.constants = std::move(binding.constants);
            cached.local_diagnostics = file.binding_diagnostics.size();
            remember_operators(index, binding);
            if (on_bound) on_bound(index);
            std::optional<std::size_t> changed;
            if (reuse && local_constants(context, file) && independent_consumer(context, index)) {
                if (extending) analysis.extension = appended_bodies(state);
                else changed = index;
            }
            // consumer_declarations excludes library links and machine syntax.
            // Rebuild the function index if local template instances could
            // have changed their symbol IDs or acquired different callees.
            // Restoring or hiding an existing variant changes only its
            // visibility. All variants participate in the checks above.
            const bool same_declarations = target == purpose::editor && changed && !local_definitions && !had_defaults && file.default_evaluators.empty() &&
                same_signatures && !had_local_records && !state.local && !extending &&
                effects[index].constant_time.empty() && std::ranges::none_of(cached.functions, [&](symbol_id id) {
                    const auto& fn = context.function_syntax(id);
                    return fn.external() || fn.constructor != constructor_kind::none || fn.destructor;
                });
            // An assertion changes whether later passes can rely on values
            // from this provider. Re-evaluate those passes on transitions.
            const auto current = state.active_variant();
            if (current != previous_variant && (previously_rejected || (current && state.variants->active->failed_assertion))) {
                changed.reset();
                analysis.extension.reset();
            }
            analyze(state, sources, index_only, changed, same_declarations);
            analysis.extension.reset();
            analysis.leaves = {};
            if (state.variants) {
                if (!state.variants->track_assertions(context)) return false;
                state.variants->hide_inactive(context);
            }
            return true;
        }

        // Reading a field or a getter preserves the parsed node ID. Its
        // receiver may be synthesized, but the call is still visible to
        // template_calls. Other rewrites can replace entire statements.
        static bool only_member_reads(const syntax_tree& tree) {
            const auto member = [](const syntax_value& value) {
                const auto* dot = std::get_if<unary_expression>(&value);
                return dot && dot->operation == token_kind::dot;
            };
            for (const auto& [id, original] : tree.original_nodes) {
                if (!std::holds_alternative<qualified_name_expression>(original.value) && !member(original.value)) return false;
                const auto& current = tree[id].value;
                if (member(current)) continue;
                const auto* call = std::get_if<call_expression>(&current);
                if (!call || call->protocol_member != "$get") return false;
            }
            return true;
        }

        // A declined edit leaves the original bindings available for a local
        // group. Once a trial has replaced symbols, an empty result instead
        // requests a project rebuild with fresh IDs.
        std::optional<std::vector<std::size_t>> update_consumer(incremental_compilation& session, std::size_t index, std::span<const source_revision> sources, const binding_observer& on_bound) {
            if (!instances || !instances->bindings[index] || files[index].provider) return {};
            const auto& source = sources[index];
            auto& context = session.context;
            const auto& file = context.files[index];
            if (source.dependency || source.index_only || source.module != context.module(index) ||
                !file.record_arguments.empty() || (!file.function_arguments.empty() && file.template_definitions.empty()) ||
                !file.closures.empty() || !file.reflection_kinds.empty() || !file.native_symbols.empty() ||
                file.scope.name == library_roles::heap_module) return {};
            bool asynchronous = false;
            bool defaults = !file.default_evaluators.empty();
            for (auto id : files[index].functions) {
                const auto found = context.functions.find(context[id].name);
                if (found == context.functions.end() || found->second.file_index != index) return {};
                // Visit each group once. Other members must have been
                // published successfully under their own linkage name.
                if (found->second == id) {
                    const auto group = context.function_overloads(id);
                    if (!group.empty() && (target != purpose::editor || group.front() != id ||
                        std::ranges::any_of(group, [&](symbol_id member) { return member.file_index != index; }))) return {};
                } else if (target != purpose::editor || context.find_function(context.linkage_name(id)) != id) return {};
                const auto& syntax = context.function_syntax(id);
                asynchronous |= syntax.asynchronous;
                defaults |= std::ranges::any_of(syntax.parameters, [](const auto& p) { return p.default_value.has_value(); });
            }
            consumer_requests requests;
            if (!file.template_definitions.empty() && (target != purpose::editor || !independent_consumer(context, index) || !local_instances(context, file, requests.nested))) return {};
            const auto& text = *files[index].text;
            if (!file.syntax.tree.original_nodes.empty() && (target != purpose::editor || !only_member_reads(file.syntax.tree) || !independent_consumer(context, index))) return {};
            const auto original = consumer_declarations(file.syntax, text, &file);
            if (!original) return {};
            auto parsed = parse_sources({&source.text, 1}, {}, session.language);
            auto& syntax = parsed.front();
            const auto revised = consumer_declarations(syntax, source.text, nullptr);
            if (!revised) return {};
            const bool private_arguments = revised != original;
            // Await expressions and generated defaults require an independent
            // consumer whose entire declared signature is fixed.
            if ((asynchronous || defaults) && (private_arguments || !independent_consumer(context, index))) return {};
            if (private_arguments && (consumer_declarations(file.syntax, text, &file, true) != consumer_declarations(syntax, source.text, nullptr, true) ||
                !independent_consumer(context, index))) return {};
            // Editing above an unchanged template call (e.g. println at the
            // end of main) moves its diagnostic site but not the instance.
            const std::size_t prefix = std::ranges::mismatch(text, source.text).in1 - text.begin();
            if (const auto& alternatives = instances->variants; alternatives && alternatives->detached) {
                const auto call = *alternatives->detached;
                if (call.offset + call.length > prefix) return {};
            }
            // An assertion can retain a parameter location inside the
            // unchanged local template. Never relocate an argument by name.
            const auto pinned = [&](const pack_argument& value) {
                return instances->variants && value.call.offset + value.call.length <= prefix && value.span.offset + value.span.length <= prefix;
            };
            auto& [moved_calls, unmatched, nested] = requests;
            for (const auto& other : context.files) {
                for (const auto& [id, site] : other.instantiation_sites) {
                    // Local sites disappear with their file. A callee
                    // outside it must never retain a replaced parent ID.
                    if (&other == &file && site.file_index == index) continue;
                    if (site.parent && site.parent->file_index == index) {
                        if (site.call.offset + site.call.length > prefix) return {};
                        const symbol_id root{other.scope.file_index, id};
                        if (!std::ranges::contains(nested, root) && (!instances->variants ||
                            !std::ranges::contains(instances->variants->inactive, root, &template_state::alternatives::variant::root))) return {};
                        continue;
                    }
                    if (site.file_index != index || site.call.offset + site.call.length <= prefix) continue;
                    if (&other == &file || site.parent || site.call.offset > text.size()) return {};
                    const symbol_id instance{other.scope.file_index, id};
                    // All retained argument variants describe one source call.
                    // Only its active binding can validate a relocated span.
                    if (const auto& variants = instances->variants; variants &&
                        std::ranges::contains(variants->inactive, instance, &template_state::alternatives::variant::root)) continue;
                    const auto tail = std::string_view(text).substr(site.call.offset);
                    if (!source.text.ends_with(tail)) {
                        if (target != purpose::editor || unmatched) return {};
                        unmatched = instance;
                        continue;
                    }
                    const auto span = std::pair{source.text.size() - tail.size(), site.call.length};
                    if (!moved_calls.emplace(span, instance).second) return {};
                }
                for (const auto& [node, message] : other.assertion_messages)
                    if (message.input && message.input->file_index == index && !pinned(*message.input)) return {};
                if (&other == &file) continue;
                for (const auto& diagnostic : other.binding_diagnostics) {
                    if (diagnostic.argument && diagnostic.argument->file_index == index && (!diagnostic.custom_assertion || !pinned(*diagnostic.argument))) return {};
                    if (std::ranges::contains(diagnostic.candidates, index, &template_source::file_index) ||
                        std::ranges::contains(diagnostic.requirements, index, &diagnostic_note::file_index)) return {};
                }
            }
            const auto active = instances->active_variant();
            const bool had_variants = instances->variants.has_value();
            if (rebind_consumer(index, sources, std::move(syntax), private_arguments, requests, on_bound)) {
                std::vector<std::size_t> updated{index};
                if (instances->variants && (!had_variants || instances->active_variant() != active)) {
                    const auto& providers = instances->variants->providers;
                    updated.insert(updated.end(), providers.begin(), providers.end());
                }
                return updated;
            }

            // The trial replaced the caller's symbols, so its old IDs are
            // no longer valid. Treat all its declarations as changed. The
            // normal bind in update() rebuilds producers and consumers together,
            // trimming generated members from the unchanged syntax trees.
            files[index].functions.clear();
            files[index].constants.clear();
            return std::vector<std::size_t>{};
        }

        void remember_operators(std::size_t index, const detail::file_binding& binding) {
            const auto& scope = binding.semantics.file.scope;
            auto& calls = files[index].external_calls;
            calls.insert(calls.end(), binding.semantics.associated_lookups.begin(), binding.semantics.associated_lookups.end());
            for (const auto& key : binding.semantics.operator_lookups) {
                calls.push_back(qualify(scope.name, key));
                for (const auto& imported : scope.imports) calls.push_back(qualify(imported, key));
            }
        }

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
                if (cached.uses_templates || !ordinary_functions(file, cached.names)) return {};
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

        std::vector<std::size_t> update_independent(incremental_compilation& session, std::span<const source_revision> sources, const binding_observer& on_bound) {
            auto& context = session.context;
            if (sources.size() != files.size() || sources.size() < 2) return {};
            std::optional<std::size_t> changed;
            for (std::size_t i = 0; i < sources.size(); ++i) {
                if (sources[i].previous_index == i) continue;
                if (changed || sources[i].previous_index) return {};
                changed = i;
            }
            if (!changed) return {};
            if (instances && instances->independent != changed) instances->independent.reset();
            if (instances && instances->variants && instances->variants->consumer != *changed) return {};
            if (instances && instances->local && instances->local->consumer != *changed) return {};
            if (instances && instances->suspended) {
                const auto id = *instances->suspended;
                if (context.files[id.file_index].instantiation_sites.at(id.index).file_index != *changed) return {};
            }
            const auto& original = files[*changed];
            if (original.functions.empty()) return {};
            // Keep a warm template registry across plain edits of an independent
            // caller. An isolated group would discard it and force a project
            // rebuild as soon as a later edit mentions a template name.
            const bool requires_project = original.uses_templates || session.checks_pending();
            const bool keep_registry = target == purpose::editor && instances && instances->bindings[*changed] &&
                !original.provider && independent_consumer(context, *changed);
            if (requires_project || keep_registry) {
                if (auto updated = update_consumer(session, *changed, sources, on_bound)) return std::move(*updated);
                if (requires_project) return {};
            }
            auto fallback = [&]() -> std::vector<std::size_t> {
                if (!keep_registry) {
                    if (auto updated = update_consumer(session, *changed, sources, on_bound)) return std::move(*updated);
                }
                return {};
            };
            const source_names names(sources[*changed].text);
            if (names.directives != original.names.directives) return {};
            auto group = connected_files(context, *changed, names);
            // An ordinary function may reference a library enum (for example
            // in a throw) without using templates itself. If the group cannot
            // bind in isolation, try the existing project declarations.
            if (group.empty() || group.size() == sources.size()) return fallback();
            // File-private names embed the file index. Preserve their identity
            // along with symbol IDs when checking exports before committing.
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
                if (!ordinary_functions(updated, edit.previous->files[i].names)) return fallback();
                if (file.scope.name != updated.scope.name || file.scope.imports != updated.scope.imports) return {};
                before.collect(context, files[i].functions);
                after.collect(edit.context, edit.previous->files[i].functions);
            }
            if (before.declarations != after.declarations) return {};
            instances.reset();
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

    bool incremental_compilation::checks_pending() const {
        return previous->instances && previous->instances->checks_pending;
    }

    std::vector<std::size_t> incremental_compilation::update(std::span<const source_revision> sources, const c_header_calls& c_calls, const binding_observer& on_bound, const std::function<void()>& before_checks, const std::function<bool()>& defer_checks) {
        if (previous->instances && previous->instances->variants) previous->instances->variants->restore(context);
        if (context.c_calls == c_calls) {
            auto local = previous->update_independent(*this, sources, on_bound);
            if (!local.empty()) return local;
        }
        return bind(sources, c_calls, {}, before_checks, defer_checks);
    }

    std::vector<std::size_t> incremental_compilation::bind(std::span<const source_revision> sources, const c_header_calls& c_calls, std::set<std::string, std::less<>> namespaces, const std::function<void()>& before_checks, const std::function<bool()>& defer_checks) {
        previous->instances.reset();
        context.c_calls = c_calls;
        context.modules.clear();
        std::set<std::size_t> index_only;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            context.modules.emplace_back(sources[i].module);
            if (sources[i].index_only) index_only.insert(i);
        }
        // Only retained callers can observe a signature change. Include
        // declarations too, since a new overload or duplicate can change a
        // formerly unique lookup. Files using templates always rebind below.
        identifier_set observed;
        for (std::size_t i = 0; i < std::min(context.files.size(), sources.size()); ++i) {
            const auto& prior = previous->files[i];
            if (sources[i].previous_index != i || prior.uses_templates) continue;
            observed.insert(prior.external_calls.begin(), prior.external_calls.end());
            for (const auto id : prior.functions) observed.insert(context[id].name);
        }
        exports before;
        std::vector<compilation_unit_result> next(sources.size());
        std::vector<std::size_t> changed;
        std::vector<std::string_view> texts;
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            if (i >= sources.size() || sources[i].previous_index != i || previous->files[i].uses_templates) {
                before.collect(context, previous->files[i].functions, &observed);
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
        // Reflected initializers run before publication. Previous symbol IDs
        // are valid only for invalidation once the files have been replaced.
        const auto old_constants = std::exchange(context.constants, {});
        context.functions.clear();
        context.interface_extensions.clear();
        context.overloads.clear();
        previous->files.resize(sources.size());
        previous->effects.resize(sources.size());

        // Background binding shares the host with the input loop, the
        // extension host and the renderer. Keep cores free for those even
        // when every provider is cold. Builds and completion probes retain
        // their normal parallelism.
        lexer_options options;
        if (previous->target == purpose::editor) {
            const auto cores = std::thread::hardware_concurrency();
            options.worker_count = std::max(1u, cores * 3 / 4);
        }
        auto state = std::make_unique<cache::template_state>(context, previous->target);
        auto& bindings = state->bindings;
        auto& templates = state->registry;
        auto start_binding = [&](std::size_t i) -> detail::file_binding& {
            return previous->start_binding(*state, i, sources[i]);
        };
        for (const auto i : changed) {
            start_binding(i);
            previous->files[i].names = {};
        }
        if (!texts.empty()) {
            auto bind = [&](std::size_t slot, node_id member, std::span<const syntax_node> nodes) {
                const auto i = changed[slot];
                bindings[i]->bind_parsed_member(i, member, nodes);
            };
            auto collect_names = [&](std::size_t slot, const lexed_chunk& chunk) {
                previous->files[changed[slot]].names.collect(texts[slot], chunk);
            };
            auto bodies = [&](std::size_t slot) -> detail::member_bodies {
                const auto i = changed[slot];
                if (previous->target == purpose::completion) return {bindings[i]->signatures_only, sources[i].completion_offset};
                return {previous->target == purpose::editor && bindings[i]->signatures_only};
            };
            auto parsed = detail::parse_members(texts, options, bind, language, collect_names, bodies);
            for (std::size_t slot = 0; slot < changed.size(); ++slot) {
                context.files[changed[slot]].syntax = std::move(parsed[slot]);
            }
        }

        // Instances are numbered in demand order. Rebuild producers and potential
        // consumers together, including calls that failed deduction last time.
        identifier_set template_names;
        bool has_records = false;
        declaration_index declarations;
        declarations.namespaces = std::move(namespaces);
        pending_types pending;
        struct collected_file {
            identifier_set names;
            bool has_records = false;
            std::optional<file_declarations> declarations;
        };
        std::vector<collected_file> collected(sources.size());
        detail::for_each_file(context, options.worker_count, [&](std::size_t i) {
            auto& file = collected[i];
            auto& tree = context.files[i].syntax.tree;
            auto& members = std::get<compilation_unit>(tree.nodes[tree.root.index].value).members;
            while (!members.empty() && members.back().index > tree.root.index) members.pop_back();
            tree.nodes.resize(tree.root.index + 1);
            for (const auto& decl : tree.concepts) file.names.emplace(decl.name.text(sources[i].text));
            for (const auto& decl : tree.error_sets) file.names.emplace(decl.spelling);
            for (const auto& decl : tree.interfaces) {
                file.names.emplace(decl.name.text(sources[i].text));
                for (const auto& fn : decl.requirements) file.names.emplace(fn.name.text(sources[i].text));
                for (auto id : decl.defaults)
                    file.names.emplace(std::get<function_declaration>(tree[id].value).name.text(sources[i].text));
            }
            if (std::ranges::any_of(tree.nodes, [](const auto& n) { return bool(n.query); }))
                file.names.emplace("requires");
            for (const auto node : members) {
                const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                const auto* record = std::get_if<native_type_declaration>(&tree[node].value);
                if (fn && (fn->extension || !fn->patterns.empty())) file.names.emplace(fn->name.text(sources[i].text));
                if (fn && fn->constructor != constructor_kind::none) file.names.emplace(fn->owner.text(sources[i].text));
                if (const auto* named = std::get_if<scalar_declaration>(&tree[node].value); named && (!named->patterns.empty() || !named->reflected_operands.empty())) {
                    file.names.emplace(named->name.text(sources[i].text));
                    // A reflected value contributes to the type schema even
                    // though it leaves no runtime edge in the call graph.
                    if (!named->reflected_operands.empty()) {
                        for (auto j = node.index; j > 0 && tree.nodes[j - 1].span.offset >= named->base.offset; --j) {
                            if (const auto* call = std::get_if<call_expression>(&tree.nodes[j - 1].value))
                                file.names.emplace(short_name(path_name(call->name.text(sources[i].text))));
                            else if (std::holds_alternative<name_expression>(tree.nodes[j - 1].value))
                                file.names.emplace(tree.nodes[j - 1].span.text(sources[i].text));
                        }
                    }
                    file.has_records = true;
                }
                if (record && (record->is_class || !record->patterns.empty())) {
                    file.names.emplace(record->name.text(sources[i].text));
                    file.has_records = true;
                }
            }
            file.declarations.emplace(i, sources[i].text, tree);
        });
        for (std::size_t i = 0; i < sources.size(); ++i) {
            auto& file = collected[i];
            template_names.merge(file.names);
            has_records |= file.has_records;
            declarations.publish(std::move(*file.declarations), sources[i].text, context.files[i].syntax.tree, pending, context.c_calls.cpp_binding_file == i);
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
            detail::for_each_file(context, options.worker_count, [&](std::size_t i) {
                auto& factories = collected[i].names;
                factories.clear();
                const auto& tree = context.files[i].syntax.tree;
                auto depends = [&](source_span span) {
                    const auto type = path_name(span.text(sources[i].text));
                    return type.contains('<') || template_names.contains(short_name(std::string_view(type).substr(0, type.find_first_of("*[?"))));
                };
                for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                    if (fn && ((fn->return_type && depends(*fn->return_type)) ||
                        std::ranges::any_of(fn->parameters, depends, &parameter::type)))
                        factories.emplace(fn->name.text(sources[i].text));
                }
            });
            for (auto& file : collected) template_names.merge(file.names);
        } else previous->source_schema.reset();
        collected.clear();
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

        // Restoring expanded trees and clearing local bindings touches only
        // the corresponding file. Publish concepts in source order afterwards.
        detail::for_each_file(context, options.worker_count, [&](std::size_t i) {
            auto& cached = previous->files[i];
            const bool was_dependent = cached.uses_templates;
            if (sources[i].previous_index && sources[i].previous_index != i) cached.names = source_names(sources[i].text);
            // A lexical dependency also covers unfinished type annotations,
            // qualified names and newly introduced specializations.
            if (names_changed || sources[i].previous_index != i)
                cached.uses_templates = std::ranges::any_of(cached.names.identifiers, [&](const auto& name) { return previous->template_names.contains(name); });
            const auto& file = context.files[i];
            // Inferred callback signatures, like closures, are interned during binding.
            if (!bindings[i] && (!file.syntax.tree.annotations.empty() || !file.reflection_kinds.empty() || !file.syntax.tree.original_nodes.empty() || types_changed || was_dependent || cached.uses_templates || !file.access_overloads.empty() || !file.receiver_calls.empty() || !file.forwarded_calls.empty() || !file.closures.empty() || !file.function_addresses.empty() ||
                std::ranges::any_of(file.syntax.tree.nodes, [](const auto& node) {
                    if (const auto* fn = std::get_if<function_declaration>(&node.value))
                        return std::ranges::any_of(fn->parameters, [](const auto& p) { return p.default_value.has_value(); });
                    const auto* call = std::get_if<call_expression>(&node.value);
                    // Synthesized defaults were trimmed along with instances.
                    return call && (call->method || call->defaults_used);
                }) ||
                sources[i].previous_index != i || !file.template_definitions.empty() ||
                !file.function_arguments.empty() || !file.record_arguments.empty())) reset_binding(i);
        });
        for (auto& binding : bindings)
            if (binding) templates.collect_concepts(*binding);
        for (std::size_t i = 0; i < bindings.size(); ++i)
            if (bindings[i]) templates.collect_records(i, *bindings[i]);
        templates.publish_records(pending);
        std::vector<detail::file_binding*> active(bindings.size());
        for (std::size_t i = 0; i < bindings.size(); ++i)
            if (bindings[i]) active[i] = &*bindings[i];
        detail::bind_files(active, options.worker_count);
        const auto affected = previous->invalidate_callers(*state, sources, before, old_constants, observed);
        // A partial rebind can consult earlier publications while rebuilding
        // affected callers. Only a complete batch has two independent tables.
        const bool full = std::ranges::all_of(active, [](const auto* binding) { return binding != nullptr; });
        std::vector<std::size_t> rebound;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            auto& cached = previous->files[i];
            const auto& machines = context.files[i].syntax.machines;
            // A target can acquire new overloads, inherited members and
            // helper signatures in another file without changing its own text.
            const bool machine_file = !machines.architectures.empty() || !machines.instructions.empty();
            if (!bindings[i] && (machine_file || affected[i])) {
                rebind(i);
                active[i] = &*bindings[i];
            }
            if (bindings[i]) {
                rebound.push_back(i);
                cached.record_calls(*bindings[i]);
            }
            if (full) continue;
            detail::publish_functions(context, bindings[i] ? bindings[i]->functions : cached.functions, sources[i].text, bindings[i].has_value());
            detail::publish_constants(context, bindings[i] ? bindings[i]->constants : cached.constants, bindings[i].has_value());
        }
        if (full) detail::publish_symbols(context, active, options.worker_count);

        // Resolve deferred signatures and template bodies before propagating
        // effects through the complete call graph.
        for (const auto i : rebound) templates.collect(i, *bindings[i]);
        templates.publish();
        // A for constexpr can materialize a sequence before the later heap pass.
        if (std::ranges::any_of(context.files, [](const auto& file) { return file.scope.name == library_roles::allocator; }))
            detail::bind_allocation_roots(context, [&](std::size_t i) { return sources[i].text; });
        machine::index_functions(context);
        detail::finish_bindings(active, templates);
        templates.bind_bodies();
        if (previous->target != purpose::full) templates.index_defaults(active);
        for (const auto i : rebound) {
            // Inferred fields can still refine generated constructor
            // signatures until all default and template bodies are bound.
            previous->files[i].functions = std::move(bindings[i]->functions);
            previous->files[i].constants = std::move(bindings[i]->constants);
            bindings[i]->bind_machine_members();
            previous->remember_operators(i, *bindings[i]);
            previous->files[i].local_diagnostics = context.files[i].binding_diagnostics.size();
        }
        if (before_checks) before_checks();
        if (previous->target == purpose::editor && templates.instance_count() && defer_checks && defer_checks()) {
            state->checks_pending = true;
            previous->instances = std::move(state);
            return rebound;
        }
        previous->analyze(*state, sources, index_only);
        if (previous->target != purpose::completion && templates.instance_count()) previous->instances = std::move(state);
        return rebound;
    }
} // namespace mamba
