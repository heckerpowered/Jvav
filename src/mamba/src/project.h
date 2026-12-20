#pragma once

#include <code_generation/managed.h>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mamba {
    inline bool cpp_module_source(const std::filesystem::path& path) {
        const auto ext = path.extension();
        return ext == ".cppm" || ext == ".ixx" || ext == ".cxxm" || ext == ".ccm" || ext == ".mpp";
    }

    inline bool cpp_source(const std::filesystem::path& path) {
        const auto extension = path.extension();
        return extension == ".cpp" || extension == ".cc" || extension == ".cxx" || cpp_module_source(path);
    }

    // UTF-8 byte ranges for the straight-line forms Helicopter can edit.
    struct build_edit {
        source_span result;
        std::string receiver;
        std::vector<source_span> dependencies;
    };

    struct project_description {
        std::string name;
        bool library = false;
        std::string version;
        std::vector<std::string> paths;
        std::optional<build_edit> edit;
    };

    // Analyze build.jvav separately from the program. An empty result means
    // diagnostics have already been printed against the build description.
    std::optional<project_description> describe_project(const char* path, std::string_view source,
        std::optional<managed_target> target, const language_pack& language);

    struct package_sources {
        std::string name;
        std::vector<std::string> files;
    };

    std::vector<package_sources> read_dependency_plan(const std::filesystem::path& path, const language_pack& language);

    // Input order determines the order of top-level initialization.
    std::vector<std::string> project_sources(const std::filesystem::path& root, const language_pack& language);
}
