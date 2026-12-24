#pragma once

#include <code_analysis/binding/types.h>

namespace mamba {
    // LLVM requires immediate orderings. Use the same legal combinations for
    // constant diagnostics and for dispatch when the order is a runtime value.
    constexpr bool valid_atomic_order(instruction_kind op, fence_order order, fence_order failure = fence_order::relaxed) {
        using enum fence_order;
        if (order < relaxed || order > sequentially_consistent) return false;
        if (op == instruction_kind::atomic_load) return order != release && order != acquire_release;
        if (op == instruction_kind::atomic_store) return order != acquire && order != acquire_release;
        if (op != instruction_kind::atomic_compare_exchange) return true;
        if (failure == relaxed) return true;
        if (failure == acquire) return order == acquire || order == acquire_release || order == sequentially_consistent;
        return failure == sequentially_consistent && order == sequentially_consistent;
    }
}
