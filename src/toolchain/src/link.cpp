#include "toolchain.h"
#include <build_display.h>

#include <algorithm>
#include <regex>

namespace jvav {
    json::object build_executable(const fs::path& root, const fs::path& output, strings command, bool debug, bool editor, std::string_view subsystem) {
        const auto linker = environment("JVAV_LINKER");
#ifdef _WIN32
        if (!debug && linker.empty()) {
            if (!subsystem.empty()) command.insert(command.end(), {"--subsystem", std::string(subsystem)});
            command.insert(command.end(), {"-o", utf8(output)});
            invoke(compiler(), command, root);
            return {};
        }
        constexpr auto driver = "clang.exe";
        constexpr auto object_name = "main.obj";
#else
        constexpr auto object_name = "main.o";
#ifdef __APPLE__
        constexpr auto driver = "/usr/bin/clang";
#else
        constexpr auto driver = "cc";
#endif
#endif
        build_display display;
        const auto mode = std::ranges::find_if(command, [](const auto& arg) { return arg.starts_with("--progress="); });
        display.plain = mode != command.end() && *mode == "--progress=plain";
        const bool show = display.plain || mode == command.end() || *mode == "--progress=compact";
        auto object = output.parent_path() / object_name;
        if (object == output) object = output.parent_path() / "input.o";
        command.insert(command.end(), {"-c", "-o", utf8(object)});
        const bool report_optimizations = editor && debug;
        constexpr bool external_link = true;
        auto result = compiler_report(command, root, report_optimizations, external_link);
        strings link{utf8(object), "-o", utf8(output)};
#ifdef _WIN32
        if (debug) link.push_back("-Wl,/DEBUG");
        // The host CRT still calls main, including for a GUI application.
        if (subsystem == "windows") link.push_back("-Wl,/SUBSYSTEM:WINDOWS,/ENTRY:mainCRTStartup");
        else if (subsystem == "console") link.push_back("-Wl,/SUBSYSTEM:CONSOLE");
#endif
#ifdef __linux__
        if (const auto* libraries = result.if_contains("jvavElfLibraries")) {
            static const std::regex flag("-l:?[a-zA-Z0-9_][a-zA-Z0-9_.+-]*");
            for (const auto& item : libraries->as_array()) {
                auto library = text(item);
                if (!std::regex_match(library, flag)) throw error(message(msg::lakers_link_option, library));
                link.push_back(std::move(library));
            }
        }
        link.push_back("-lm");
#elif defined(__APPLE__)
        // A framework can be used only through Objective-C runtime lookup.
        if (const auto* frameworks = result.if_contains("jvavMachOFrameworks")) {
            static const std::regex name("[a-zA-Z0-9_][a-zA-Z0-9_.+-]*");
            for (const auto& item : frameworks->as_array()) {
                const auto framework = text(item);
                if (!std::regex_match(framework, name)) throw error(message(msg::lakers_link_option, framework));
                link.push_back("-Wl,-needed_framework," + framework);
            }
        }
#endif
        int point = 96;
        try {
            if (show) display.report(point, "LINKING");
            invoke(path_from(linker.empty() ? driver : linker), link, root);
#ifdef __APPLE__
            if (debug) {
                point = 99;
                if (show) display.report(point, "DEBUG INFO");
                invoke("/usr/bin/dsymutil", {utf8(output), "-o", utf8(output) + ".dSYM"}, root);
            }
#endif
        } catch (...) {
            if (show) display.report(point, "FAILED");
            throw;
        }
        if (show) display.report(100, "BUILT");
        return result;
    }
}
