#pragma once

#include <string>
#include <string_view>

namespace mamba {
    // Project descriptions are evaluated even when no LLVM back end is loaded.
    struct project_target {
        std::string_view arch, os;

        std::string name() const {
            return std::string(arch) + "_" + std::string(os);
        }
    };

    inline constexpr project_target host_project_target{
#if defined(__aarch64__) || defined(_M_ARM64)
        "aarch64",
#elif defined(__x86_64__) || defined(_M_X64)
        "x86_64",
#else
        "unknown",
#endif
#ifdef _WIN32
        "windows"
#elif defined(__APPLE__)
        "darwin"
#elif defined(__linux__)
        "linux"
#else
        "unknown"
#endif
    };

    inline constexpr project_target native_project_target(std::string_view name) {
        if (name.empty()) return host_project_target;
        if (name == "aarch64" || name == "x86_64") return {name, host_project_target.os};
        const auto separator = name.rfind('_');
        if (separator == name.npos) return {};
        const auto arch = name.substr(0, separator);
        const auto os = name.substr(separator + 1);
        if (arch != "aarch64" && arch != "x86_64") return {};
        if (os == "ios" && arch == "aarch64") return {arch, os};
        if (os != "windows" && os != "darwin" && os != "linux" && os != "android" && os != "uefi") return {};
        return {arch, os};
    }
}
