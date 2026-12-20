#pragma once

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
        std::string_view chinese_documentation{};
        std::string_view usage{};
        std::string_view chinese_usage{};
    };

    // The returned entry belongs to the immutable, embedded catalog.
    const instruction_reference* find_instruction(std::string_view name);
} // namespace jvav
