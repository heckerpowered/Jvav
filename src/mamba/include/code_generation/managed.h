#pragma once

#include <code_analysis/compilation.h>

namespace mamba {
    enum class managed_target { jvm, dotnet, wasm };

    constexpr std::string_view target_name(managed_target target) {
        switch (target) {
            case managed_target::jvm: return "jvm";
            case managed_target::dotnet: return "msil";
            case managed_target::wasm: return "wasm";
        }
        return {};
    }

    // Link with mamba_managed. Produces one JVM class, managed DLL or Wasm module in memory.
    // name is the unqualified public type name (also the .NET assembly name).
    // Throws on invalid input, unsupported operations or target format limits.
    [[nodiscard]] std::string emit_managed(const compilation_context& compilation, managed_target target, std::string_view name);
} // namespace mamba
