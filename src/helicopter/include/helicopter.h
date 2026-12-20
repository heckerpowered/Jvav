#pragma once

#include "toolchain.h"

namespace jvav::helicopter {
    struct project {
        fs::path root;
        std::string script, name, version;
        strings paths;
        json::object description;
        // Preserve declaration order for tree output and script edits.
        strings dependencies;
    };

    struct resolution {
        project root;
        std::map<std::string, project> packages;
        strings order;
        json::array missing;

        json::object plan() const;
        std::string lock() const;
    };

    struct request {
        bool locked = false;
        bool read_only = false;
        bool allow_missing = false;
        std::string emit;
        std::optional<fs::path> add;
        std::optional<std::string> remove;
    };

    void require_package_name(const std::string& name);
    // Reads each build.jvav through the selected compiler. Edits commit only
    // after the new graph resolves and all source snapshots still match.
    resolution restore(const fs::path& root, const request& options);
}
