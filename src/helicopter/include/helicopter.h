#pragma once

#include "toolchain.h"

#include <variant>

namespace jvav::helicopter {
    struct git_source {
        std::string url, revision;
        auto operator<=>(const git_source&) const = default;
    };

    using dependency_source = std::variant<std::string, git_source>;

    struct git_checkout {
        git_source source;
        std::string commit, checksum;
    };

    struct project {
        fs::path root;
        std::string script, name, version;
        std::vector<dependency_source> sources;
        std::optional<git_checkout> checkout;
        json::object description;
        // Preserve declaration order for tree output and script edits.
        strings dependencies;
    };

    struct build_options {
        std::string target, emit;
        bool release = false;
        fs::path workspace;

        static build_options from(const arguments& args);
        void append_to(strings& command) const;
        std::string profile() const;
    };

    struct resolution {
        build_options build;
        project root;
        std::map<std::string, project> packages;
        strings order;
        json::array missing;

        json::object plan() const;
        std::string lock() const;
    };

    struct request {
        bool locked = false;
        bool offline = false;
        bool read_only = false;
        bool allow_missing = false;
        build_options build;
        std::optional<fs::path> add;
        std::optional<git_source> add_git;
        std::optional<std::string> remove;
        // An empty name requests an update of every floating Git revision.
        std::optional<std::string> update;
    };

    void require_package_name(const std::string& name);
    // Reads each build.jvav through the selected compiler. Edits commit only
    // after the new graph resolves and all source snapshots still match.
    resolution restore(const fs::path& root, request options);

    // Editors can list the last resolved source roots without executing package code.
    json::object locked_sources(const fs::path& root, const build_options& build);
}
