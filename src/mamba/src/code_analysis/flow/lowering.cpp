#include <code_analysis/flow/lowering.h>
#include <code_analysis/assembly.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>

#include "../binding/analysis_functions.h"
#include "../binding/file_jobs.h"
#include "../binding/incremental_analysis.h"
#include "file_conditions.h"

#include <utility>

namespace mamba::detail {
    // Contextual typing and lowering must agree on the result of each
    // fall-through branch. A transfer never contributes a result.
    std::vector<std::size_t> block_results(std::span<const syntax_node> nodes, node_id statement) {
        std::vector<node_id> pending;
        std::vector<std::size_t> results;
        for (;;) {
            const auto& syntax = nodes[statement.index].value;
            if (const auto* block = std::get_if<block_statement>(&syntax)) {
                if (block->statements.empty()) return {};
                statement = block->statements.back();
                continue;
            }
            if (const auto* branch = std::get_if<if_statement>(&syntax)) {
                if (!branch->else_branch || branch->constant_begin) return {};
                pending.push_back(*branch->else_branch);
                statement = branch->then_branch;
                continue;
            }
            if (const auto* value = std::get_if<expression_statement>(&syntax)) {
                if (value->discarded || value->requires_constant) return {};
                results.push_back(value->expression.index);
            } else if (!std::holds_alternative<return_statement>(syntax) && !std::holds_alternative<throw_statement>(syntax) &&
                       !std::holds_alternative<break_statement>(syntax) && !std::holds_alternative<continue_statement>(syntax)) return {};
            if (pending.empty()) {
                // Expansion may have appended a branch outside source order.
                if (results.size() > 1) std::ranges::sort(results);
                return results;
            }
            statement = pending.back();
            pending.pop_back();
        }
    }

    namespace {
        void analyze_reachability(control_flow_graph& graph) {
            for (std::size_t index = 0; index < graph.blocks.size(); ++index) {
                graph.blocks[index].for_each_successor([&](block_id target) {
                    graph.blocks[target.index].predecessors.push_back({ index });
                });
            }

            std::vector<block_id> pending{ graph.entry };
            graph.blocks[graph.entry.index].reachable = true;
            while (!pending.empty()) {
                const auto current = pending.back();
                pending.pop_back();
                graph.blocks[current.index].for_each_successor([&](block_id target) {
                    auto& next = graph.blocks[target.index];
                    if (next.reachable) return;

                    next.reachable = true;
                    pending.push_back(target);
                });
            }
        }

        struct loop_destinations {
            block_id on_break;
            block_id on_continue;
            std::size_t keep;
        };

        class lowerer {
        public:
            lowerer(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id owner) :
                file(file), nodes(nodes) {
                // Template binding can supply a detached span. Only synthesized
                // callback nodes are outside it until defaults are published.
                const auto& syntax = (owner.index < nodes.size() ? nodes[owner.index] : file.syntax.tree[owner]).value;
                in_function = std::holds_alternative<function_declaration>(syntax);
                if (const auto* control = std::get_if<control_expression>(&syntax)) {
                    in_function = true;
                    const auto* block = std::get_if<block_statement>(&nodes[control->statement.index].value);
                    if (control->kind == control_kind::callback) {
                        callback = true;
                        result_loop = owner;
                    } else if (control->kind == control_kind::loop)
                        result_loop = block && !block->expanded_loop && !block->statements.empty() ? block->statements.back() : control->statement;
                    else if (control->kind == control_kind::block) results = block_results(nodes, control->statement);
                }
                compile_time = std::holds_alternative<block_statement>(syntax) ||
                    (std::holds_alternative<function_declaration>(syntax) && std::get<function_declaration>(syntax).evaluation == evaluation_policy::immediate);
            }

            control_flow_graph lower(std::span<const node_id> statements, bool for_interpreter = false) {
                if (for_interpreter) compile_time = true;
                graph.entry = new_block();
                // A callback has a local result destination like a loop
                // expression, but falling through never repeats its body.
                if (callback) {
                    graph.fallthrough = new_block();
                    loops.emplace(result_loop->index, loop_destinations{graph.fallthrough, graph.fallthrough, 0});
                }
                auto previous = graph.entry;
                const auto tail = lower_sequence(statements, graph.entry, previous);
                if (!callback) graph.fallthrough = new_block();
                connect(tail, graph.fallthrough);

                analyze_reachability(graph);
                for (const auto& [owner, destinations] : loops)
                    graph.loops.push_back({ node_id{ owner }, destinations.on_break, destinations.on_continue, yields_result(destinations) });
                if (result_loop && loops.contains(result_loop->index)) {
                    const auto exit = loops.at(result_loop->index).on_break;
                    for (const auto& block : graph.blocks) {
                        if (!block.reachable) continue;
                        if (!block.loop_exit) block.for_each_branch([&](block_id target) {
                            if (target == exit) graph.has_empty_exit = true;
                        });
                        for (const auto& edge : block.expression_exits)
                            if (edge.target == exit && !edge.yielded) graph.has_empty_exit = true;
                    }
                }
                if (!for_interpreter) report_unreachable_statements();
                return std::move(graph);
            }

