#pragma once

#include <code_generation/managed.h>
#include <code_analysis/conditional.h>
#include <code_analysis/binding/evaluation.h>
#include <project_target.h>
#include <boost/json/object.hpp>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

class build_progress;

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

        boost::json::object to_json() const;
    };

    struct project_description {
        std::string name;
        std::string kind = "application";
        bool test_sign = false;
        std::string version;
        std::vector<detail::build_dependency> dependencies;
        std::optional<build_edit> edit;
        definitions defines;
        boost::json::object artifacts;
        std::string artifact_key;
        std::string target, environment;
        native_options native;
        std::string description, license;
        // In a multi-product project each product has its own <name>/src tree.
        boost::json::object products;

        bool valid_name() const;
    };

    struct build_context {
        std::optional<managed_target> managed;
        project_target native;
        bool release;
        std::filesystem::path artifact_directory{};
        std::string product;

        std::string machine() const {
            if (managed) return std::string(target_name(*managed));
            return native.name();
        }

        // Bit positions are part of the std.build.build_context storage mapping.
        std::uint16_t flags() const {
            std::uint16_t result = release ? 1u << 7 : 0;
            if (managed) {
                if (*managed == managed_target::jvm) result |= 1u << 0;
                if (*managed == managed_target::dotnet) result |= 1u << 1;
                if (*managed == managed_target::wasm) result |= 1u << 12;
                return result;
            }
            if (native.os == "windows") result |= 1u << 2;
            if (native.os == "linux") result |= 1u << 3;
            if (native.os == "darwin") result |= 1u << 4;
            if (native.arch == "aarch64") result |= 1u << 5;
            if (native.arch == "x86_64") result |= 1u << 6;
            if (native.os == "android") result |= 1u << 8;
            if (native.os == "ios") result |= 1u << 9;
            if (native.os == "uefi") result |= 1u << 10;
            if (native.os == "freestanding") result |= 1u << 11;
            return result;
        }
    };

    // Analyze build.jvav separately from the program. An empty result means
    // diagnostics have already been printed against the build description.
    std::optional<project_description> describe_project(const char* path, std::string_view source, const std::filesystem::path& root, const std::filesystem::path& workspace, build_context target, const language_pack& language, build_progress& progress);

    struct package_sources {
        std::string name;
        std::vector<std::string> files;
        definitions defines;
    };

    std::vector<package_sources> read_dependency_plan(const std::filesystem::path& path, const language_pack& language, bool allow_empty, definitions& root_defines, std::vector<std::string>& runtime_libraries);

    // Input order determines the order of top-level initialization.
    std::vector<std::string> project_sources(const std::filesystem::path& root, const language_pack& language, bool allow_empty);
}
