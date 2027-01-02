#pragma once

#include <llvm/TargetParser/Triple.h>
#include <cstdint>
#include <string_view>

namespace jvav::host {
    // A nonzero provider occupies the high word of a tagged 64-bit cause.
    // Its ordinal is also passed to the runtime's system message formatter.
    struct status_provider {
        std::string_view role;
        unsigned ordinal;
        const char* domain;

        constexpr std::uint32_t marker() const { return 0x4a560000U | ordinal; }
    };

    inline constexpr status_provider posix_fault{"mapping", 6, "SIGBUS"};
    inline constexpr status_provider segmentation_fault{"mapping", 7, "SIGSEGV"};
    inline constexpr status_provider windows_fault{"mapping", 5, "NTSTATUS"};
    inline constexpr status_provider illegal_instruction{"mapping", 8, "SIGILL"};
    inline constexpr status_provider trace_trap{"mapping", 9, "SIGTRAP"};
    inline constexpr status_provider arithmetic_fault{"mapping", 10, "SIGFPE"};
    inline constexpr status_provider bad_system_call{"mapping", 11, "SIGSYS"};

    struct status_profile {
        const char* system;
        status_provider providers[8];
    };

    inline const status_profile& status_abi(const llvm::Triple& target) {
        static constexpr status_profile darwin{"POSIX", {{"network", 1, "getaddrinfo"}, {"device", 3, "OSStatus"}, posix_fault, segmentation_fault, illegal_instruction, trace_trap, arithmetic_fault, {}}};
        static constexpr status_profile posix{"POSIX", {{"network", 1, "getaddrinfo"}, {"device", 2, "ALSA"}, posix_fault, segmentation_fault, illegal_instruction, trace_trap, arithmetic_fault, bad_system_call}};
        static constexpr status_profile windows{"Win32", {{"network", 4, "Npcap"}, windows_fault, {}, {}}};
        return target.isOSWindows() ? windows : target.isMacOSX() ? darwin : posix;
    }

    inline std::uint64_t fault_tag(const llvm::Triple& target) {
        const auto& fault = target.isOSWindows() ? windows_fault : posix_fault;
        return std::uint64_t{fault.marker()} << 32;
    }
}
