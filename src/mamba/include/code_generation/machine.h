#pragma once

#include <code_analysis/compilation.h>

namespace mamba {
    // Assemble a module of word operations from either front end.
    [[nodiscard]] std::string assemble_bootstrap(const compilation_context& compilation, std::string_view source);

    // Emit a single entry point as little-endian, byte-aligned program words.
    // cpu_features lists enabled members of the target's cpu_feature enum.
    // No host features are inferred. Unknown features, unsupported operations,
    // missing hooks and an exhausted frame throw std::invalid_argument.
    [[nodiscard]] std::string emit_machine(const compilation_context& compilation, std::string_view architecture, std::string_view entry, std::span<const std::string_view> cpu_features = {});

    // Export entry and include its reachable local functions and external relocations.
    // Supply the ordered user sources for hosted program lowering. The span
    // excludes imported library files and is borrowed only during emission.
    [[nodiscard]] std::string emit_machine_object(const compilation_context& compilation, std::string_view architecture, std::string_view entry, std::span<const std::string_view> cpu_features = {}, std::span<const std::string_view> sources = {});
}
