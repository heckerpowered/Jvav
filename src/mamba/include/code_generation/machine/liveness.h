#pragma once

#include <code_analysis/compilation.h>

namespace mamba::machine {
    struct block_liveness {
        std::set<std::size_t> incoming, outgoing;
    };

    struct function_access {
        std::vector<block_liveness> blocks;
        // An address must name the same storage in every basic block.
        std::set<std::size_t> addressed;
    };

    // Each set contains file-local symbol indices, before register assignment.
    function_access live_variables(const compilation_context& context, const function_body& file, const control_flow_graph& graph);
}
