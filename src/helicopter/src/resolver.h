#pragma once

#include "helicopter.h"

namespace jvav::helicopter {
    struct locked_dependencies {
        json::object direct;
        std::map<git_source, git_checkout> pins;
        std::map<fs::path, std::string> archives;
    };

    project load(const fs::path& root, const build_options& build, const std::string* candidate = nullptr);
    json::value describe(const dependency_source& source);
    void edit(project& item, const request& options, const json::object& direct);
    resolution resolve(project root, const request& options, const locked_dependencies& lock);
    json::object read_runtimes(const fs::path& root);
    void install_runtimes(resolution& graph, bool offline);
    fs::path archive_directory(const fs::path& workspace, const std::string& checksum);
    std::optional<package_archive> restore_archive(const fs::path& file, const request& options, const locked_dependencies& lock);
}
