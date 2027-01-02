#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mamba {
    struct namespace_scope;
    struct library_source {
        const char* path;
        // The active text has the same byte offsets as the source on disk.
        std::string_view text;
        std::string_view condition{};

        [[nodiscard]] std::string original_text() const;
    };

    // Targets distinguish mutually exclusive sets of library implementations.
    enum class source_target { linux_arm64, linux_x86_64, darwin_arm64, darwin_x86_64, android_arm64, android_x86_64, ios, uefi, windows, provider, vulkan, wasm, windows_arm64 };
    inline constexpr unsigned source_target_count = static_cast<unsigned>(source_target::windows_arm64) + 1;
    constexpr bool is_windows_target(source_target target) {
        return target == source_target::windows || target == source_target::windows_arm64;
    }
    [[nodiscard]] source_target native_source_target();
    [[nodiscard]] source_target source_target_for(std::string_view machine);
    // Compatibility with first-line selectors in existing projects.
    [[nodiscard]] bool source_enabled(std::string_view text, source_target target);
    [[nodiscard]] bool library_source_enabled(const library_source& file, source_target target, bool propagate_allocation_failure = false);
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