        private:
            compilation_unit_result& file;
            std::span<const syntax_node> nodes;
            bool in_function;
            bool callback = false;
            bool compile_time;
            control_flow_graph graph{};
            std::unordered_map<std::size_t, loop_destinations> loops;
            std::vector<catch_target> handlers;
            std::vector<node_id> owners;
            std::optional<node_id> result_loop;
            std::vector<std::size_t> results;

            block_id new_block() {
                const block_id id{ graph.blocks.size() };
                graph.blocks.emplace_back().handlers = handlers;
                return id;
            }

            // A return, break or continue already terminated its block.
            void connect(std::optional<block_id> tail, block_id target) {
                if (tail) graph.blocks[tail->index].terminator = jump{ target };
            }

            void track_owner(node_id declaration) {
                const auto id = file.symbol_for(declaration);
                if (!id) return;
                const auto* var = std::get_if<variable_symbol>(&file.symbols[id->index].value);
                if (!var || !var->type || var->borrowed_from) return;
                const auto type = inline_element(*var->type);
                if (!var->borrowed_field && !owns_handle(type) && !is_struct_type(type)) return;
                owners.push_back(declaration);
                // Each handler leaves its entire protected region. Slots that
                // never ran or already left an inner block contain null.
                for (const auto& handler : handlers)
                    graph.blocks[handler.target.index].release_on_entry.push_back(declaration);
            }

            block_id leave_scope(block_id tail, std::size_t keep) {
                if (owners.size() == keep) return tail;
                const auto cleanup = new_block();
                graph.blocks[cleanup.index].release_on_entry.assign(owners.begin() + keep, owners.end());
                connect(tail, cleanup);
                return cleanup;
            }

            bool yields_result(const loop_destinations& loop) const {
                return result_loop && loops.contains(result_loop->index) && loop.on_break == loops.at(result_loop->index).on_break;
            }

            void record_exit(block_id source, node_id statement, std::span<const node_id> inner = {}) {
                auto& exits = graph.blocks[source.index].expression_exits;
                if (std::ranges::any_of(exits, [&](const auto& edge) { return edge.statement.index == statement.index; })) return;
                const auto& syntax = nodes[statement.index].value;
                if (std::holds_alternative<return_statement>(syntax)) {
                    exits.push_back({statement});
                    return;
                }
                const auto target = file.loop_targets.find(statement.index);
                if (target == file.loop_targets.end()) return;
                auto& edge = exits.emplace_back(expression_exit{statement});
                std::size_t keep = 0;
                if (auto it = loops.find(target->second.index); it != loops.end()) {
                    const auto& loop = it->second;
                    const auto* exit = std::get_if<break_statement>(&syntax);
                    edge.target = exit ? loop.on_break : loop.on_continue;
                    if (exit && yields_result(loop)) edge.yielded = exit->expression;
                    keep = loop.keep;
                }
                edge.releases.assign(owners.begin() + keep, owners.end());
                edge.releases.insert(edge.releases.end(), inner.begin(), inner.end());
            }

            // Nested graphs have already resolved their own loops. Forward
            // only exits that still need a destination outside that graph.
            void expression_exits(block_id source, node_id expression) {
                std::vector<node_id> pending{expression};
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    // Defaults and implicit conversions can be appended
                    // while binding still holds a span of the parsed nodes.
                    const auto& syntax = (node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node]).value;
                    if (std::holds_alternative<lambda_expression>(syntax) || std::holds_alternative<unevaluated_expression>(syntax) ||
                        std::holds_alternative<layout_expression>(syntax)) continue;
                    if (const auto* value = file.expression_for(node); value && !std::holds_alternative<std::monostate>(value->constant)) continue;
                    if (const auto* control = std::get_if<control_expression>(&syntax)) {
                        if (control->kind == control_kind::transfer) record_exit(source, control->statement);
                        else {
                            if (const auto* inner = file.flow_for(node)) for (const auto& block : inner->blocks) {
                                if (!block.reachable) continue;
                                if (const auto* result = std::get_if<return_terminator>(&block.terminator))
                                    record_exit(source, result->statement);
                                for (const auto& edge : block.expression_exits)
                                    if (!edge.target) record_exit(source, edge.statement, edge.releases);
                            }
                            continue;
                        }
                    }
                    visit_children(syntax, [&](node_id child) { pending.push_back(child); });
                }
            }

            void report_unreachable_statements() {
                for (const auto& boundary : graph.boundaries) {
                    if (!graph.blocks[boundary.previous.index].reachable) continue;
                    if (graph.blocks[boundary.current.index].reachable) continue;

                    const auto span = nodes[boundary.statement.index].span;
                    if (span.length == 0) continue;
                    file.binding_diagnostics.push_back({ span, file.syntax.language(msg::unreachable), diagnostic_severity::warning });
                    file.binding_diagnostics.back().detail = binding_diagnostic::unreachable_code{boundary.statement};
                }
            }

