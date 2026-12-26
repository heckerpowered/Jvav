#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/flow/closures.h>
#include <messages.h>

#include "file_jobs.h"
#include "incremental_analysis.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <unordered_map>

namespace mamba {
    exception_range exception_pattern(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern) {
        if (!pattern) return { 1, std::numeric_limits<std::int32_t>::max() };
        const auto* expr = file.expression_for(*pattern);
        if (!expr || !is_enum_type(expr->type)) return { 1, 0 };
        const auto& type = context.declarations.definition(expr->type);
        const auto first = type.first_exception;
        if (const auto* ordinal = std::get_if<std::int32_t>(&expr->constant)) return { first + *ordinal, first + *ordinal };
        return { first, first + static_cast<std::int32_t>(type.members.size()) - 1 };
    }

    std::int32_t exception_code(const compilation_context& context, exception_value value) {
        if (value.type == type_symbol::void_type) return import_failure_code - value.ordinal;
        return context.declarations.definition(value.type).first_exception + value.ordinal;
    }

    std::string exception_name(const compilation_context& context, exception_value value) {
        if (value == import_failure) return "dynamic_import_error";
        if (value == empty_optional) return "empty_optional";
        if (value == bad_cast) return "bad_cast";
        const auto& type = context.declarations.definition(value.type);
        return type.name + "." + type.members.at(value.ordinal);
    }
}

namespace mamba::detail {
    namespace {
        // The producer set is stable for one propagation pass. Exception sets
        // keep growing, so cache only IDs and always read their live effects.
        class coroutine_producers {
            const compilation_context& context;
            std::optional<std::vector<symbol_id>> ids;

        public:
            explicit coroutine_producers(const compilation_context& context) : context(context) {}

            std::span<const symbol_id> all() {
                if (!ids) {
                    ids.emplace();
                    for (const auto& [name, id] : context.functions)
                        if (context.function_syntax(id).resumable()) ids->push_back(id);
                }
                return *ids;
            }
        };

        struct exception_dependencies {
            std::vector<symbol_id> callees;
            bool filtered = false;
        };

        // A call and its argument evaluations share a surrounding handler list.
        // Each catch body starts outside the try it handles.
        class exception_analysis {
            const compilation_context& context;
            const compilation_unit_result& file;
            coroutine_producers& producers;
            exception_dependencies* dependencies;

            void include_call(symbol_id id, exception_set& result) const {
                if (dependencies) dependencies->callees.push_back(id);
                const auto& callee = std::get<function_symbol>(context[id].value);
                result.insert(callee.exceptions.begin(), callee.exceptions.end());
            }

        public:
            exception_analysis(const compilation_context& context, const compilation_unit_result& file, coroutine_producers& producers, exception_dependencies* dependencies = nullptr)
                : context(context), file(file), producers(producers), dependencies(dependencies) {}

            void include_result_copy(type_symbol type, exception_set& result) const {
                const bound_expression copy{ .type = type, .transfer = value_transfer::copy };
                for (const auto id : transfer_operations(context, copy, name_expression{}).calls) include_call(id, result);
            }

            void thrown(node_id node, exception_set& result) const {
                const auto* exception = file.expression_for(node);
                if (!exception || !is_enum_type(exception->type)) return;
                if (const auto* ordinal = std::get_if<std::int32_t>(&exception->constant)) result.insert({ exception->type, *ordinal });
                else for (std::size_t i = 0; i < context.declarations.definition(exception->type).members.size(); ++i)
                    result.insert({ exception->type, static_cast<std::int32_t>(i) });
            }

