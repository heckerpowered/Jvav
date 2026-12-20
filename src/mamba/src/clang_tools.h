#pragma once

#include <language_pack.h>
#include <string>
#include <string_view>
#include <vector>

namespace mamba {
    enum class clang_query { include_paths, macros, macro_locations, declarations, cpp_index, cpp_expressions, dependencies, host_ir };

    std::string clang_driver(const language_pack& language, bool cpp);
    std::string run_clang(std::vector<std::string> command, clang_query query,
                          const std::string& header, const language_pack& language,
                          std::string_view input = {}, std::string* messages = nullptr);
    std::vector<std::string> clang_include_paths(std::vector<std::string> command, const language_pack& language);
}
