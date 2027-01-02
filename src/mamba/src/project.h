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
class sarif_report;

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

    namespace detail {
        struct local_dependency { constant_string path; };
        struct git_dependency { constant_string url, revision; };
        struct named_dependency { constant_string name, revision; };
        struct product_dependency { constant_string name; };
        using build_dependency = std::variant<local_dependency, git_dependency, named_dependency, product_dependency>;
    }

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

        std::uint16_t flags() const;
    };

    // Inputs observed while decoding the library's length-prefixed product data.
    struct build_inputs {
        std::vector<std::string> files, environment;
        bool always = false;
        bool declared_inputs = false;

        project_description decode(std::string_view bytes, const std::string& product, const std::filesystem::path& root, const language_pack& language);
    };

    // Analyze build.jvav separately from the program. An empty result means
    // diagnostics have already been printed against the build description.
    std::optional<project_description> describe_project(const char* path, std::string_view source, const std::filesystem::path& root, const std::filesystem::path& workspace, build_context target, const language_pack& language, build_progress& progress, sarif_report* report);

    struct package_sources {
        std::string name;
        std::vector<std::string> files;
        definitions defines;
    };

    std::vector<package_sources> read_dependency_plan(const std::filesystem::path& path, const language_pack& language, bool allow_empty, definitions& root_defines, std::vector<std::string>& runtime_libraries);

    // Input order determines the order of top-level initialization.
    std::vector<std::string> project_sources(const std::filesystem::path& root, const language_pack& language, bool allow_empty);
}
