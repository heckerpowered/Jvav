#pragma once

#include <code_analysis/binding/templates.h>
#include <algorithm>
#include <cctype>

namespace mamba::detail {
    // Replace entire identifiers in one pass. A specialization can use
    // one of the primary's parameter names for a different argument.
    inline std::string replace_type_names(std::string_view text, auto replace) {
        std::string result;
        auto part = [](unsigned char c) { return std::isalnum(c) || c == '_' || c >= 128; };
        for (std::size_t i = 0; i < text.size();) {
            if (text[i] == '"' || text[i] == '\'') {
                const auto start = i++;
                while (i < text.size() && text[i] != text[start]) {
                    if (text[i] == '\\' && i + 1 < text.size()) ++i;
                    ++i;
                }
                if (i < text.size()) ++i;
                result += text.substr(start, i - start);
            } else if (part(text[i]) || text[i] == '$') {
                const auto start = i++;
                while (i < text.size() && part(text[i])) ++i;
                result += replace(text.substr(start, i - start));
            } else {
                result += text[i++];
            }
        }
        return result;
    }

    inline std::string substitute_pattern_names(std::string_view text, const auto& patterns, auto replacement) {
        return replace_type_names(text, [&](std::string_view token) {
            const auto found = std::ranges::find_if(patterns, [&](const auto& item) { return item.parameter == token; });
            return found == patterns.end() ? std::string(token) : replacement(static_cast<std::size_t>(found - patterns.begin()));
        });
    }

    inline std::string pattern_index(std::size_t index) { return "$" + std::to_string(index); }

    // Structural requirements have no function symbol. Give method parameters
    // the same identity by position in requirements, defaults and witnesses.
    struct method_patterns {
        std::string_view source;
        std::span<const template_pattern> parameters;

        std::string normalize(std::string_view spelling) const {
            if (parameters.empty()) return std::string(spelling);
            return replace_type_names(spelling, [&](std::string_view token) {
                for (std::size_t i = 0; i < parameters.size(); ++i) {
                    const auto& p = parameters[i];
                    if (p.implicit ? token == implicit_parameter_key(p.spelling) : token == p.spelling.text(source))
                        return pattern_index(i);
                }
                return std::string(token);
            });
        }

        std::string signature() const {
            std::string result;
            for (const auto& p : parameters) {
                result += "<";
                if (p.value_parameter) result += "val ";
                if (p.annotation) result += normalize(path_name(p.annotation->text(source)));
                result += p.pack ? "...>" : ">";
            }
            return result;
        }
    };
}
