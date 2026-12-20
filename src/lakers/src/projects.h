#pragma once

#include "helicopter.h"

namespace jvav::lakers {
    void create(const fs::path& root, bool library, bool fresh);
    void clean(const fs::path& root);
    fs::path build(const helicopter::resolution& graph, const arguments& args);
    void report(const fs::path& file, const std::string& status, json::object details = {});
    int run(const fs::path& program, const fs::path& root, const strings& args, const fs::path& report_path);
}
