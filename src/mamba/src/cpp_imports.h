#pragma once

#include "cpp_adapter.h"

#include <optional>

namespace mamba::cpp {
    enum class call_kind { function, constructor, method };

    // Only identifiers found in Clang's catalog and canonical scalar spellings
    // may enter an expression. No Jvav source is copied into a C++ query.
    struct call {
        call_kind kind;
        std::string qualified; // Function name, or uninstantiated owner.
        std::string name; // Jvav function or method name. Empty for construction.
        std::string receiver; // Distinguishes a short name from an explicitly qualified binding.
        std::vector<std::string> types, arguments;
        std::map<std::string, std::string> objects;
        subscript indexing = subscript::none;
        auto operator<=>(const call&) const = default;
    };

    struct resolution {
        std::string result; // Jvav scalar spelling, if available.
        std::string native_result;
        std::string error;
        bool owned_value = false;
    };

    // Source metadata is optional and is loaded at most once per qualified
    // name in an editor session. Clang still resolves the actual call.
    struct symbols {
        c_origin declaration;
        std::map<std::string, std::map<std::size_t, c_origin>, std::less<>> members;

        c_origin origin(const std::string& member, std::size_t arity) const;
    };
    const symbols& locate(cpp_header_environment& environment, const std::string& qualified,
                          const language_pack& language);

    std::string specialize(std::string name, std::span<const std::string> types, bool native);
}

namespace mamba {
    struct cpp_header_environment {
        std::vector<std::string> command;
        std::string includes;
        c_header_index index;
        cpp::interface declarations;
        cpp::catalog catalog;
        std::map<std::string, std::vector<cpp_candidate>> receiver_candidates;
        std::map<cpp::call, cpp::resolution> checked;
        std::map<std::string, cpp::symbols, std::less<>> locations;
        bool editor = false;
        bool system_headers_only = false;
        std::shared_ptr<const cpp_binding_plan> previous;
    };

    struct cpp_binding_plan {
        cpp::interface api;
        cpp::cpp_template_uses arguments;
        std::map<cpp::call, std::string> applied; // Actual result, including discarded values mapped to void.
        std::vector<cpp_call_error> errors;
        std::string initial_source;
        std::optional<cpp::interface> initial_api;
    };

    void render_cpp_headers(const cpp_header_environment& environment, cpp_header_index& bindings);
}
