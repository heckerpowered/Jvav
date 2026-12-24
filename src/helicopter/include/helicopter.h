#pragma once

#include "toolchain.h"

#include <variant>

namespace jvav::helicopter {
    struct git_source {
        std::string url, revision;
        // Empty for an ordinary Git repository. Named packages use packages/<name>.
        std::string package;
        auto operator<=>(const git_source&) const = default;
    };

    struct product_source {
        std::string name;
        auto operator<=>(const product_source&) const = default;
    };

    using dependency_source = std::variant<std::string, git_source, product_source>;

    struct git_checkout {
        git_source source;
        std::string commit, checksum;
    };

    struct package_archive {
        fs::path path;
        std::string checksum, name, version;
        bool grouped;
    };

    struct project {
        fs::path root;
        std::string script, name, version;
        std::vector<dependency_source> sources;
        std::optional<git_checkout> checkout;
        std::optional<package_archive> archive;
        json::object description;
        json::object runtimes;
        // Preserve declaration order for tree output and script edits.
        strings dependencies;

        fs::path source_root() const;
    };

    struct build_options {
        std::string target, emit;
        bool release = false;
        fs::path workspace;
        std::string product;

        static build_options from(const arguments& args);
        void append_to(strings& command) const;
        std::string profile() const;
    };

    struct runtime_file {
        fs::path archive;
        std::string member;
    };

    struct resolution {
        build_options build;
        project root;
        std::map<std::string, project> packages;
        strings order;
        json::array missing;
        std::map<std::string, runtime_file> runtimes;

        json::object plan() const;
        std::string lock() const;
        void stage_runtimes(const fs::path& directory) const;
    };

    struct request {
        bool locked = false;
        bool offline = false;
        bool read_only = false;
        bool allow_missing = false;
        bool install_runtimes = false;
        build_options build;
        std::optional<dependency_source> add;
        std::optional<std::string> remove;
        // An empty name requests an update of every floating Git revision.
        std::optional<std::string> update;
    };

    void require_package_name(const std::string& name);
    git_source named_package(const std::string& name, const std::string& revision);
    // Read the remote package tree without running any build scripts.
    strings list_packages(const std::string& revision);
    // Reads each build.jvav through the selected compiler. Edits commit only
    // after the new graph resolves and all source snapshots still match.
    resolution restore(const fs::path& root, request options);
    fs::path pack(const fs::path& root, build_options build, const fs::path& output_directory);

    // Editors can list the last resolved source roots without executing package code.
    json::object locked_sources(const fs::path& root, const build_options& build);
}