            std::optional<block_id> lower_sequence(std::span<const node_id> statements, block_id start, block_id& previous) {
                const auto keep = owners.size();
                std::optional<block_id> tail = start;
                for (const auto statement : statements) {
                    // Keep dead source in disconnected blocks for diagnostics.
                    const auto current = tail ? *tail : new_block();
                    const auto& syntax = nodes[statement.index].value;
                    if (const auto* var = std::get_if<variable_declaration>(&syntax); var && var->requires_constant && !compile_time) continue;
                    if (const auto* block = std::get_if<block_statement>(&syntax); block && !block->expanded_loop) {
                        if (block->requires_constant && !compile_time) continue;
                        // Braces do not begin a new run of unreachable code.
                        tail = lower_sequence(block->statements, current, previous);
                        continue;
                    }
                    if (current != previous) graph.boundaries.push_back({ previous, current, statement, statements.back() });
                    tail = lower_statement(statement, current);
                    previous = current;
                }
                if (tail) tail = leave_scope(*tail, keep);
                owners.resize(keep);
                return tail;
            }

            // Each arm starts its own sequence, independent of its siblings.
            std::optional<block_id> lower_body(node_id body, block_id start, block_id previous) {
                return lower_sequence({ &body, 1 }, start, previous);
            }

            std::optional<block_id> lower_statement(node_id node, block_id start) {
                const auto& statement = nodes[node.index].value;
                if (const auto* block = std::get_if<block_statement>(&statement); block && block->expanded_loop)
                    return lower_expansion(node, *block, start);
                if (const auto* branch = std::get_if<if_statement>(&statement)) return lower_if(*branch, start);
                if (const auto* selection = std::get_if<match_statement>(&statement)) return lower_match(*selection, start);
                if (const auto* loop = std::get_if<while_statement>(&statement)) return lower_while(node, *loop, start);
                if (const auto* loop = std::get_if<do_while_statement>(&statement)) return lower_do_while(node, *loop, start);
                if (const auto* loop = std::get_if<for_statement>(&statement)) return lower_for(node, *loop, start);

                if (const auto* raised = std::get_if<throw_statement>(&statement)) {
                    expression_exits(start, raised->expression);
                    graph.blocks[start.index].terminator = throw_terminator{ raised->expression };
                    return std::nullopt;
                }
                if (const auto* attempt = std::get_if<try_expression>(&statement)) {
                    const auto join = new_block();
                    std::vector<catch_target> targets;
                    std::vector<block_id> entries;
                    for (const auto& handler : attempt->handlers) {
                        const auto entry = new_block();
                        entries.push_back(entry);
                        std::optional<node_id> saved;
                        if (handler.saved) saved = std::get<variable_declaration>(nodes[handler.saved->index].value).initializer;
                        handler.for_each_pattern([&](auto pattern) { targets.push_back({ pattern, entry, saved }); });
                    }
                    std::size_t next = 0;
                    for (std::size_t i = 0; i < entries.size(); ++i) {
                        const auto& handler = attempt->handlers[i];
                        auto entry = entries[i];
                        next += 1 + handler.alternatives.size();
                        if (handler.binding) graph.blocks[entry.index].operations.push_back(*handler.binding);
                        if (handler.guard) {
                            // Only a false guard retries the original exception.
                            // Throws from the guard and body use the enclosing list.
                            graph.blocks[entry.index].operations.push_back(*handler.saved);
                            const auto accepted = new_block();
                            const auto retry = new_block();
                            auto& block = graph.blocks[retry.index];
                            block.handlers.insert(block.handlers.begin(), targets.begin() + next, targets.end());
                            block.terminator = throw_terminator{ *handler.resume };
                            lower_condition(entry, *handler.guard, accepted, retry);
                            entry = accepted;
                        }
                        if (handler.catch_site.length)
                            graph.catch_entries.emplace(entry.index, control_flow_graph::catch_entry{graph.blocks[entry.index].operations.size(), handler.catch_site});
                        connect(lower_body(handler.body, entry, start), join);
                    }
                    handlers.insert(handlers.begin(), targets.begin(), targets.end());
                    const auto body = new_block();
                    connect(start, body);
                    connect(lower_body(attempt->body, body, start), join);
                    handlers.erase(handlers.begin(), handlers.begin() + targets.size());
                    return join;
                }

                if (const auto* jump = std::get_if<return_statement>(&statement)) {
                    if (!in_function) return start; // Invalid top-level return cannot end the file.
                    // Even a void operand must exit this path after its effects.
                    if (jump->expression) {
                        expression_exits(start, *jump->expression);
                        if (terminates(*jump->expression)) return lower_effect(*jump->expression, start);
                    }
                    graph.blocks[start.index].terminator = return_terminator{ node };
                    return std::nullopt;
                }

                if (std::holds_alternative<break_statement>(statement) || std::holds_alternative<continue_statement>(statement)) {
                    const auto target = file.loop_targets.find(node.index);
                    if (target == file.loop_targets.end()) return start; // Already diagnosed outside a loop.

                    const auto* exit = std::get_if<break_statement>(&statement);
                    if (exit && exit->expression) expression_exits(start, *exit->expression);
                    const auto found = loops.find(target->second.index);
                    if (found == loops.end()) {
                        // A nested block expression can exit an enclosing loop.
                        record_exit(start, node);
                        graph.blocks[start.index].loop_exit = node;
                        graph.blocks[start.index].terminator = unreachable_terminator{};
                        return std::nullopt;
                    }
                    const auto& loop = found->second;
                    if (exit && exit->expression) {
                        if (yields_result(loop))
                            graph.blocks[start.index].yielded = *exit->expression;
                        else graph.blocks[start.index].operations.push_back(*exit->expression);
                    }
                    const auto edge = leave_scope(start, loop.keep);
                    if (exit && exit->expression) graph.blocks[edge.index].loop_exit = node;
                    connect(edge, exit ? loop.on_break : loop.on_continue);
                    return std::nullopt;
                }

                if (const auto* expression = std::get_if<expression_statement>(&statement)) {
                    const auto id = expression->expression;
                    const auto& syntax = (id.index < nodes.size() ? nodes[id.index] : file.syntax.tree[id]).value;
                    if (const auto* query = std::get_if<unevaluated_expression>(&syntax); query && query->query != unevaluated_expression::nonthrowing) {
                        graph.queries.push_back({start, graph.blocks[start.index].operations.size(), expression->expression});
                        return start;
                    }
                    expression_exits(start, expression->expression);
                    if (std::ranges::binary_search(results, expression->expression.index)) {
                        graph.blocks[start.index].yielded = expression->expression;
                        if (const auto* value = file.expression_for(expression->expression); value && value->noreturn) {
                            graph.blocks[start.index].terminator = unreachable_terminator{};
                            return std::nullopt;
                        }
                        return start;
                    }
                    return lower_effect(expression->expression, start);
                }
                if (const auto* local = std::get_if<variable_declaration>(&statement)) {
                    if (local->ignored_binding) return local->ends_binding ? finish_binding(start) : start;
                    const auto id = file.symbol_for(node);
                    if (id && std::get<variable_symbol>(file.symbols[id->index].value).borrowed_from) return start;
                    const auto initializer = std::get<variable_declaration>(statement).initializer;
                    expression_exits(start, initializer);
                    // A bottom initializer executes its effects but never
                    // creates a binding that needs storage or destruction.
                    if (const auto* value = file.expression_for(initializer); value && value->noreturn)
                        return lower_effect(initializer, start);
                    graph.blocks[start.index].operations.push_back(node);
                    track_owner(node);
                    if (local->ends_binding) return finish_binding(start);
                }
                return start;
            }

