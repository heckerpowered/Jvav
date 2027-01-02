#pragma once

#include "cpp_headers.h"
#include <optional>

namespace mamba::cpp {
    // The empty type marks an alias or a type parameter awaiting substitution.
    using cpp_template_uses = std::map<std::string, std::set<std::string>>;
    extern const std::map<std::string, std::string> scalar_types;
    std::string scalar(std::string_view type, std::string_view parameter = {});

    struct parameter {
        std::string name;
        std::string type; // A Jvav scalar, imported object or owner type parameter.
        bool inferred = false;
    };

    struct instance {
        std::vector<std::string> owner, arguments;
        auto operator<=>(const instance&) const = default;
    };

    enum class subscript { none, read, write };

    struct operation {
        std::string name; // Empty for a constructor.
        std::string result;
        std::vector<parameter> parameters;
        c_origin origin{};
        std::string_view receiver_guard{}; // SDK function called before a profiled method.
        // Instantiations selected by Clang. Empty for declared signatures.
        std::map<instance, std::string> instances;
        std::size_t declaration = 0; // Byte offset in this revision's generated Jvav.
        // A missing contract requires explicit unsafe. An empty condition is
        // unconditional. Only a trusted system profile supplies a condition.
        std::optional<std::string_view> safe_when{};
        subscript indexing = subscript::none;
    };

    struct binding {
        std::string name;
        std::string qualified;
        std::size_t arity = 0;
        bool trusted = false;
        c_origin origin{};
        std::vector<operation> operations;
    };

    struct interface {
        std::vector<binding> classes;
        std::vector<std::pair<std::string, operation>> functions;
        std::map<std::string, std::string> extensions; // Trusted header suffix to indexed source path.
        // Concrete Jvav handle name -> catalog-verified C++ class spelling.
        std::map<std::string, std::string> objects;
    };

    // A catalog contains names, not a dump of the entire C++ standard library.
    struct catalog {
        std::map<std::string, std::set<std::string>, std::less<>> paths;
        std::map<std::string, std::set<std::string>, std::less<>> members;
        std::string qualify(std::string_view name) const;
    };

    std::set<std::string> project_headers(const cpp_header_environment& environment, const std::string& first, const language_pack& language);
    void read_declarations(cpp_header_environment& environment, const std::string& names, const std::set<std::string>& files, const language_pack& language);

    // The expression probe and the compiled bridge must use the same
    // overload and the same subscript semantics.
    std::string invocation(std::string target, const std::string& method, std::span<const std::string> arguments, subscript indexing = subscript::none, bool checked = false);

    // Both standard-library profiles and Clang declarations use the same
    // scalar ABI, exception boundary and reference-counted ownership.
    void generate_adapter(cpp_header_index& index, interface& api, const cpp_template_uses& arguments);
}
