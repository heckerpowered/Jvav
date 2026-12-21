#include "toolchain.h"

#include <regex>

namespace jvav {
    json::object build_executable(const fs::path& root, const fs::path& output, strings command,
                                  bool debug, bool editor) {
        const auto linker = environment("JVAV_LINKER");
#ifdef _WIN32
        if (!debug && linker.empty()) {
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
#ifdef __linux__
        constexpr bool elf = true;
#else
        constexpr bool elf = false;
#endif
        auto object = output.parent_path() / object_name;
        if (object == output) object = output.parent_path() / "input.o";
        command.insert(command.end(), {"-c", "-o", utf8(object)});
        auto result = compiler_report(command, root, editor && debug, elf);
        strings link{utf8(object), "-o", utf8(output)};
#ifdef _WIN32
        if (debug) link.push_back("-Wl,/DEBUG");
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
#endif
        invoke(path_from(linker.empty() ? driver : linker), link, root);
#ifdef __APPLE__
        if (debug) invoke("/usr/bin/dsymutil", {utf8(output), "-o", utf8(output) + ".dSYM"}, root);
#endif
        return result;
    }
}