            // Release only the saved source. The projected locals belong to
            // the surrounding scope and must survive the binding statement.
            block_id finish_binding(block_id start) {
                const auto source = std::ranges::find_if(owners, [&](node_id id) {
                    return std::get<variable_declaration>(nodes[id.index].value).binding_source;
                });
                if (source == owners.end()) return start;
                const auto cleanup = new_block();
                graph.blocks[cleanup.index].release_on_entry.push_back(*source);
                owners.erase(source);
                connect(start, cleanup);
                return cleanup;
            }

            bool terminates(node_id expression) const {
                const auto& syntax = expression.index < nodes.size() ? nodes[expression.index] : file.syntax.tree[expression];
                const auto* code = std::get_if<assembly_expression>(&syntax.value);
                const auto* bound = file.expression_for(expression);
                return (code && code->terminates) || (bound && bound->noreturn);
            }

            std::optional<block_id> lower_effect(node_id expression, block_id start) {
                graph.blocks[start.index].operations.push_back(expression);
                if (terminates(expression)) {
                    graph.blocks[start.index].terminator = unreachable_terminator{};
                    return std::nullopt;
                }
                return start;
            }

            block_id lower_if(const if_statement& branch, block_id start) {
                const auto then_body = new_block();
                const auto join = new_block();
                const auto else_body = branch.else_branch ? new_block() : join;
                lower_condition(start, branch.condition, then_body, else_body);

                connect(lower_body(branch.then_branch, then_body, start), join);
                if (branch.else_branch) {
                    connect(lower_body(*branch.else_branch, else_body, start), join);
                }
                return join;
            }

            block_id lower_match(const match_statement& selection, block_id start) {
                const auto keep = owners.size();
                if (selection.subject) {
                    const auto& saved = std::get<variable_declaration>(nodes[selection.subject->index].value);
                    if (!saved.requires_constant || compile_time) lower_statement(*selection.subject, start);
                }
                const auto join = new_block();
                auto next = start;
                bool matches_variants = false;
                for (const auto& arm : selection.arms) {
                    const auto body = new_block();
                    const auto success = arm.tests.empty() ? next : arm.guard ? new_block() : body;
                    const auto miss = new_block();
                    // All labels in a group share one guard. If it fails,
                    // skip the rest of the group and try the next arm.
                    for (const auto test : arm.tests) {
                        const auto* value = file.expression_for(test);
                        if (value && value->operation && value->operation->variant_test) matches_variants = true;
                        const auto failure = test.index == arm.tests.back().index ? miss : new_block();
                        lower_condition(next, test, success, failure);
                        next = failure;
                    }
                    const auto before_fields = owners.size();
                    for (auto binding : arm.bindings) lower_statement(binding, success);
                    if (arm.guard) {
                        const auto failed = owners.size() == before_fields ? miss : new_block();
                        lower_condition(success, *arm.guard, body, failed);
                        if (failed != miss) connect(leave_scope(failed, before_fields), miss);
                    } else if (success != body) connect(success, body);
                    const auto tail = lower_body(arm.body, body, start);
                    if (tail) connect(leave_scope(*tail, before_fields), join);
                    owners.resize(before_fields);
                    next = miss;
                }
                if (selection.fallback) {
                    connect(lower_body(*selection.fallback, next, start), join);
                } else if (selection.subject) {
                    const auto& subject = std::get<variable_declaration>(nodes[selection.subject->index].value);
                    const auto* input = file.expression_for(subject.initializer);
                    if (input && (input->type == type_symbol::boolean || is_enum_type(input->type) || matches_variants))
                        graph.blocks[next.index].terminator = unreachable_terminator{ true };
                    else connect(next, join);
                } else connect(next, join);
                const auto tail = leave_scope(join, keep);
                owners.resize(keep);
                return tail;
            }

