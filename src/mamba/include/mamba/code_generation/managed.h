#pragma once

#include <mamba/code_analysis/compilation.h>

namespace mamba {
    enum class managed_target { jvm, dotnet };

    // Link with mamba_managed. Produces one JVM class or managed DLL in memory.
    // name is the unqualified public type name (also the .NET assembly name).
    // Throws on invalid input, unsupported operations or target format limits.
    [[nodiscard]] std::string emit_managed(const compilation_context& compilation, managed_target target, std::string_view name);
} // namespace mamba
