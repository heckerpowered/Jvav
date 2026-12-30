#pragma once

#include "c_headers.h"

#include <memory>

namespace mamba {
    // Angle names retain their delimiters until the host search paths are
    // known. Quoted paths first resolve relative to the importing source.
    bool imports_host_headers(std::string_view source);
    std::vector<std::string> host_headers(std::span<const std::string> paths, std::span<const std::string_view> sources, const language_pack& language, std::string_view mode);
    inline std::vector<std::string> cpp_headers(std::span<const std::string> paths, std::span<const std::string_view> sources, const language_pack& language) {
        return host_headers(paths, sources, language, "cpp");
    }

    std::vector<std::string> cpp_system_include_paths(const language_pack& language);
    struct compilation_context;
    struct cpp_header_environment;
    struct cpp_binding_plan;

    // The environment caches Clang's index and checked calls for one header
    // configuration. The plan belongs to one revision of the Jvav program.

    struct cpp_header_index {
        c_header_index declarations;
        // Compile in a separate translation unit. No C++ record crosses the ABI.
        std::string adapter;
        std::shared_ptr<cpp_binding_plan> plan;
        bool origins_changed = false;
    };

    std::shared_ptr<cpp_header_environment> read_cpp_headers(std::span<const std::string> includes,
        std::span<const std::string> flags, const language_pack& language, bool editor = false);
    cpp_header_index bind_cpp_headers(cpp_header_environment& environment, std::span<const std::string_view> sources, const language_pack& language);

    struct cpp_candidate {
        std::string name, detail;
        bool record;
    };
    // Namespace candidates come from Clang's name list. Member candidates
    // come from public declarations of the selected C++ class.
    std::vector<cpp_candidate> cpp_candidates(const cpp_header_environment& environment,
        std::string_view owner, std::string_view prefix, bool members);
    std::vector<cpp_candidate> cpp_receiver_candidates(const cpp_header_environment& environment, std::string_view receiver);
    // A missing environment describes a prospective first standard import.
    // Argument types and any safety preconditions still need a resolved call.
    bool cpp_checked_integer_algorithms(std::string_view receiver, const cpp_header_environment* environment = nullptr);

    // A new binding can reveal the argument types of another call. Rebind
    // only if the generated declarations changed. Empty source slots skip
    // the standard library and generated files.
    bool resolve_cpp_calls(cpp_header_environment& environment, cpp_header_index& bindings,
        const compilation_context& compilation, std::span<const std::string_view> sources, const language_pack& language);

    // Once overload resolution succeeds, omit adapters for declarations
    // which the Jvav program never selected (they may have no definition).
    bool prune_cpp_headers(const cpp_header_environment& environment, cpp_header_index& bindings,
        const compilation_context& compilation, std::size_t binding_file);

    struct cpp_call_error {
        std::size_t file, offset, length;
        std::string message;
    };
    std::span<const cpp_call_error> cpp_call_errors(const cpp_header_index& bindings);
}
