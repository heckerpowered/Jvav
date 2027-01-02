#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // Parameters are numbered in binding order, including the receiver.
    // Element counts are usable for memory checks only after proving both
    // the byte product and the alignment on every normal exit.
    struct allocation_summary {
        bool fresh = false;
        // A nonzero request can fail. Only the non-null path owns storage.
        bool requires_nonnull = false;
        bool single_request = false;
        std::optional<std::size_t> alias;
        std::optional<std::size_t> elements;
        std::optional<std::size_t> bytes;
        std::optional<std::uint64_t> fixed_elements;
        std::optional<std::pair<std::size_t, std::size_t>> release;
    };

    std::optional<symbol_id> fallible_heap_allocator(const compilation_context& context);
    void bind_allocation_roots(compilation_context& context, const std::function<std::string_view(std::size_t)>& source);
    void infer_allocations(compilation_context& context, std::span<const symbol_id> candidates);
    const allocation_summary& allocation_for(const compilation_context& context, symbol_id id);
    allocation_summary allocation_at_call(const compilation_context& context, symbol_id id, const std::function<std::optional<std::uint64_t>(std::size_t)>& known);

    // Field indices in declaration order. Consumers that need a particular
    // physical layout must also check offsets in the target representation.
    bool uses_trivial_storage(const compilation_context& context, type_symbol type);

    enum class storage_primitive { none, allocate, try_allocate, deallocate, construct_at, destroy_at, relocate, aligned };
    storage_primitive storage_primitive_for(const compilation_context& context, symbol_id id);
    bool uses_default_heap(const compilation_context& context);
    bool uses_native_heap(const compilation_context& context);
    bool uses_default_storage(const compilation_context& context, type_symbol pool, type_symbol element);
    std::vector<std::string> describe_allocations(const compilation_context& context, symbol_id id);
}
