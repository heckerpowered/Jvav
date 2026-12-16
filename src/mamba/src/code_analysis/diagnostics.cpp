#include <mamba/code_analysis/compilation.h>

#include <algorithm>

namespace mamba {
    static std::string_view message(lexical_error error) noexcept {
        using enum lexical_error;
        switch (error) {
            case invalid_character: return "无效字符";
            case unterminated_string: return "未结束的字符串字面量";
            case invalid_binary: return "无效二进制字面量";
            case invalid_octal: return "无效八进制字面量";
            case invalid_decimal: return "无效十进制字面量";
            case invalid_hexadecimal: return "无效十六进制字面量";
            case integer_overflow: return "整数字面量超出 uint64_t 范围";
        }
        return "词法错误";
    }

    std::vector<diagnostic_view> diagnostics_for(const compilation_unit_result& result) {
        // Preserve phase order when several diagnostics refer to the same byte.
        std::vector<diagnostic_view> diagnostics;
        for (const auto& item : result.syntax.lexical.diagnostics) {
            diagnostics.push_back({ { item.offset, item.length }, message(item.error) });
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
