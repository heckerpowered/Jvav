#include "executable.h"
#include <code_generation/native_libraries.h>

#include <llvm/ADT/StringRef.h>
#include <llvm/Object/COFFImportFile.h>

#include <filesystem>
#include <initializer_list>
#include <set>
#include <stdexcept>

namespace mamba::codegen {
    namespace fs = std::filesystem;

    namespace {
        // Only bundled declarations enter this index. Compatibility modules
        // and compiler-generated calls can use a DLL without an explicit import.
        struct windows_library {
            const char* dll;
            std::initializer_list<const char*> symbols;
        };
        constexpr windows_library system_libraries[] = {
#include <windows_imports.inc>
        };

        std::string system_imports(const fs::path& directory, llvm::COFF::MachineTypes machine, const std::string& dll, std::initializer_list<const char*> names) {
            std::vector<llvm::object::COFFShortExport> exports;
            exports.reserve(names.size());
            for (const auto* name : names) exports.emplace_back().Name = name;
            const auto path = (directory / (dll + ".lib")).string();
            if (auto error = llvm::object::writeImportLibrary(dll + ".dll", path, exports, machine, false))
                throw std::runtime_error(llvm::toString(std::move(error)));
            return path;
        }
    }

    void append_windows_inputs(std::vector<std::string>& command, const fs::path& directory, const llvm::Triple& target, std::span<const std::string> libraries) {
        const bool arm = target.isAArch64();
        const auto machine = arm ? llvm::COFF::IMAGE_FILE_MACHINE_ARM64 : llvm::COFF::IMAGE_FILE_MACHINE_AMD64;
        command.insert(command.end(), {
            arm ? "/machine:arm64" : "/machine:x64", "/subsystem:console", "/entry:.jvav.entry",
            "/nodefaultlib", "/opt:ref", "/opt:icf"
        });
        std::set<std::string, std::less<>> requested{"KERNEL32", "KERNELBASE", "USER32", "NTDLL", "WS2_32", "BCRYPT", "SHELL32"};
        for (const auto& library : libraries) {
            const llvm::StringRef image(library);
            if (image.ends_with_insensitive(".dll")) requested.insert(image.drop_back(4).upper());
        }
        std::set<std::string, std::less<>> imports;
        for (const auto& [dll, symbols] : system_libraries) {
            if (!requested.contains(dll)) continue;
            command.push_back(system_imports(directory, machine, dll, symbols));
            imports.insert(dll);
        }
        // /nodefaultlib also disables .drectve requests. Honor explicit user
        // libraries, but don't search the host for a DLL import we just supplied.
        for (const auto& library : libraries) {
            const llvm::StringRef image(library);
            if (image.ends_with_insensitive(".dll") && imports.contains(image.drop_back(4).upper())) continue;
            command.push_back(coff_library_name(library));
        }
    }
}