            void operation(node_id node, const syntax_value& value, const bound_expression* bound, exception_set& result) const {
                const auto* call = std::get_if<call_expression>(&value);
                if (bound && (bound->transfer == value_transfer::copy || (bound->transfer == value_transfer::copy_payload && call && !call->checked_conversion) || (call && call->base_copy) || (bound->operation && !bound->operation->checked &&
                    bound->operation->dynamic_target != type_symbol::error)))
                    for (const auto id : transfer_operations(context, *bound, value).calls) include_call(id, result);
                if (const auto* op = std::get_if<unary_expression>(&value); op && op->operation == token_kind::await_expression) {
                    if (bound && is_struct_type(bound->type)) include_result_copy(bound->type, result);
                    // Direct calls and immutable locals preserve the producer's
                    // inferred effect. An erased handle can carry any producer.
                    auto origin = op->operand;
                    while (const auto id = file.symbol_for(origin)) {
                        if (id->file_index != file.scope.file_index) break;
                        const auto* local = std::get_if<variable_symbol>(&context[*id].value);
                        if (!local || !local->read_only || local->reassigned) break;
                        const auto* declaration = std::get_if<variable_declaration>(&file.syntax.tree[local->declaration].value);
                        if (!declaration || declaration->initializer.index >= origin.index) break;
                        origin = declaration->initializer;
                    }
                    const auto producer = file.symbol_for(origin);
                    if (producer && std::holds_alternative<function_symbol>(context[*producer].value) && context.function_syntax(*producer).asynchronous)
                        include_call(*producer, result);
                    else if (const auto* input = file.expression_for(op->operand)) {
                        for (const auto candidate : producers.all()) {
                            const auto& syntax = context.function_syntax(candidate);
                            if (!syntax.asynchronous) continue;
                            const auto produced = std::get<function_symbol>(context[candidate].value).return_type;
                            // Advancing an async generator publishes its exceptions on a boolean completion.
                            if (produced == input->type || (syntax.yielding && context.declarations.awaited_type(input->type) == type_symbol::boolean))
                                include_call(candidate, result);
                        }
                    }
                }
                if (bound && bound->throws_empty) result.insert(empty_optional);
                if (bound && bound->throws_bad_cast) result.insert(bad_cast);
                if (call && !call->checked_conversion) {
                    // Use the same possible targets as the generated dispatcher,
                    // including callbacks forwarded through parameters and returns.
                    if (const auto& plan = context.closure_layouts; plan && !file.indirect_calls.empty()) {
                        const auto& calls = plan->units[file.scope.file_index].calls;
                        if (const auto it = calls.find(node.index); it != calls.end()) {
                            const auto& family = plan->families[it->second];
                            if (!family.native_use)
                                for (const auto& source : family.producers) include_call(source.function, result);
                        }
                    } else if (const auto indirect = file.indirect_calls.find(node.index); indirect != file.indirect_calls.end() && is_struct_type(indirect->second.type)) {
                        const auto& record = context.declarations.native_definition(indirect->second.type);
                        if (record.closure_signature != type_symbol::error)
                            include_call(context.files[record.file_index].closures.at(record.node_index).function, result);
                    }
                    const auto id = file.symbol_for(node);
                    if (id && std::holds_alternative<function_symbol>(context[*id].value) && !context.function_syntax(*id).resumable()) include_call(*id, result);
                }
            }

