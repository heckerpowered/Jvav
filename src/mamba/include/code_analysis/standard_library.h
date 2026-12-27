#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mamba {
    struct namespace_scope;
    struct library_source {
        const char* path;
        std::string_view text;
    };

    // A first-line target selector groups mutually exclusive implementations.
    // Untagged files participate in every target, including editor snapshots.
    enum class source_target { linux_arm64, linux_x86_64, darwin_arm64, darwin_x86_64, android_arm64, android_x86_64, ios, uefi, windows, provider, vulkan, wasm };
    inline constexpr unsigned source_target_count = static_cast<unsigned>(source_target::wasm) + 1;
    [[nodiscard]] source_target native_source_target();
    [[nodiscard]] source_target source_target_for(std::string_view machine);
    [[nodiscard]] bool source_enabled(std::string_view text, source_target target);
    [[nodiscard]] bool library_source_enabled(const library_source& file, source_target target);
    [[nodiscard]] source_target editing_target(std::string_view text);

    // The editor also needs inactive sources when editing a different target.
    [[nodiscard]] std::span<const library_source> all_library_sources();
    [[nodiscard]] std::span<const library_source> standard_library();
    // Scan just the namespace and imports, without parsing function bodies.
    [[nodiscard]] namespace_scope source_scope(std::string_view source);
    [[nodiscard]] std::string source_namespace(std::string_view source);

    // Selecting a bundled machine loads its definitions but does not import
    // its instruction names into user code. Explicit sources take precedence.
    [[nodiscard]] std::vector<library_source> standard_library_for(std::span<const std::string_view> sources, std::string_view machine = {});
    [[nodiscard]] std::vector<library_source> standard_library_for(std::span<const std::string_view> sources, std::string_view machine, source_target target, bool propagate_allocation_failure = false);
} // namespace mamba
