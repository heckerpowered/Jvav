#pragma once

#include "helicopter.h"

namespace jvav::helicopter {
    struct locked_dependencies {
        json::object direct;
        std::map<git_source, git_checkout> pins;
    };

    project load(const fs::path& root, const build_options& build, const std::string* candidate = nullptr);
    json::value describe(const dependency_source& source);
    void edit(project& item, const request& options, const json::object& direct);
    resolution resolve(project root, const request& options, const locked_dependencies& lock);
}
