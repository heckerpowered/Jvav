#pragma once

#include "resolver.h"

namespace jvav::helicopter {
    // Resolve each source once, even if a branch moves between visits.
    // Named packages in the same repository have independent pins.
    class git_packages {
        fs::path cache;
        const request& options;
        const locked_dependencies& lock;
        std::map<git_source, git_checkout> resolved;

        git_checkout fetch(const git_source& source, const git_checkout* pin);
    public:
        git_packages(const fs::path& root, const request& options, const locked_dependencies& lock)
            : cache(root / ".lakers" / "git"), options(options), lock(lock) {}
        fs::path directory(const git_checkout& checkout) const;
        std::optional<git_checkout> restore(const git_source& source, bool nested);
    };
}
