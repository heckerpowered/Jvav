#pragma once

#include "helicopter.h"

namespace jvav::lakers {
    void create(const fs::path& root, bool library, bool fresh);
    void clean(const fs::path& root);
    void list_sources(const fs::path& root, json::object plan);
    int test(const helicopter::resolution& graph, const arguments& args);
    int run_tests(const fs::path& program, const fs::path& root, const json::array& manifest, const arguments& args);
    fs::path build(const helicopter::resolution& graph, const arguments& args);
    void test_sign_driver(const fs::path& root, const fs::path& driver);
    void publish_driver(const fs::path& output, const fs::path& program, bool signed_image);
    void report(const fs::path& file, const std::string& status, json::object details = {});
    enum class exit_kind { exited, interrupted, crashed, terminated };
    struct process_exit {
        exit_kind kind;
        std::string reason;
    };
    process_exit classify_exit(process_result result);
    int run(const fs::path& program, const fs::path& root, const strings& args, const fs::path& report_path);
}
