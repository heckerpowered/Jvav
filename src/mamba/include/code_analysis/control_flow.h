#pragma once

#include <code_analysis/parser/syntax_tree.h>
#include <unordered_map>

namespace mamba {
    // Block indices are local to one graph. Node IDs refer to its source file.
    struct block_id {
        std::size_t index;

        bool operator==(const block_id&) const = default;
    };

    struct end_of_body {};
    struct unreachable_terminator {
        // A foreign caller can pass an undeclared enum ordinal to a match.
        bool trap = false;
    };

    struct jump {
        block_id target;
        // A folded test has only one successor. Retain its source for
        // diagnostics without scheduling it for evaluation a second time.
        std::optional<node_id> folded_condition{};
    };

    struct conditional_jump {
        node_id condition;
        block_id if_true;
        block_id if_false;
    };

    struct return_terminator {
        node_id statement;
    };

    struct throw_terminator { node_id expression; };
    using block_terminator = std::variant<end_of_body, jump, conditional_jump, return_terminator, throw_terminator, unreachable_terminator>;

    struct catch_target {
        std::optional<node_id> pattern;
        block_id target;
        std::optional<node_id> saved{};
    };

    // A transfer inside an expression leaves before its enclosing operation
    // completes. An absent target refers to an enclosing graph or a return.
    struct expression_exit {
        node_id statement;
        std::optional<block_id> target{};
        std::optional<node_id> yielded{};
        std::vector<node_id> releases{};
    };

    struct basic_block {
        // Variable declarations and expressions in execution order. A branch
        // evaluates its condition after these operations, a return its value.
        std::vector<node_id> operations;
        block_terminator terminator;

        // Includes edges from unreachable blocks. Use reachable for execution
        // from the entry, even when a disconnected loop has predecessors.
        std::vector<block_id> predecessors;
        bool reachable = false;
        // Innermost handlers first. Handler bodies inherit only outer handlers.
        std::vector<catch_target> handlers{};
        // Class declarations whose scopes were exited on the incoming edge.
        // A handler may be reached before some of these slots are initialized.
        std::vector<node_id> release_on_entry{};
        // Evaluate a block tail or a break payload before leaving its scope.
        std::optional<node_id> yielded{};
        std::optional<node_id> loop_exit{};

        std::vector<expression_exit> expression_exits{};

        void for_each_result(auto visit) const {
            if (yielded) visit(*yielded);
            for (const auto& exit : expression_exits) if (exit.yielded) visit(*exit.yielded);
        }

        // Value-sensitive analyses already propagate nested exits at the
        // transfer site. Do not send the state after the expression there.
        void for_each_branch(auto visit) const {
            for (const auto& handler : handlers) visit(handler.target);
            if (const auto* edge = std::get_if<jump>(&terminator)) {
                visit(edge->target);
            } else if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
                visit(branch->if_true);
                visit(branch->if_false);
            }
        }

        void for_each_successor(auto visit) const {
            for_each_branch(visit);
            for (const auto& exit : expression_exits) if (exit.target) visit(*exit.target);
        }
    };

    struct control_flow_graph {
        std::vector<basic_block> blocks;
        block_id entry;
        block_id fallthrough;

        // The first statement of an arm follows its enclosing test. Keep
        // source order for reachability checks after integer propagation.
        struct statement_boundary {
            block_id previous;
            block_id current;
            node_id statement;
            node_id last;
        };
        std::vector<statement_boundary> boundaries;
        struct loop_destination {
            node_id owner;
            block_id exit;
            block_id resume;
            bool yields = false;
        };
        std::vector<loop_destination> loops{};
        bool has_empty_exit = false;

        // A diagnostic query observes the state before an operation, including
        // the position just before the terminator. It is never executable.
        struct query_point {
            block_id block;
            std::size_t position;
            node_id expression;
        };
        std::vector<query_point> queries{};

        // A catch starts after binding the exception and accepting the guard.
        // Even an empty handler has an entry before its terminator.
        struct catch_entry {
            std::size_t position;
            source_span site;
        };
        std::unordered_map<std::size_t, catch_entry> catch_entries{};

        const expression_exit* transfer(node_id statement) const {
            for (const auto& block : blocks)
                for (const auto& exit : block.expression_exits)
                    if (exit.target && exit.statement.index == statement.index) return &exit;
            return nullptr;
        }

        // Explicit returns terminate their own blocks. Only normal completion
        // reaches the end of the body, including an implicit void return.
        [[nodiscard]] bool can_fall_through() const {
            return blocks.at(fallthrough.index).reachable;
        }
    };
} // namespace mamba
