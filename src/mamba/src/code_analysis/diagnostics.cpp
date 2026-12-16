#include <mamba/code_analysis/compilation.h>

#include <messages.h>

#include <algorithm>

namespace mamba {
    static std::string_view message(lexical_error error, const language_pack& language) noexcept {
        using enum lexical_error;
        switch (error) {
            case invalid_character: return language(msg::invalid_character);
            case unterminated_string: return language(msg::unterminated_string);
            case invalid_binary: return language(msg::invalid_binary);
            case invalid_octal: return language(msg::invalid_octal);
            case invalid_decimal: return language(msg::invalid_decimal);
            case invalid_hexadecimal: return language(msg::invalid_hexadecimal);
            case integer_overflow: return language(msg::integer_overflow);
        }
        return language(msg::lexical_error);
    }

    std::vector<diagnostic_view> diagnostics_for(const compilation_unit_result& result) {
        // Preserve phase order when several diagnostics refer to the same byte.
        std::vector<diagnostic_view> diagnostics;
        for (const auto& item : result.syntax.lexical.diagnostics) {
            diagnostics.push_back({ { item.offset, item.length }, message(item.error, result.syntax.language) });
        }
        for (const auto& item : result.syntax.syntax_diagnostics) {
            diagnostics.push_back({ item.span, item.message });
        }
        for (const auto& item : result.binding_diagnostics) {
            diagnostics.push_back({ item.span, item.message, item.severity });
        }
        std::ranges::stable_sort(diagnostics, {}, [](const auto& item) { return item.span.offset; });

        return diagnostics;
    }
} // namespace mamba