            void collect(node_id root, exception_set& result) const {
                std::vector<node_id> pending{ root };
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    const auto& value = file.syntax.tree[node].value;
                    const auto* bound = file.expression_for(node);
                    if (bound && !std::holds_alternative<std::monostate>(bound->constant)) continue;
                    operation(node, value, bound, result);
                    if (const auto* control = std::get_if<control_expression>(&value)) {
                        if (const auto* graph = file.flow_for(node)) collect(*graph, result);
                        else pending.push_back(control->statement);
                    } else if (const auto* exit = std::get_if<return_statement>(&value)) {
                        if (exit->expression) pending.push_back(*exit->expression);
                    } else if (const auto* exit = std::get_if<break_statement>(&value)) {
                        if (exit->expression) pending.push_back(*exit->expression);
                    } else if (const auto* raised = std::get_if<throw_statement>(&value)) {
                        pending.push_back(raised->expression);
                        thrown(raised->expression, result);
                    } else if (const auto* var = std::get_if<variable_declaration>(&value)) {
                        pending.push_back(var->initializer);
                    } else if (const auto* call = std::get_if<call_expression>(&value)) {
                        pending.insert(pending.end(), call->arguments.begin(), call->arguments.end());
                    } else if (const auto* selection = std::get_if<match_statement>(&value)) {
                        selection->for_each_child([&](node_id child) { pending.push_back(child); });
                    } else if (const auto* attempt = std::get_if<try_expression>(&value)) {
                        if (attempt->kind == try_kind::forced || attempt->kind == try_kind::optional) continue;
                        if (dependencies) dependencies->filtered = true;
                        exception_set nested;
                        collect(attempt->body, nested);
                        for (const auto& handler : attempt->handlers) {
                            const auto range = exception_pattern(context, file, handler.pattern);
                            const auto matched = std::erase_if(nested, [&](auto e) { return range.contains(exception_code(context, e)); });
                            if (matched) pending.push_back(handler.body);
                        }
                        result.insert(nested.begin(), nested.end());
                    } else if (const auto* op = std::get_if<binary_expression>(&value)) {
                        pending.push_back(op->left);
                        pending.push_back(op->right);
                    } else if (const auto* op = std::get_if<unary_expression>(&value)) {
                        pending.push_back(op->operand);
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&value)) {
                        pending.push_back(group->expression);
                    } else if (const auto* assign = std::get_if<assignment_expression>(&value)) {
                        if (!assign->overloaded_compound()) pending.push_back(assign->target);
                        pending.push_back(assign->value);
                    } else if (const auto* item = std::get_if<subscript_expression>(&value)) {
                        pending.push_back(item->array);
                        pending.push_back(item->index);
                    } else if (const auto* array = std::get_if<array_expression>(&value)) {
                        pending.insert(pending.end(), array->elements.begin(), array->elements.end());
                    }
                    // noexcept operands are bound but never executed.
                }
            }

