#pragma once

#include <code_analysis/binding/purity.h>

namespace mamba::detail {
    // Each range belongs to the immediately enclosing expression. Nested
    // lambdas receive their own expected result when their parent is bound.
    struct lambda_range {
        std::size_t first;
        node_id expression;
        std::optional<node_id> destination;
        std::size_t argument = 0;
    };

    std::vector<lambda_range> lambda_ranges(const compilation_unit_result& file, std::span<const syntax_node> nodes, std::size_t first, node_id last);
    type_symbol expected_lambda_type(const file_semantics& owner, std::span<const syntax_node> nodes, const lambda_range& range, type_symbol result);
    function_signature bind_lambda_parameters(file_semantics& owner, node_id node, std::optional<function_signature> expected);
    void publish_closures(compilation_context& context, std::span<file_effects> effects);
}
