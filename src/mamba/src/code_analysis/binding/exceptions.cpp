#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/construction.h>
#include <messages.h>

#include "file_jobs.h"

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
        // A call and its argument evaluations share a surrounding handler list.
        // Each catch body starts outside the try it handles.
        class exception_analysis {
            const compilation_context& context;
            const compilation_unit_result& file;
            std::vector<symbol_id>* dependencies;

            void include_call(symbol_id id, exception_set& result) const {
                if (dependencies) dependencies->push_back(id);
                const auto& callee = std::get<function_symbol>(context[id].value);
                result.insert(callee.exceptions.begin(), callee.exceptions.end());
            }

        public:
            exception_analysis(const compilation_context& context, const compilation_unit_result& file, std::vector<symbol_id>* dependencies = nullptr)
                : context(context), file(file), dependencies(dependencies) {}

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
                        for (const auto& [name, candidate] : context.functions) {
                            if (context.function_syntax(candidate).asynchronous &&
                                std::get<function_symbol>(context[candidate].value).return_type == input->type)
                                include_call(candidate, result);
                        }
                    }
                }
                if (bound && bound->throws_empty) result.insert(empty_optional);
                if (bound && bound->throws_bad_cast) result.insert(bad_cast);
                if (call && !call->checked_conversion) {
                    // A concrete closure has exactly one target, even before
                    // closure lowering synthesizes the invocation dispatcher.
                    if (const auto indirect = file.indirect_calls.find(node.index); indirect != file.indirect_calls.end() && is_struct_type(indirect->second.type)) {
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
        exception_analysis analysis(context, file);
        exception_set raised;
        if (explicit_throw) analysis.thrown(node, raised);
        else analysis.operation(node, file.syntax.tree[node].value, file.expression_for(node), raised);
        return raised;
    }

    void infer_exceptions(compilation_context& context, std::size_t worker_count) {
        // Rebuild even for unchanged callers. A callee can gain or lose a
        // throw without changing its name, parameters or normal result.
        const bool active = std::ranges::any_of(context.files, [](const auto& file) { return file.syntax.has_exception_syntax; });
        struct dependencies {
            std::vector<symbol_id> callers;
            bool queued = false;
        };
        // Most symbols are variables, parameters or signatures without a
        // body. Only functions reached by inference need reverse edges.
        std::vector<std::unordered_map<std::size_t, dependencies>> functions(context.files.size());
        struct file_work {
            std::vector<std::size_t> bodies;
            std::vector<std::size_t> contracts;
            std::vector<node_id> queries;
        };
        std::vector<file_work> work(context.files.size());
        std::deque<symbol_id> pending;
        auto enqueue = [&](symbol_id id) {
            auto& entry = functions[id.file_index][id.index];
            if (entry.queued) return;
            entry.queued = true;
            pending.push_back(id);
        };
        // Seed each file independently, then enqueue bodies in declaration
        // order once every callee has its initial exception set.
        for_each_file(context, worker_count, [&](std::size_t i) {
            auto& file = context.files[i];
            auto& local = work[i];
            for (std::size_t j = 0; j < file.symbols.size(); ++j) {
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
            for (std::size_t j = 0; j < nodes.size(); ++j)
                if (std::holds_alternative<noexcept_expression>(nodes[j].value)) local.queries.push_back({ j });
        });
        if (!active) return;
        for (std::size_t i = 0; i < work.size(); ++i)
            for (const auto j : work[i].bodies) enqueue({ i, j });
        // Traverse the same graph for dependencies and exceptions. Implicit
        // copies, supplied defaults and synthesized operators may have no
        // call node in the original source range.
        std::vector<symbol_id> callees;
        while (!pending.empty()) {
            const auto id = pending.front();
            pending.pop_front();
            auto& entry = functions[id.file_index][id.index];
            entry.queued = false;
            auto& file = context.files[id.file_index];
            auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
            const auto before = fn.exceptions.size();
            callees.clear();
            for (const auto& [type, witness] : fn.dispatch_targets) {
                callees.push_back(witness);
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
                for (const auto& [name, candidate] : context.functions) {
                    const auto& syntax = context.function_syntax(candidate);
                    if (async ? !syntax.asynchronous : !syntax.yielding) continue;
                    const auto& producer = std::get<function_symbol>(context[candidate].value);
                    if (iterator ? context.declarations.generator_element(producer.return_type) != element : producer.return_type != receiver) continue;
                    callees.push_back(candidate);
                    fn.exceptions.insert(producer.exceptions.begin(), producer.exceptions.end());
                }
            }
            exception_analysis(context, file, &callees).collect(*file.flow_for(fn.declaration), fn.exceptions);
            for (const auto callee : callees) {
                auto& callers = functions[callee.file_index][callee.index].callers;
                if (!std::ranges::contains(callers, id)) callers.push_back(id);
            }
            if (before == fn.exceptions.size()) continue;
            for (const auto caller : entry.callers) enqueue(caller);
        }

        for (std::size_t i = 0; i < context.files.size(); ++i) {
            auto& file = context.files[i];
            const auto& tree = file.syntax.tree;
            const auto& language = file.syntax.language;
            exception_analysis analysis(context, file);
            // A throwing function has an extra status parameter. Check this
            // only after exception inference across all translation units.
            for (const auto& [node, target] : file.function_addresses) {
                if (!std::get<function_symbol>(context[target].value).is_noexcept())
                    file.binding_diagnostics.push_back({ tree.nodes[node].span, language(msg::function_address_throwing, context[target].name) });
            }
            // Only an inline worker body can transfer its exception to the
            // joining thread. Erased callbacks still have a nonthrowing ABI.
            std::set<std::size_t> workers;
            if (!file.closures.empty()) {
                for (const auto& [site, callee] : file.bindings) {
                    if (!context[callee].name.starts_with("std.concurrency.thread.thread$") || context.module(callee.file_index) != "$std") continue;
                    const auto* call = std::get_if<call_expression>(&tree.nodes[site].value);
                    if (!call || call->arguments.empty()) continue;
                    const auto action = call->arguments.back();
                    const auto closure = file.closures.find(action.index);
                    if (closure == file.closures.end()) continue;
                    const auto* bound = file.expression_for(action);
                    if (bound && is_struct_type(bound->type) && context.declarations.native_definition(bound->type).closure_signature != type_symbol::error)
                        workers.insert(closure->second.function.index);
                }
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
                    if (workers.contains(index)) continue;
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
}
