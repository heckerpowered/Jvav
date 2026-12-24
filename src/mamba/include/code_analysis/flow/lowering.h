#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // The parser still owns nodes when a function is ready for lowering.
    std::vector<std::size_t> block_results(std::span<const syntax_node> nodes, node_id statement);
    control_flow_graph lower_value(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id id);
    void lower_constant_block(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id id);
    void lower_function(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id declaration);
    void lower_top_level(compilation_unit_result& file);

    // Once parsing is complete, the file owns its syntax storage and can
    // append the implicit return without invalidating a parser callback.
    void lower_main_return(compilation_unit_result& file, symbol_id main);

    struct analysis_functions;

    // A constant call can remove the only path to the end of a non-void function.
    void finish_control_flow(compilation_context& context, const analysis_functions& functions, std::size_t worker_count);
} // namespace mamba::detail
