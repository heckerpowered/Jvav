#pragma once

#include <cstddef>
#include <map>
#include <optional>

namespace mamba {
    // Only the header importer can attach these checks. Look up the resolved
    // declaration by file and byte offset, never by the caller's spelling.
    enum class c_call_check {
        string, string_pair, printf_format, output, clock_output, time_output,
        time_of_day, read_bytes, write_bytes
    };

    struct c_header_calls {
        std::size_t file_index = 0;
        std::map<std::size_t, c_call_check> declarations;
        unsigned long_width = 0;
        unsigned size_width = 0;
        // Only generated Objective-C methods use labels as selector components.
        std::optional<std::size_t> objc_binding_file;

        bool operator==(const c_header_calls&) const = default;
    };
}
