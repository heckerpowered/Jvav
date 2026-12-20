#pragma once

#include <code_analysis/binding/purity.h>

namespace mamba::detail {
    // A lambda or overloaded function address can depend on its destination.
    // Nested lambda bodies receive their own context when the parent is bound.
    struct callable_range {
        std::size_t first;
        node_id expression;
        std::optional<node_id> destination;
        std::size_t argument = 0;
    };

    std::vector<callable_range> callable_ranges(const file_semantics& owner, std::span<const syntax_node> nodes, std::size_t first, node_id last);
    type_symbol expected_callable_type(const file_semantics& owner, std::span<const syntax_node> nodes, const callable_range& range, type_symbol result);
    function_signature bind_lambda_parameters(file_semantics& owner, node_id node, std::optional<function_signature> expected);
    void publish_closures(compilation_context& context, std::span<file_effects> effects);
}
