#pragma once

#include <string>
#include <string_view>

namespace mamba::codegen {
    // An image name identifies an import. An explicit .lib may instead
    // contain a static definition and must keep ordinary symbol references.
    inline bool coff_import_image(std::string_view name) {
        if (name.size() < 4) return false;
        auto extension = std::string(name.substr(name.size() - 4));
        for (auto& c : extension) {
            if ('A' <= c && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return extension == ".dll" || extension == ".exe" || extension == ".sys";
    }

    inline std::string coff_library_name(std::string_view name) {
        if (coff_import_image(name)) return std::string(name.substr(0, name.size() - 4)) + ".lib";
        return std::string(name);
    }

    // Both native backends encode the same request in the target object.
    inline std::string coff_library_option(std::string_view name) {
        return "/DEFAULTLIB:" + coff_library_name(name);
    }

    inline std::string macho_library_option(std::string_view name) {
        const auto dot = name.rfind('.');
        if (name.starts_with("lib") && dot > 3 && (name.ends_with(".dylib") || name.ends_with(".a")))
            name = name.substr(3, dot - 3);
        return std::string("-l").append(name);
    }

    // GNU linkers that ignore .deplibs need an explicit driver argument.
    inline std::string elf_library_option(std::string_view name) {
        const bool filename = name.ends_with(".a") || name.ends_with(".so") || name.contains(".so.");
        return std::string(filename ? "-l:" : "-l").append(name);
    }
}
