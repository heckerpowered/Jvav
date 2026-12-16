#pragma once

#include <mamba/code_analysis/parser/syntax_tree.h>

namespace mamba {
    // Block indices are local to one graph. Node IDs refer to its source file.
    struct block_id {
        std::size_t index;

        bool operator==(const block_id&) const = default;
    };

    struct end_of_body {};

    struct jump {
        block_id target;
    };

    struct conditional_jump {
        node_id condition;
        block_id if_true;
        block_id if_false;
    };

    struct return_terminator {
        node_id statement;
    };

    using block_terminator = std::variant<end_of_body, jump, conditional_jump, return_terminator>;

    struct basic_block {
        // Variable declarations and expressions in execution order. A branch
        // evaluates its condition after these operations, a return its value.
        std::vector<node_id> operations;
        block_terminator terminator;

        // Includes edges from unreachable blocks. Use reachable for execution
        // from the entry, even when a disconnected loop has predecessors.
        std::vector<block_id> predecessors;
        bool reachable = false;

        // Direct successors only, true edge first for a conditional jump.
        void for_each_successor(auto visit) const {
            if (const auto* edge = std::get_if<jump>(&terminator)) {
                visit(edge->target);
            } else if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
                visit(branch->if_true);
                visit(branch->if_false);
            }
        }
    };

    struct control_flow_graph {
        std::vector<basic_block> blocks;
        block_id entry;
        block_id fallthrough;

        // Explicit returns terminate their own blocks. Only normal completion
        // reaches the end of the body, including an implicit void return.
        [[nodiscard]] bool can_fall_through() const {
            return blocks.at(fallthrough.index).reachable;
        }
    };
} // namespace mamba
