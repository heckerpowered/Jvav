#pragma once

#include <code_analysis/standard_library.h>

#include <bit>
#include <map>
#include <string_view>

namespace jvav {
    constexpr unsigned all_targets = (1u << mamba::source_target_count) - 1;
    // A separate index bit for the editor's combined provider set. It is
    // never offered as a compilation target.
    constexpr unsigned editor_providers = all_targets + 1;

    inline unsigned library_targets(const mamba::library_source& file) {
        unsigned mask = 0;
        for (unsigned i = 0; i < mamba::source_target_count; ++i)
            if (mamba::library_source_enabled(file, static_cast<mamba::source_target>(i))) mask |= 1u << i;
        return mask;
    }

    // Index every platform namespace. Within a namespace keep a coherent
    // set of implementations so mutually exclusive providers never collide.
    class source_variants {
        struct variants {
            unsigned common = all_targets;
            unsigned available = 0;
        };
        unsigned allowed;
        std::map<std::string_view, variants> providers;
    public:
        explicit source_variants(unsigned targets) : allowed(targets) {}

        void offer(std::string_view name, unsigned targets) {
            if (targets == allowed) return;
            auto& options = providers[name];
            options.common &= targets;
            options.available |= targets;
        }

        bool includes(std::string_view name, unsigned targets) const {
            if (targets == allowed) return true;
            const auto& options = providers.at(name);
            // Where no implementation covers every provider, use the
            // library index order as a stable tie-breaker across hosts.
            return options.common || (targets & (1u << std::countr_zero(options.available)));
        }
    };
} // namespace jvav
