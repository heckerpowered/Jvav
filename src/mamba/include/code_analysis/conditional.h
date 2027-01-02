#pragma once

#include <language_pack.h>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mamba {
    enum class source_target;
    using condition_value = std::variant<bool, std::int64_t, std::string>;
    using definitions = std::map<std::string, condition_value, std::less<>>;

    // An empty machine selects the host. Managed targets do not inherit the
    // system or architecture of the machine running the compiler.
    definitions target_conditions(std::string_view machine, bool release);
    // Library selection can target any platform, even in a cross-target editor index.
    definitions library_conditions(source_target target, bool propagate_allocation_failure = false);
    bool evaluate_condition(std::string_view text, const definitions& values, const language_pack& language);
    bool condition_name(std::string_view name);
    void define_option(definitions& values, std::string_view argument, const language_pack& language);

    struct condition_issue {
        std::size_t line, offset, length;
        std::string message;
        bool warning;
        enum class kind { expression, nesting, missing_end, duplicate_definition, missing_message, user_message, directive };
        kind reason = kind::expression;
    };

    struct line_range {
        std::size_t first, end;
    };

    struct condition_change {
        std::size_t line;
        std::string name;
        bool defined;
    };

    struct conditional_source {
        // Empty when the source has no directives. Masked text retains every
        // byte offset and line ending in the original UTF-8 source.
        std::optional<std::string> masked;
        std::vector<condition_issue> issues;
        std::vector<line_range> inactive;
        std::vector<std::size_t> directives;
        std::vector<condition_change> changes;
    };

    conditional_source select_branches(std::string_view source, const definitions& initial, const language_pack& language);
}