            block_id lower_while(node_id node, const while_statement& loop, block_id start) {
                const auto test = new_block();
                const auto body = new_block();
                const auto exit = new_block();
                loops.emplace(node.index, loop_destinations{ exit, test, owners.size() });

                connect(start, test);
                lower_condition(test, loop.condition, body, exit);
                connect(lower_body(loop.body, body, test), test);
                return exit;
            }

            block_id lower_do_while(node_id node, const do_while_statement& loop, block_id start) {
                const auto body = new_block();
                const auto test = new_block();
                const auto exit = new_block();
                loops.emplace(node.index, loop_destinations{ exit, test, owners.size() });

                connect(start, body);
                connect(lower_body(loop.body, body, start), test);
                lower_condition(test, loop.condition, body, exit);
                return exit;
            }

            block_id lower_expansion(node_id node, const block_statement& loop, block_id start) {
                const auto exit = new_block();
                loops.emplace(node.index, loop_destinations{ exit, exit, owners.size() });
                auto entry = start;
                for (const auto iteration : loop.statements) {
                    const auto next = new_block();
                    loops.emplace(iteration.index, loop_destinations{ exit, next, owners.size() });
                    connect(lower_body(iteration, entry, entry), next);
                    entry = next;
                }
                connect(entry, exit);
                return exit;
            }

            block_id lower_for(node_id node, const for_statement& loop, block_id start) {
                // The initializer survives every iteration, including continue.
                const auto keep = owners.size();
                const auto& syntax = nodes[loop.initializer.index].value;
                std::optional<block_id> initializer;
                if (const auto* range = std::get_if<range_initializer>(&syntax)) {
                    initializer = lower_statement(range->counter, start);
                    if (initializer) initializer = lower_statement(range->limit, *initializer);
                } else if (const auto* variable = std::get_if<variable_declaration>(&syntax); variable && !variable->requires_constant) {
                    initializer = lower_statement(loop.initializer, start);
                } else {
                    initializer = lower_body(loop.initializer, start, start);
                }
                const auto test = new_block();
                const auto body = new_block();
                const auto update = new_block();
                const auto exit = new_block();
                // Both fallthrough and continue must check the last value
                // before incrementing, even when the bound is the type maximum.
                const auto resume = loop.last_iteration ? new_block() : update;
                loops.emplace(node.index, loop_destinations{ exit, resume, owners.size() });

                connect(initializer, test);
                lower_condition(test, loop.condition, body, exit);
                connect(lower_body(loop.body, body, test), resume);
                if (loop.last_iteration) lower_condition(resume, *loop.last_iteration, exit, update);
                expression_exits(update, loop.update);
                graph.blocks[update.index].operations.push_back(loop.update);
                if (const auto* value = file.expression_for(loop.update); value && value->noreturn)
                    graph.blocks[update.index].terminator = unreachable_terminator{};
                else connect(update, test);
                const auto tail = leave_scope(exit, keep);
                owners.resize(keep);
                return tail;
            }

