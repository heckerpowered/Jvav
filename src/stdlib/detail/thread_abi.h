#pragma once

#include <llvm/ADT/StringRef.h>
#include <llvm/TargetParser/Triple.h>

namespace jvav::host {
    // Both calls return a zero status on success. A null options argument
    // requests a joinable worker. The handle is published through an out
    // parameter and consumed by value when joining.
    struct join_protocol {
        bool (*supported)(const llvm::Triple&);
        unsigned handle_bits;
        unsigned launch_arity, handle_out, options, callback, context;
        llvm::StringLiteral join;
        unsigned join_arity, handle_in;
    };

    inline constexpr join_protocol posix_join{
        [](const llvm::Triple& target) { return target.isMacOSX() || target.isOSLinux(); },
        64, 4, 0, 1, 2, 3, "pthread_join", 2, 0
    };

    // Even an erased callback may re-enter the allocator. Only a verified
    // join protocol additionally permits shortening shared object lifetimes.
    struct worker_api {
        llvm::StringLiteral launch;
        const join_protocol* protocol = nullptr;
    };
    inline constexpr worker_api workers[] = {
        {"pthread_create", &posix_join},
        {"pthread_create_suspended_np"},
        {"CreateThread"},
        {"_beginthreadex"},
        {"thrd_create"},
    };

    inline const worker_api* worker_for(llvm::StringRef symbol) {
        for (const auto& worker : workers)
            if (worker.launch == symbol) return &worker;
        return nullptr;
    }
}
