#pragma once

#include <boost/json.hpp>
#include <array>
#include <string_view>

namespace jvav {
    struct instruction_reference {
        std::string_view label;
        std::string_view name;
        std::string_view documentation;
        std::string_view alias;
        bool callable = false;
        // Source operands for signature help. Encoded widths stay in the reference.
        std::array<std::string_view, 6> parameters{};
    };

    // The returned entry belongs to the immutable, embedded catalog.
    const instruction_reference* find_instruction(std::string_view name);
    boost::json::value instruction_completions(std::string_view prefix, boost::json::array items = {});
} // namespace jvav
