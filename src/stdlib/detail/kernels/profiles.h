#pragma once

#include <llvm/TargetParser/Triple.h>

#include <string_view>

namespace jvav::kernels {
    // The catalog is built for one representative triple per compatible ABI.
    // The reader must use the same partition as the writer.
    struct profile {
        std::string_view name;
        const char* representative;
        bool (*accepts)(const llvm::Triple&);
    };

    inline constexpr profile profiles[] = {
        {"x86_64", "x86_64-unknown-linux", [](const llvm::Triple& t) { return t.getArch() == llvm::Triple::x86_64; }},
        {"arm_macos", "aarch64-apple-macosx", [](const llvm::Triple& t) { return t.isAArch64() && t.isMacOSX(); }},
        {"arm_apple", "aarch64-apple-ios", [](const llvm::Triple& t) { return t.isAArch64() && t.isOSDarwin() && !t.isMacOSX(); }},
        {"arm_linux", "aarch64-unknown-linux", [](const llvm::Triple& t) { return t.isAArch64() && t.isOSLinux(); }},
        {"arm_windows", "aarch64-pc-windows", [](const llvm::Triple& t) { return t.isAArch64() && t.isOSWindows(); }},
    };

    inline std::string_view profile_for(const llvm::Triple& target) {
        for (const auto& item : profiles)
            if (item.accepts(target)) return item.name;
        return {};
    }
}
