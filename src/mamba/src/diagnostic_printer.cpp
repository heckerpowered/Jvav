#include <diagnostic_printer.h>
#include <code_analysis/warnings.h>
#include <messages.h>
#include "sarif.h"

#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <string>

#include <boost/nowide/utf/utf.hpp>
#include "console.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {
    using mamba::console::perrln;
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

static void print_source_message(const char* path, std::string_view source, const mamba::compilation_unit_result& file,
                                 mamba::source_span span, std::string_view description, const char* label, const char* highlight) {
    const auto& starts = file.syntax.lexical.line_starts;
    const auto color = color_terminal();
    const auto reset = os_c_str(color ? "\033[0m" : "");
    const auto next = std::upper_bound(starts.begin(), starts.end(), span.offset);
    const auto number = next - starts.begin();
    const auto start = *(next - 1);
    const auto end = next == starts.end() ? source.size() : *next;
    const auto offset = span.offset - start;
    perrln(os_c_str(color ? "\033[1m" : ""), os_c_str(path), reset, ":", number, ":", offset + 1, ": ", os_c_str(color ? highlight : ""), os_c_str(label), ":", reset, " ", strvw(description));
    print_line(number, source.substr(start, end - start), offset, span.length, color);
}

void print_diagnostic(const char* path, std::string_view source, const mamba::compilation_unit_result& file, mamba::diagnostic_view diagnostic, sarif_report* report, std::string_view code) {
    if (report) report->add(path, source, file, diagnostic, code);
    const bool error = diagnostic.severity == mamba::diagnostic_severity::error;
    const bool info = diagnostic.severity == mamba::diagnostic_severity::information;
    const auto label = error ? mamba::msg::error : info ? mamba::msg::information : mamba::msg::warning;
    print_source_message(path, source, file, diagnostic.span, diagnostic.description, file.syntax.language(label), error ? "\033[91m" : info ? "\033[96m" : "\033[93m");
}

bool print_conditions(const char* path, std::string_view source, const mamba::conditional_source& selected, const mamba::language_pack& language, sarif_report* report) {
    if (selected.issues.empty()) return true;
    mamba::compilation_unit_result file;
    file.syntax.language = language;
    auto& starts = file.syntax.lexical.line_starts;
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i] != '\n' && source[i] != '\r') continue;
        if (source[i] == '\r' && i + 1 < source.size() && source[i + 1] == '\n') ++i;
        starts.push_back(i + 1);
    }
    bool success = true;
    for (const auto& issue : selected.issues) {
        const auto severity = issue.warning ? mamba::diagnostic_severity::warning : mamba::diagnostic_severity::error;
        print_diagnostic(path, source, file, {{issue.offset, issue.length}, issue.message, severity}, report, "conditional-directive");
        if (!issue.warning) success = false;
    }
    return success;
}

static void print_notes(const char* path, std::string_view source, const mamba::compilation_unit_result& file,
                        const mamba::binding_diagnostic* binding, sarif_report* report = nullptr) {
    if (!binding) return;
    for (const auto& note : binding->notes) {
        if (report) report->note(path, source, file, note.span, note.message);
        print_source_message(path, source, file, note.span, note.message, file.syntax.language(mamba::msg::note), "\033[96m");
    }
}

bool print_diagnostics(const char* path, std::string_view source, const mamba::compilation_unit_result& file) {
    bool success = true;
    for (const auto& [diagnostic, binding] : mamba::detailed_diagnostics_for(file)) {
        print_diagnostic(path, source, file, diagnostic);
        print_notes(path, source, file, binding);
        if (diagnostic.severity == mamba::diagnostic_severity::error) success = false;
    }
    return success;
}

bool print_diagnostics(const mamba::compilation_context& compilation, std::size_t index,
                       std::span<const std::string_view> sources, const std::function<const char*(std::size_t)>& path, sarif_report* report) {
    bool success = true;
    const auto& file = compilation.files[index];
    for (const auto& [diagnostic, binding] : mamba::detailed_diagnostics_for(file)) {
        if (diagnostic.severity == mamba::diagnostic_severity::error) success = false;
        std::string_view code;
        if (report && diagnostic.severity == mamba::diagnostic_severity::warning)
            code = binding ? mamba::warning_code(*binding) : "reserved-identifier";
        if (!binding || !binding->has_context()) {
            print_diagnostic(path(index), sources[index], file, diagnostic, report, code);
            print_notes(path(index), sources[index], file, binding, report);
            continue;
        }
        const auto detail = mamba::explain_template(compilation, index, *binding,
            [&](std::size_t i) { return sources[i]; });
        const auto site = detail.primary ? detail.primary->file_index : index;
        const auto span = detail.primary ? detail.primary->span : diagnostic.span;
        print_diagnostic(path(site), sources[site], compilation.files[site], { span, detail.message, diagnostic.severity }, report, code);
        print_notes(path(index), sources[index], file, binding, report);
        for (const auto& note : detail.related) {
            if (report) report->note(path(note.file_index), sources[note.file_index], compilation.files[note.file_index], note.span, note.message);
            const auto& starts = compilation.files[note.file_index].syntax.lexical.line_starts;
            const auto next = std::upper_bound(starts.begin(), starts.end(), note.span.offset);
            perrln("  ", os_c_str(path(note.file_index)), ":", next - starts.begin(), ":", note.span.offset - *(next - 1) + 1,
                   "  ", strvw(std::string_view(note.message)));
        }
    }
    return success;
}
