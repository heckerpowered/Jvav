#pragma once

#include <code_analysis/binding/symbols.h>
#include <messages.h>

#include <algorithm>
#include <iterator>
#include <string_view>

namespace mamba::detail {
    struct resource_state {
        std::string_view name, prerequisite, code, guard;
        message_id<0> unavailable, pending, change;
    };

    inline constexpr resource_state resource_states[] = {
#include <resource_states.inc>
    };

    constexpr std::size_t resource_index(std::string_view name) {
        return std::ranges::find(resource_states, name, &resource_state::name) - std::begin(resource_states);
    }

    // Prerequisites must precede their users so checking a chain always terminates.
    static_assert([] {
        for (std::size_t i = 0; i < std::size(resource_states); ++i) {
            const auto& state = resource_states[i];
            if (state.name.empty() || resource_index(state.name) != i) return false;
            if (!state.prerequisite.empty() && resource_index(state.prerequisite) >= i) return false;
        }
        return true;
    }());
}
