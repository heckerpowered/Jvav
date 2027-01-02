#pragma once

#include <code_analysis/binding/semantics.h>

namespace mamba::detail {
    enum class effect_kind { read_global, write_global, call, super_call, override_target, indirect_call, fence, memory, storage, trap, borrow, handle_borrow, allocation, instruction };

    struct effect_site {
        symbol_id function;
        std::optional<symbol_id> target;
        source_span span;
        effect_kind kind;
    };

    // Each file records its own sites while lowering. Cross-file targets are
    // symbol IDs because the defining file may still be growing its symbol table.
    struct file_effects {
        std::vector<symbol_id> contracts;
        std::vector<effect_site> sites;
        std::vector<std::pair<symbol_id, node_id>> transfers;
        std::vector<std::pair<symbol_id, node_id>> releases;
        std::vector<symbol_id> noalloc;
        std::vector<symbol_id> isolated;
        std::vector<member_range> constant_time;

        void collect(const compilation_context& context, const compilation_unit_result& file, std::span<const syntax_node> nodes, member_range member);
    };

    void check_purity(compilation_context& context, std::span<const file_effects> files, std::span<const symbol_id> flows, std::size_t worker_count);
    void check_constant_time(compilation_context& context, std::span<const file_effects> files);
} // namespace mamba::detail
