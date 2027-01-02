#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mamba {
    // Only the header importer can attach these checks. Look up the resolved
    // declaration by file and byte offset, never by the caller's spelling.
    enum class c_argument_check {
        value, literal, format, output, optional_output, null_pointer, readable_bytes, writable_bytes, count
    };
    using c_call_check = std::vector<c_argument_check>;

    // Generated factories are grouped by arity before ordinary overload resolution.
    inline std::string cpp_constructor_name(std::size_t arity) {
        return "_cpp_construct" + std::to_string(arity);
    }

    struct c_header_calls {
        std::size_t file_index = 0;
        std::map<std::size_t, c_call_check> declarations;
        unsigned long_width = 0;
        unsigned size_width = 0;
        // Only generated Objective-C methods use labels as selector components.
        std::optional<std::size_t> objc_binding_file;
        // Only concrete classes emitted by this importer are opaque C++ proxies.
        std::optional<std::size_t> cpp_binding_file;

        bool operator==(const c_header_calls&) const = default;
    };
}