            void lower_condition(block_id start, node_id expression, block_id if_true, block_id if_false) {
                // Long left-associative chains use the same explicit work list
                // strategy as name binding. Only the selected edge evaluates RHS.
                struct test {
                    block_id block;
                    node_id expression;
                    block_id if_true;
                    block_id if_false;
                };

                std::vector<test> pending{ { start, expression, if_true, if_false } };
                while (!pending.empty()) {
                    const auto [block, node, yes, no] = pending.back();
                    pending.pop_back();

                    const auto* bound = file.expression_for(node);
                    if (!bound || bound->type != type_symbol::boolean) {
                        // A failed condition must not make either branch look dead.
                        graph.blocks[block.index].terminator = conditional_jump{ node, yes, no };
                        continue;
                    }
                    if (const auto* value = std::get_if<bool>(&bound->constant)) {
                        graph.blocks[block.index].terminator = jump{ *value ? yes : no, node };
                        continue;
                    }

                    const auto& syntax = nodes[node.index].value;
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        pending.push_back({ block, group->expression, yes, no });
                        continue;
                    }
                    const auto* unary = std::get_if<unary_expression>(&syntax);
                    if (unary && unary->operation == token_kind::bang) {
                        pending.push_back({ block, unary->operand, no, yes });
                        continue;
                    }

                    const auto* binary = std::get_if<binary_expression>(&syntax);
                    if (binary && binary->operation == token_kind::double_ampersand) {
                        const auto right = new_block();
                        pending.push_back({ right, binary->right, yes, no });
                        pending.push_back({ block, binary->left, right, no });
                    } else if (binary && binary->operation == token_kind::double_pipe) {
                        const auto right = new_block();
                        pending.push_back({ right, binary->right, yes, no });
                        pending.push_back({ block, binary->left, yes, right });
                    } else {
                        expression_exits(block, node);
                        graph.blocks[block.index].terminator = conditional_jump{ node, yes, no };
                    }
                }
            }
        };
    } // namespace

    control_flow_graph lower_value(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id id) {
        const auto& syntax = id.index < nodes.size() ? nodes[id.index] : file.syntax.tree[id];
        const auto body = std::get<control_expression>(syntax.value).statement;
        return lowerer(file, nodes, id).lower({ &body, 1 });
    }

    void lower_constant_block(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id id) {
        const auto& block = std::get<block_statement>(nodes[id.index].value);
        file.control_flow.emplace(id.index, lowerer(file, nodes, id).lower(block.statements));
    }

    void lower_function(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id declaration) {
        const auto id = file.symbol_for(declaration);
        if (!id) return; // Syntax recovery did not produce a function symbol.

        const auto& function = std::get<function_declaration>(nodes[declaration.index].value);
        const auto body_id = *function.body();
        const auto& body = std::get<block_statement>(nodes[body_id.index].value);
        auto graph = lowerer(file, nodes, declaration).lower(body.statements);

        if (function.has_constant_parameters() && function.evaluation != evaluation_policy::immediate) {
            file.compile_time_flows.emplace(declaration.index, lowerer(file, nodes, declaration).lower(body.statements, true));
        }
        file.control_flow.emplace(declaration.index, std::move(graph));
    }

    void lower_main_return(compilation_context& context, symbol_id main) {
        auto& file = context.files[main.file_index];
        const auto& symbol = file.symbols[main.index];
        const auto& function = std::get<function_symbol>(symbol.value);
        auto& tree = file.syntax.tree;
        const auto& declaration = std::get<function_declaration>(tree[function.declaration].value);
        // The scheduler wraps the result only after the body returns.
        const auto result_type = declaration.asynchronous ? context.declarations.awaited_type(function.return_type) : function.return_type;
        if (result_type != type_symbol::integer || symbol.scalar || declaration.yielding) return;
        if (!declaration.body() || !declaration.patterns.empty() || declaration.has_constant_parameters() ||
            declaration.evaluation == evaluation_policy::immediate) return;
        auto& graph = file.control_flow.at(function.declaration.index);
        if (!graph.can_fall_through()) return;

        // Reuse ordinary return handling in every backend and in the interpreter.
        // The zero-width nodes point at the closing brace, outside user statements.
        const auto body = tree[*declaration.body()].span;
        const source_span end{ body.offset + (body.length ? body.length - 1 : 0), 0 };
        const node_id zero{ tree.nodes.size() };
        tree.nodes.push_back({ end, literal_expression{ std::uint64_t{ 0 } } });
        const node_id result{ tree.nodes.size() };
        tree.nodes.push_back({ end, return_statement{ zero } });
        file.expressions.resize(tree.nodes.size());
        file.expressions[zero.index] = bound_expression{ type_symbol::integer, value_category::prvalue, std::int32_t{ 0 } };

        graph.blocks[graph.fallthrough.index].terminator = return_terminator{ result };
        graph.fallthrough = block_id{ graph.blocks.size() };
        graph.blocks.emplace_back();
    }

    void lower_top_level(compilation_unit_result& file) {
        const auto& tree = file.syntax.tree;
        const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
        std::vector<node_id> statements;
        for (const auto member : unit.members) {
            const auto& value = tree[member].value;
            if (std::holds_alternative<namespace_directive>(value) || std::holds_alternative<scalar_declaration>(value) || std::holds_alternative<native_type_declaration>(value) ||
                std::holds_alternative<enum_declaration>(value)) continue;
            if (const auto* expr = std::get_if<expression_statement>(&value); expr && expr->requires_constant) continue;
            if (const auto* block = std::get_if<block_statement>(&value); block && (block->requires_constant || block->architecture_scope)) continue;
            if (const auto* var = std::get_if<variable_declaration>(&value); var && var->requires_constant) continue;
            if (!std::holds_alternative<function_declaration>(value)) {
                statements.push_back(member);
            }
        }
        if (statements.empty()) return;

        auto graph = lowerer(file, tree.nodes, tree.root).lower(statements);
        file.control_flow.emplace(tree.root.index, std::move(graph));
    }

    namespace {
        bool has_return(const control_flow_graph& graph, const syntax_tree& tree) {
            for (const auto& block : graph.blocks) {
                if (!block.reachable) continue;
                if (std::holds_alternative<return_terminator>(block.terminator)) return true;
                for (const auto& exit : block.expression_exits)
                    if (std::holds_alternative<return_statement>(tree[exit.statement].value)) return true;
                for (const auto node : block.operations) {
                    const auto* code = std::get_if<assembly_expression>(&tree[node].value);
                    if (code && returns_to_caller(*code)) return true;
                }
            }
            return false;
        }

        // Recognize direct wrappers by their body, never by their public name.
        bool stops_execution(const compilation_context& context, const compilation_unit_result& file, node_id node) {
            while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[node].value)) node = group->expression;
            const auto* call = std::get_if<call_expression>(&file.syntax.tree[node].value);
            if (!call) return false;
            if (call->instruction == instruction_kind::fastfail) return true;
            const auto id = file.symbol_for(node);
            if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) return false;
            const auto& fn = std::get<function_symbol>(context[*id].value);
            if (fn.noreturn || fn.inferred_noreturn) return true;
            if (context.function_syntax(*id).external()) return false;
            const auto* body = context.function_syntax(*id).body();
            if (!body) return false;
            const auto& tree = context.files[id->file_index].syntax.tree;
            const auto& statements = std::get<block_statement>(tree[*body].value).statements;
            if (statements.size() != 1) return false;
            const auto* expr = std::get_if<expression_statement>(&tree[statements.front()].value);
            if (!expr) return false;
            const auto* intrinsic = std::get_if<call_expression>(&tree[expr->expression].value);
            return intrinsic && intrinsic->instruction == instruction_kind::fastfail;
        }

        void check_statements(const compilation_context& context, compilation_unit_result& file, std::vector<const syntax_node*>& instructions) {
            const auto& tree = file.syntax.tree;
            const bool recovery = file.syntax.has_errors();
            for (const auto& syntax : tree.nodes) {
                if (std::holds_alternative<assembly_expression>(syntax.value)) instructions.push_back(&syntax);
                if (recovery) continue;
                const auto* statement = std::get_if<expression_statement>(&syntax.value);
                const auto* loop = std::get_if<for_statement>(&syntax.value);
                if (loop ? loop->discard_update : !statement || statement->discarded) continue;
                auto node = loop ? loop->update : statement->expression;
                for (;;) {
                    if (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) {
                        node = group->expression;
                        continue;
                    }
                    const auto* binary = std::get_if<binary_expression>(&tree[node].value);
                    if (!binary || binary->operation != token_kind::coalesce) break;
                    const auto* result = file.expression_for(node);
                    if (!result || result->type != type_symbol::void_type) break;
                    node = binary->right;
                }
                if (!std::holds_alternative<call_expression>(tree[node].value)) continue;
                const auto id = file.symbol_for(node);
                if (!id) continue;
                const auto* function = std::get_if<function_symbol>(&context[*id].value);
                if (!function || function->return_type == type_symbol::void_type) continue;
                const auto& declaration = context.function_syntax(*id);
                if (!declaration.contracts.nodiscard && !declaration.declared_pure && !declaration.resumable()) continue;
                file.binding_diagnostics.push_back({ tree[node].span, file.syntax.language(msg::ignored_result, context[*id].name), diagnostic_severity::warning });
                file.binding_diagnostics.back().detail = binding_diagnostic::ignored_result{loop ? loop->update : statement->expression};
            }
        }

        void resolve_conditions(const compilation_context& context, compilation_unit_result& file, node_id owner, evaluation_result& result) {
            const auto* original = function_body(file).flow_for(owner);
            if (!original) return;
            const function_body body(file, result);
            control_flow_graph* graph = nullptr;
            for (std::size_t i = 0; i < original->blocks.size(); ++i) {
                const auto& operations = original->blocks[i].operations;
                const auto stop = std::ranges::find_if(operations, [&](node_id op) { return stops_execution(context, file, op); });
                if (stop != operations.end()) {
                    if (!graph) graph = &result.flows.emplace(owner.index, *original).first->second;
                    graph->blocks[i].operations.resize(stop - operations.begin() + 1);
                    graph->blocks[i].terminator = unreachable_terminator{};
                    continue;
                }
                const auto* branch = std::get_if<conditional_jump>(&original->blocks[i].terminator);
                if (!branch) continue;
                const auto* expr = body.expression_for(branch->condition);
                const auto* known = expr ? std::get_if<bool>(&expr->constant) : nullptr;
                if (!known) continue;
                // Keep the original graph for subsequent incremental revisions.
                if (!graph) graph = &result.flows.emplace(owner.index, *original).first->second;
                graph->blocks[i].terminator = jump{ *known ? branch->if_true : branch->if_false, branch->condition };
            }
            if (!graph) return;
            for (auto& block : graph->blocks) {
                block.reachable = false;
                block.predecessors.clear();
            }
            analyze_reachability(*graph);
        }
    }

    static void check_returns(const compilation_context& context, compilation_unit_result& file) {
        resolve_conditions(context, file, file.syntax.tree.root, file.evaluated);
        // Closure bodies have their own graphs before they become unit members.
        for (const auto& [index, closure] : file.closures) {
            const auto& fn = std::get<function_symbol>(context[closure.function].value);
            if (fn.return_type == type_symbol::error || fn.return_type == type_symbol::void_type || !file.flow_for(fn.declaration)) continue;
            resolve_conditions(context, file, fn.declaration, file.evaluated);
            if (function_body(file).flow_for(fn.declaration)->can_fall_through()) {
                file.binding_diagnostics.push_back({ context.function_syntax(closure.function).name, file.syntax.language(msg::missing_result, context.declarations.spelling(fn.return_type)) });
                file.binding_diagnostics.back().detail = binding_diagnostic::missing_return{fn.declaration, fn.return_type};
            }
        }
        const auto& tree = file.syntax.tree;
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto* declaration = std::get_if<function_declaration>(&tree[node].value);
            if (!declaration || !declaration->body() || !file.flow_for(node)) continue;
            const auto id = *file.symbol_for(node);
            const auto& symbol = file.symbols[id.index];
            const auto* body = instruction_body(context, id);
            if (declaration->naked && (!declaration->unsafe_call || !body || !native_instructions(body->target))) {
                file.binding_diagnostics.push_back({ declaration->name, file.syntax.language(msg::native_naked) });
                file.binding_diagnostics.back().detail = binding_diagnostic::function_effect{binding_diagnostic::function_effect::naked, node};
            }
            if (body && native_instructions(body->target)) {
                const auto span = body->instructions.front().span;
                if (!native_instruction_signature(context, id))
                    file.binding_diagnostics.push_back({ span, file.syntax.language(msg::llvm_assembly_signature) });
                if (declaration->inlining == inline_policy::required) {
                    file.binding_diagnostics.push_back({ span, file.syntax.language(msg::forceinline_failed, symbol.name) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::function_effect{binding_diagnostic::function_effect::inlining, node};
                }
            }
            auto result = std::get<function_symbol>(symbol.value).return_type;
            if (declaration->resumable()) result = context.declarations.body_result(result);
            auto falls_through = [&](evaluation_result& evaluation) {
                resolve_conditions(context, file, node, evaluation);
                const auto& graph = *function_body(file, evaluation).flow_for(node);
                return graph.can_fall_through() || (declaration->contracts.noreturn && has_return(graph, tree));
            };
            bool missing = false;
            if (const auto it = file.instances.find(node.index); it != file.instances.end()) {
                for (auto& instance : it->second) missing |= falls_through(instance.evaluated);
            } else {
                missing = falls_through(file.evaluated);
            }
            if (declaration->contracts.noreturn && (missing || result != type_symbol::void_type)) {
                file.binding_diagnostics.push_back({ declaration->name, file.syntax.language(msg::contract_return, symbol.name) });
                file.binding_diagnostics.back().detail = binding_diagnostic::function_effect{binding_diagnostic::function_effect::no_return, node};
            } else if (missing && !declaration->dynamic_dispatch && result != type_symbol::void_type && result != type_symbol::error) {
                file.binding_diagnostics.push_back({ declaration->name, file.syntax.language(msg::missing_return, symbol.name) });
                if (!symbol.scalar && declaration->result_reference == borrow_kind::none && !declaration->resumable())
                    file.binding_diagnostics.back().detail = binding_diagnostic::missing_return{node, result};
            }
        }
    }

    void finish_control_flow(compilation_context& context, const analysis_functions& functions, std::size_t worker_count) {
        finish_control_flow(context, functions, worker_count, {});
    }

    void finish_control_flow(compilation_context& context, const analysis_functions& functions, std::size_t worker_count, std::optional<std::size_t> changed) {
        // Only an absence of normal exits proves noreturn. Propagate it
        // through call statements without assuming that recursion diverges.
        std::vector<symbol_id> pending;
        std::vector<std::unordered_map<std::size_t, std::vector<symbol_id>>> callers(context.files.size());
        for (const auto id : functions.flows) {
            if (changed && id.file_index != *changed) continue;
            auto& file = context.files[id.file_index];
            auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
            fn.inferred_noreturn = false;
            const auto* graph = file.flow_for(fn.declaration);
            if (context.function_syntax(id).resumable() || fn.frame || context.function_syntax(id).has_constant_parameters() || file.syntax.has_errors()) continue;
            pending.push_back(id);
            for (const auto& block : graph->blocks) {
                for (auto op : block.operations) {
                    while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[op].value)) op = group->expression;
                    if (!std::holds_alternative<call_expression>(file.syntax.tree[op].value)) continue;
                    if (const auto target = file.symbol_for(op); target && (!changed || target->file_index == *changed))
                        callers[target->file_index][target->index].push_back(id);
                }
            }
        }
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            auto& file = context.files[id.file_index];
            auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
            if (fn.inferred_noreturn || fn.noreturn) continue;
            resolve_conditions(context, file, fn.declaration, file.evaluated);
            const auto& graph = *function_body(file).flow_for(fn.declaration);
            if (context.function_syntax(id).external() || graph.can_fall_through() || has_return(graph, file.syntax.tree)) continue;
            fn.inferred_noreturn = true;
            for (auto caller : callers[id.file_index][id.index]) pending.push_back(caller);
        }
        std::unordered_set<const assembly_expression*> unsafe_bodies;
        for (const auto id : functions.unsafe_functions) {
            if (changed && id.file_index != *changed) continue;
            if (const auto* code = instruction_body(context, id)) unsafe_bodies.insert(code);
        }
        // Noreturn inference has settled. Refinement only writes the
        // evaluated graphs and diagnostics of the file being visited.
        const file_condition_checks file_conditions(context);
        auto finish = [&](std::size_t file_index) {
            auto& file = context.files[file_index];
            // Keep instruction diagnostics after return diagnostics, including
            // in recovery where unresolved conditions rule out flow checks.
            std::vector<const syntax_node*> instructions;
            check_statements(context, file, instructions);
            if (!file.syntax.has_errors()) check_returns(context, file);
            file_conditions(context, file);
            for (const auto* node : instructions) check_instruction(file, *node, unsafe_bodies);
        };
        if (changed) finish(*changed);
        else for_each_file(context, worker_count, finish);
    }
} // namespace mamba::detail
