#pragma once

#include <code_generation/managed.h>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mamba {
    // Analyze build.jvav separately from the program. An empty result means
    // diagnostics have already been printed against the build description.
    std::optional<std::string> project_name(const char* path, std::string_view source,
        std::optional<managed_target> target, const language_pack& language);

    // Input order determines the order of top-level initialization.
    std::vector<std::string> project_sources(const std::filesystem::path& root, const language_pack& language);
}
