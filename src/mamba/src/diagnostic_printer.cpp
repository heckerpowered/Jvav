#include "diagnostic_printer.h"
#include <messages.h>

#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <string>

#include <boost/nowide/utf/utf.hpp>
#include <fast_io.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {
    using fast_io::io::perrln;
    using fast_io::mnp::os_c_str;
    using fast_io::mnp::strvw;

    bool color_terminal() {
        if (const auto* value = std::getenv("NO_COLOR"); value && *value) return false;
        if (const auto* term = std::getenv("TERM"); term && std::string_view(term) == "dumb") return false;
#ifdef _WIN32
        DWORD mode{};
        return GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) && (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#else
        return isatty(STDERR_FILENO);
#endif
    }

    // Diagnostics use byte offsets. Only the underline uses terminal cells.
    struct excerpt {
        std::string text;
        std::size_t width = 0;

        void append(std::string_view bytes) {
            auto cursor = bytes.begin();
            while (cursor != bytes.end()) {
                const auto start = cursor;
                const auto ch = boost::nowide::utf::utf_traits<char>::decode(cursor, bytes.end());
                if (ch == '\t') {
                    const auto spaces = 4 - width % 4;
                    text.append(spaces, ' ');
                    width += spaces;
                } else if (ch < 32 || (ch >= 127 && ch < 160) || ch > 0x10ffff) {
                    text += '?';
                    ++width;
                } else {
                    text.append(start, cursor);
#ifdef _WIN32
                    ++width;
#else
                    const auto cells = wcwidth(static_cast<wchar_t>(ch));
                    width += cells < 0 ? 1 : cells;
#endif
                }
            }
        }
    };

    void print_line(std::size_t number, std::string_view line, std::size_t offset, std::size_t length, bool color) {
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
        offset = std::min(offset, line.size());
        const auto marked = line.substr(offset, length);
        excerpt display;
        display.append(line.substr(0, offset));
        const auto indent = display.width;
        display.append(marked);
        const auto width = std::max<std::size_t>(1, display.width - indent);
        display.append(line.substr(offset + marked.size()));

        const auto digits = std::to_string(number);
        perrln("  ", strvw(digits), " | ", strvw(display.text));
        const auto prefix = std::string(digits.size() + 3, ' ') + "| " + std::string(indent, ' ');
        const auto marker = "^" + std::string(width - 1, '~');
        perrln(strvw(prefix), os_c_str(color ? "\033[92m" : ""), strvw(marker), os_c_str(color ? "\033[0m" : ""));
    }
} // namespace

bool print_diagnostics(const char* path, std::string_view source, const mamba::compilation_unit_result& file) {
    const auto& starts = file.syntax.lexical.line_starts;
    const auto color = color_terminal();
    const auto reset = os_c_str(color ? "\033[0m" : "");
    bool success = true;
    for (const auto& [span, description, severity] : mamba::diagnostics_for(file)) {
        const auto next = std::upper_bound(starts.begin(), starts.end(), span.offset);
        const auto number = next - starts.begin();
        const auto start = *(next - 1);
        const auto end = next == starts.end() ? source.size() : *next;
        const auto offset = span.offset - start;
        const bool error = severity == mamba::diagnostic_severity::error;
        if (error) success = false;
        const auto label = file.syntax.language(error ? mamba::msg::error : mamba::msg::warning);
        const auto highlight = error ? "\033[91m" : "\033[93m";
        perrln(os_c_str(color ? "\033[1m" : ""), os_c_str(path), reset, ":", number, ":", offset + 1, ": ", os_c_str(color ? highlight : ""), os_c_str(label), ":", reset, " ", strvw(description));
        print_line(number, source.substr(start, end - start), offset, span.length, color);
    }
    return success;
}
