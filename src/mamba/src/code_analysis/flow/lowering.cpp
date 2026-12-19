#include <code_analysis/flow/lowering.h>
#include <messages.h>

#include <utility>

namespace mamba::detail {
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
        };

        // Warn where source order crosses from reachable to unreachable code.
        // For the first statement of a branch, compare with the enclosing test.
        struct statement_boundary {
            block_id previous;
            block_id current;
            node_id statement;
        };

        class lowerer {
        public:
            lowerer(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id owner) :
                file(file), nodes(nodes), in_function(std::holds_alternative<function_declaration>(nodes[owner.index].value)) {}

            control_flow_graph lower(std::span<const node_id> statements) {
                graph.entry = new_block();
                auto previous = graph.entry;
                const auto tail = lower_sequence(statements, graph.entry, previous);
                graph.fallthrough = new_block();
                connect(tail, graph.fallthrough);

                analyze_reachability(graph);
                report_unreachable_statements();
                return std::move(graph);
            }

        private:
            compilation_unit_result& file;
            std::span<const syntax_node> nodes;
            bool in_function;
            control_flow_graph graph{};
            std::unordered_map<std::size_t, loop_destinations> loops;
            std::vector<statement_boundary> boundaries;

            block_id new_block() {
                const block_id id{ graph.blocks.size() };
                graph.blocks.emplace_back();
                return id;
            }

            // A return, break or continue already terminated its block.
            void connect(std::optional<block_id> tail, block_id target) {
                if (tail) graph.blocks[tail->index].terminator = jump{ target };
            }

            void report_unreachable_statements() {
                for (const auto& boundary : boundaries) {
                    if (!graph.blocks[boundary.previous.index].reachable) continue;
                    if (graph.blocks[boundary.current.index].reachable) continue;

                    const auto span = nodes[boundary.statement.index].span;
                    if (span.length == 0) continue;
                    file.binding_diagnostics.push_back({ span, file.syntax.language(msg::unreachable), diagnostic_severity::warning });
                }
            }

            std::optional<block_id> lower_sequence(std::span<const node_id> statements, block_id start, block_id& previous) {
                std::optional<block_id> tail = start;
                for (const auto statement : statements) {
                    // Keep dead source in disconnected blocks for diagnostics.
                    const auto current = tail ? *tail : new_block();
                    const auto& syntax = nodes[statement.index].value;
                    if (const auto* block = std::get_if<block_statement>(&syntax)) {
                        // Braces do not begin a new run of unreachable code.
                        tail = lower_sequence(block->statements, current, previous);
                        continue;
                    }
                    if (current != previous) boundaries.push_back({ previous, current, statement });
                    tail = lower_statement(statement, current);
                    previous = current;
                }
                return tail;
            }

            // Each arm starts its own sequence, independent of its siblings.
            std::optional<block_id> lower_body(node_id body, block_id start, block_id previous) {
                return lower_sequence({ &body, 1 }, start, previous);
            }

            std::optional<block_id> lower_statement(node_id node, block_id start) {
                const auto& statement = nodes[node.index].value;
                if (const auto* branch = std::get_if<if_statement>(&statement)) return lower_if(*branch, start);
                if (const auto* loop = std::get_if<while_statement>(&statement)) return lower_while(node, *loop, start);
                if (const auto* loop = std::get_if<do_while_statement>(&statement)) return lower_do_while(node, *loop, start);
                if (const auto* loop = std::get_if<for_statement>(&statement)) return lower_for(node, *loop, start);

                if (std::holds_alternative<return_statement>(statement)) {
                    if (!in_function) return start; // Invalid top-level return cannot end the file.
                    graph.blocks[start.index].terminator = return_terminator{ node };
                    return std::nullopt;
                }

                if (std::holds_alternative<break_statement>(statement) || std::holds_alternative<continue_statement>(statement)) {
                    const auto target = file.loop_targets.find(node.index);
                    if (target == file.loop_targets.end()) return start; // Already diagnosed outside a loop.

                    const auto& loop = loops.at(target->second.index);
                    const bool exits = std::holds_alternative<break_statement>(statement);
                    connect(start, exits ? loop.on_break : loop.on_continue);
                    return std::nullopt;
                }

                if (const auto* expression = std::get_if<expression_statement>(&statement)) {
                    graph.blocks[start.index].operations.push_back(expression->expression);
                } else if (std::holds_alternative<variable_declaration>(statement)) {
                    graph.blocks[start.index].operations.push_back(node);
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

            block_id lower_while(node_id node, const while_statement& loop, block_id start) {
                const auto test = new_block();
                const auto body = new_block();
                const auto exit = new_block();
                loops.emplace(node.index, loop_destinations{ exit, test });

                connect(start, test);
                lower_condition(test, loop.condition, body, exit);
                connect(lower_body(loop.body, body, start), test);
                return exit;
            }

            block_id lower_do_while(node_id node, const do_while_statement& loop, block_id start) {
                const auto body = new_block();
                const auto test = new_block();
                const auto exit = new_block();
                loops.emplace(node.index, loop_destinations{ exit, test });

                connect(start, body);
                connect(lower_body(loop.body, body, start), test);
                lower_condition(test, loop.condition, body, exit);
                return exit;
            }

            block_id lower_for(node_id node, const for_statement& loop, block_id start) {
                const auto initializer = lower_body(loop.initializer, start, start);
                const auto test = new_block();
                const auto body = new_block();
                const auto update = new_block();
                const auto exit = new_block();
                loops.emplace(node.index, loop_destinations{ exit, update });

                connect(initializer, test);
                lower_condition(test, loop.condition, body, exit);
                connect(lower_body(loop.body, body, start), update);
                graph.blocks[update.index].operations.push_back(loop.update);
                connect(update, test);
                return exit;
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
                        connect(block, *value ? yes : no);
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
                        graph.blocks[block.index].terminator = conditional_jump{ node, yes, no };
                    }
                }
            }
        };
    } // namespace

    void lower_function(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id declaration) {
        const auto id = file.symbol_for(declaration);
        if (!id) return; // Syntax recovery did not produce a function symbol.

        const auto& function = std::get<function_declaration>(nodes[declaration.index].value);
        const auto body_id = std::get<node_id>(function.implementation);
        const auto& body = std::get<block_statement>(nodes[body_id.index].value);
        auto graph = lowerer(file, nodes, declaration).lower(body.statements);

        const auto& symbol = file.symbols[id->index];
        const auto result = std::get<function_symbol>(symbol.value).return_type;
        if (result != type_symbol::void_type && result != type_symbol::error && graph.can_fall_through()) {
            file.binding_diagnostics.push_back({ function.name, file.syntax.language(msg::missing_return, symbol.name) });
        }
        file.control_flow.emplace(declaration.index, std::move(graph));
    }

    void lower_top_level(compilation_unit_result& file) {
        const auto& tree = file.syntax.tree;
        const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
        std::vector<node_id> statements;
        for (const auto member : unit.members) {
            const auto& value = tree[member].value;
            if (std::holds_alternative<namespace_directive>(value) || std::holds_alternative<enum_declaration>(value)) continue;
            if (!std::holds_alternative<function_declaration>(value)) {
                statements.push_back(member);
            }
        }
        if (statements.empty()) return;

        auto graph = lowerer(file, tree.nodes, tree.root).lower(statements);
        file.control_flow.emplace(tree.root.index, std::move(graph));
    }
} // namespace mamba::detail
