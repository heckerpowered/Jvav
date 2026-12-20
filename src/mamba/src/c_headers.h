#pragma once

#include <code_analysis/binding/c_calls.h>
#include <language_pack.h>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mamba {
    struct c_origin {
        std::string path;
        std::string spelling;
        std::size_t offset = 0;
        std::size_t macro_line = 0; // Preprocessor line numbers start at one.
        std::string identifier; // Set when the generated entry point has another name.
    };

    struct c_header_index {
        std::string source;
        // Byte offset of the generated declaration name to its C spelling.
        std::map<std::size_t, c_origin> origins;
        std::set<std::string> dependencies;
        std::set<std::string> direct_headers;
        c_header_calls calls;
    };

    std::vector<std::string> c_headers(std::span<const std::string> paths,
        std::span<const std::string_view> sources, const language_pack& language);

    // Ordered include directories reported by the configured host C driver.
    std::vector<std::string> c_system_include_paths(const language_pack& language);

    // Editor indexing includes unused declarations for completion. The compiler
    // emits only the declarations referenced by the supplied program.
    c_header_index read_c_headers(std::span<const std::string> includes, std::span<const std::string> flags,
        std::string_view triple, const language_pack& language, std::span<const std::string_view> sources = {});
}