            void collect(const control_flow_graph& graph, exception_set& result, control_flow_graph* refined = nullptr) const {
                std::vector<bool> reached(graph.blocks.size());
                std::vector<block_id> pending;
                auto visit = [&](block_id id) {
                    if (!reached[id.index]) pending.push_back(id);
                    reached[id.index] = true;
                };
                visit(graph.entry);
                while (!pending.empty()) {
                    const auto id = pending.back();
                    pending.pop_back();
                    const auto& block = graph.blocks[id.index];
                    exception_set raised;
                    for (const auto node : block.operations) collect(node, raised);
                    if (block.yielded) collect(*block.yielded, raised);
                    for (const auto& exit : block.expression_exits) if (exit.target) visit(*exit.target);
                    if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator)) {
                        const auto* exit = std::get_if<break_statement>(&file.syntax.tree[*block.loop_exit].value);
                        if (exit && exit->expression) collect(*exit->expression, raised);
                    }
                    if (const auto* edge = std::get_if<jump>(&block.terminator)) {
                        visit(edge->target);
                    } else if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                        collect(branch->condition, raised);
                        visit(branch->if_true);
                        visit(branch->if_false);
                    } else if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                        const auto& ret = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                        if (ret.expression) collect(*ret.expression, raised);
                    } else if (const auto* statement = std::get_if<throw_terminator>(&block.terminator)) {
                        const auto node = statement->expression;
                        collect(node, raised);
                        thrown(node, raised);
                    }
                    if (refined) refined->blocks[id.index].handlers.clear();
                    if (dependencies && !block.handlers.empty()) dependencies->filtered = true;
                    for (const auto& handler : block.handlers) {
                        const auto range = exception_pattern(context, file, handler.pattern);
                        if (!std::erase_if(raised, [&](auto e) { return range.contains(exception_code(context, e)); })) continue;
                        visit(handler.target);
                        if (refined) refined->blocks[id.index].handlers.push_back(handler);
                    }
                    result.insert(raised.begin(), raised.end());
                }
                if (!refined) return;
                for (std::size_t i = 0; i < reached.size(); ++i) {
                    refined->blocks[i].reachable = reached[i];
                    refined->blocks[i].predecessors.clear();
                }
                for (std::size_t i = 0; i < reached.size(); ++i) {
                    refined->blocks[i].for_each_successor([&](block_id target) {
                        refined->blocks[target.index].predecessors.push_back({ i });
                    });
                }
            }
        };
    }

    exception_set operation_exceptions(const compilation_context& context, const compilation_unit_result& file, node_id node, bool explicit_throw) {
        coroutine_producers producers(context);
        exception_analysis analysis(context, file, producers);
        exception_set raised;
        if (explicit_throw) analysis.thrown(node, raised);
        else analysis.operation(node, file.syntax.tree[node].value, file.expression_for(node), raised);
        return raised;
    }

    static void propagate_exceptions(compilation_context& context, std::size_t worker_count, std::vector<exception_work>& work, std::optional<std::size_t> consumer, std::span<const unsigned char> static_imports = {}, const incremental_analysis* cache = nullptr) {
        const bool active = std::ranges::any_of(context.files, [](const auto& file) { return file.syntax.has_exception_syntax; });
        // An independent, non-resumable consumer has no external callers,
        // including those through erased coroutine handles. Its callees
        // retain their fixed point. Rebuild its own cycles from empty sets.
        // A changed producer can reach a callback in an otherwise unchanged file.
        if (!active || work.size() != context.files.size() || context.closure_layouts) consumer.reset();
        work.resize(context.files.size());
        struct dependencies {
            std::vector<symbol_id> callers;
            bool queued = false;
            bool forwards_all = false;
        };
        // Most symbols are variables, parameters or signatures without a
        // body. Only functions reached by inference need reverse edges.
        std::vector<std::unordered_map<std::size_t, dependencies>> functions(context.files.size());
        std::deque<symbol_id> pending;
        auto enqueue = [&](symbol_id id) {
            auto& entry = functions[id.file_index][id.index];
            if (entry.queued) return;
            entry.queued = true;
            pending.push_back(id);
        };
        // Seed each file independently, then enqueue bodies in declaration
        // order once every callee has its initial exception set.
        auto seed = [&](std::size_t i, const incremental_analysis::saved_evaluation* prior = nullptr) {
            auto& file = context.files[i];
            auto& local = work[i];
            if (!prior) {
                local.bodies.clear();
                local.contracts.clear();
                local.queries.clear();
            }
            if (!static_imports.empty() && static_imports[i] && file.control_flow.empty() && !file.syntax.has_exception_syntax) return;
            for (std::size_t j = prior ? prior->symbols : 0; j < file.symbols.size(); ++j) {
                auto* fn = std::get_if<function_symbol>(&file.symbols[j].value);
                if (!fn) continue;
                fn->exceptions.clear();
                if (context.has_dynamic_imports) {
                    const auto* declaration = std::get_if<function_declaration>(&file.syntax.tree[fn->declaration].value);
                    const auto* external = declaration ? declaration->external() : nullptr;
                    if (external && external->dynamic() && !external->optional() && !external->fallback)
                        fn->exceptions.insert(import_failure);
                }
                if (!active) continue;
                const bool body = file.flow_for(fn->declaration) != nullptr;
                if (body) local.bodies.push_back(j);
                // Only an enqueued body can gain exceptions during propagation.
                if (body || !fn->is_noexcept() || !fn->dispatch_targets.empty()) local.contracts.push_back(j);
            }
            if (!active) return;
            const auto& nodes = file.syntax.tree.nodes;
            for (std::size_t j = prior ? prior->nodes : 0; j < nodes.size(); ++j)
                if (std::holds_alternative<noexcept_expression>(nodes[j].value)) local.queries.push_back({ j });
        };
        if (consumer) {
            if (cache && cache->extension) {
                for (const auto& [i, declarations] : cache->extension->declarations) {
                    const auto first = work[i].bodies.size();
                    seed(i, &cache->saved[i]);
                    for (auto j = first; j < work[i].bodies.size(); ++j) enqueue({i, work[i].bodies[j]});
                }
            }
            seed(*consumer);
        } else for_each_file(context, worker_count, seed);
        if (!active) {
            work.clear();
            return;
        }
        const auto first = consumer.value_or(0);
        const auto end = consumer ? first + 1 : work.size();
        for (auto i = first; i < end; ++i)
            for (const auto j : work[i].bodies) enqueue({ i, j });
        // Traverse the same graph for dependencies and exceptions. Implicit
        // copies, supplied defaults and synthesized operators may have no
        // call node in the original source range.
        coroutine_producers producers(context);
        exception_dependencies edges;
        auto analyze = [&](symbol_id id, dependencies& entry, function_symbol& fn) {
            auto& file = context.files[id.file_index];
            const auto before = fn.exceptions.size();
            edges.callees.clear();
            edges.filtered = false;
            for (const auto& [type, witness] : fn.dispatch_targets) {
                edges.callees.push_back(witness);
                const auto& exceptions = std::get<function_symbol>(context[witness].value).exceptions;
                fn.exceptions.insert(exceptions.begin(), exceptions.end());
            }
            // A frame defers exceptions until the caller advances it. Each
            // concrete method can receive any producer of the same type.
            const bool iterator = fn.coroutine_method == "has_next" || fn.coroutine_method == "next";
            if (iterator || fn.coroutine_method == "resume" || fn.coroutine_method == "result" || fn.coroutine_method == "wait_all") {
                const auto receiver = std::get<parameter_symbol>(context[fn.parameters.front()].value).type;
                const bool async = context.declarations.awaited_type(receiver) != type_symbol::error;
                const auto element = context.declarations.handle_argument(receiver, "std.concurrency.coroutine.generator_iterator<");
                for (const auto candidate : producers.all()) {
                    const auto& syntax = context.function_syntax(candidate);
                    if (async ? !syntax.asynchronous : !syntax.yielding || syntax.asynchronous) continue;
                    if (iterator && element == type_symbol::error) continue;
                    const auto& producer = std::get<function_symbol>(context[candidate].value);
                    if (iterator ? context.declarations.generator_element(producer.return_type) != element : producer.return_type != receiver) continue;
                    edges.callees.push_back(candidate);
                    fn.exceptions.insert(producer.exceptions.begin(), producer.exceptions.end());
                }
            }
            exception_analysis analysis(context, file, producers, &edges);
            if (fn.coroutine_method == "result" && is_struct_type(fn.return_type)) analysis.include_result_copy(fn.return_type, fn.exceptions);
            analysis.collect(*file.flow_for(fn.declaration), fn.exceptions);
            entry.forwards_all = !edges.filtered;
            for (const auto callee : edges.callees) {
                // All bodies in this revision were enqueued before propagation.
                // Dependencies outside that set already reached a fixed point.
                if (consumer && !functions[callee.file_index].contains(callee.index)) continue;
                auto& callers = functions[callee.file_index][callee.index].callers;
                if (!std::ranges::contains(callers, id)) callers.push_back(id);
            }
            return before != fn.exceptions.size();
        };
        while (!pending.empty()) {
            const auto id = pending.front();
            pending.pop_front();
            auto& entry = functions[id.file_index][id.index];
            entry.queued = false;
            auto& fn = std::get<function_symbol>(context.files[id.file_index].symbols[id.index].value);
            if (!entry.forwards_all && !analyze(id, entry, fn)) continue;
            // Without handlers, a body's dependencies are fixed after one
            // traversal. Only newly reachable catches need another CFG walk.
            for (const auto caller : entry.callers) {
                if (caller == id && entry.forwards_all) continue;
                if (functions[caller.file_index].at(caller.index).forwards_all) {
                    auto& effects = std::get<function_symbol>(context.files[caller.file_index].symbols[caller.index].value).exceptions;
                    const auto before = effects.size();
                    effects.insert(fn.exceptions.begin(), fn.exceptions.end());
                    if (effects.size() == before) continue;
                }
                enqueue(caller);
            }
        }

        // Only Jvav dispatchers can carry exception status. A callback that
        // also crosses a native ABI boundary must still be nonthrowing.
        std::vector<std::set<std::size_t>> dispatched(context.files.size());
        if (const auto& plan = context.closure_layouts) {
            auto record = [&](std::size_t slot) {
                for (const auto& producer : plan->families[slot].producers)
                    dispatched[producer.function.file_index].insert(producer.function.index);
            };
            for (const auto slot : plan->order) record(slot);
            for (const auto slot : plan->captureless) record(slot);
        }
        // Binding clears diagnostics, refined flows and noexcept values on
        // every revision, even in files whose exception sets were retained.
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            auto& file = context.files[i];
            const auto& tree = file.syntax.tree;
            const auto& language = file.syntax.language;
            exception_analysis analysis(context, file, producers);
            // A throwing function has an extra status parameter. Check this
            // only after exception inference across all translation units.
            for (const auto& [node, target] : file.function_addresses) {
                if (!std::get<function_symbol>(context[target].value).is_noexcept())
                    file.binding_diagnostics.push_back({ tree.nodes[node].span, language(msg::function_address_throwing, context[target].name) });
            }
            for (const auto index : work[i].contracts) {
                const auto& symbol = file.symbols[index];
                const auto* fn = &std::get<function_symbol>(symbol.value);
                const auto& declaration = std::get<function_declaration>(tree[fn->declaration].value);
                // A concrete virtual body defines its own exception set. Do
                // not use the union of dispatch targets as the allowed set.
                if (!declaration.modifiers.abstract && !fn->dispatch_targets.empty() && !declaration.declared_noexcept) {
                    exception_set allowed;
                    if (const auto* graph = file.flow_for(fn->declaration)) analysis.collect(*graph, allowed);
                    for (auto [type, target] : fn->dispatch_targets) {
                        const auto& raised = std::get<function_symbol>(context[target].value).exceptions;
                        if (std::ranges::all_of(raised, [&](auto code) { return allowed.contains(code); })) continue;
                        auto& owner = context.files[target.file_index];
                        owner.binding_diagnostics.push_back({ context[target].name_span, owner.syntax.language(msg::invalid_override_contract, symbol.name) });
                        break;
                    }
                }
                if (fn->is_noexcept()) continue;
                if (declaration.is_lambda) {
                    // Binding errors in any unit prevent closure analysis. Avoid
                    // diagnosing every unrelated callback as a native boundary.
                    if (!context.closure_layouts || dispatched[i].contains(index)) continue;
                    file.binding_diagnostics.push_back({ symbol.name_span, language(msg::lambda_throw) });
                } else if (declaration.declared_noexcept || !declaration.machine_target.empty()) {
                    file.binding_diagnostics.push_back({ symbol.name_span, language(msg::noexcept_violation, symbol.name, exception_name(context, *fn->exceptions.begin())) });
                }
            }
            // Only keep exceptional edges that can actually reach a handler.
            // Preserve the original graph for later incremental revisions.
            for (const auto& [owner, graph] : file.control_flow) {
                if (std::ranges::none_of(graph.blocks, [](const auto& block) { return !block.handlers.empty(); })) continue;
                auto& refined = file.evaluated.flows.emplace(owner, graph).first->second;
                exception_set ignored;
                analysis.collect(graph, ignored, &refined);
            }
            if (const auto* graph = file.flow_for(tree.root)) {
                exception_set escaping;
                analysis.collect(*graph, escaping);
                if (!escaping.empty()) file.binding_diagnostics.push_back({ tree[tree.root].span, language(msg::uncaught_exception, exception_name(context, *escaping.begin())) });
            }
            for (const auto node : work[i].queries) {
                const auto* value = file.expression_for(node);
                if (!value) continue;
                exception_set escaping;
                analysis.collect(std::get<noexcept_expression>(tree[node].value).operand, escaping);
                auto result = *value;
                result.constant = escaping.empty();
                file.evaluated.values.insert_or_assign(node.index, std::move(result));
            }
        }
        check_construction(context, true);
    }

    void infer_exceptions(compilation_context& context, std::size_t worker_count) {
        std::vector<exception_work> work;
        propagate_exceptions(context, worker_count, work, {});
    }

    void infer_exceptions(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t> changed) {
        if (cache.extension) changed = cache.extension->consumer;
        propagate_exceptions(context, changed ? 1 : 0, cache.exceptions, changed, cache.static_imports, &cache);
    }
}
