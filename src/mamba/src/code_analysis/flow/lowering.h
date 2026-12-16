#pragma once

#include <mamba/code_analysis/compilation.h>

namespace mamba::detail {
    // The parser still owns nodes when a function is ready for lowering.
    void lower_function(compilation_unit_result& file, std::span<const syntax_node> nodes, node_id declaration);
    void lower_top_level(compilation_unit_result& file);
} // namespace mamba::detail
