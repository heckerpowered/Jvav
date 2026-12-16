#pragma once

#include <mamba/code_analysis/compilation.h>

namespace mamba::detail {
    // A completed member occupies consecutive postorder nodes, ending at root.
    struct member_range {
        std::size_t first;
        node_id root;
    };

    struct file_semantics {
        const compilation_context& context;
        compilation_unit_result& file;
        std::string_view source;

        // Limit retained concatenations to one extra copy of the input.
        // Repeated uses of a let can otherwise double the length at each step.
        std::size_t remaining_concat_bytes = source.size();

        void bind(std::span<const syntax_node> nodes, member_range member);
    };
} // namespace mamba::detail
