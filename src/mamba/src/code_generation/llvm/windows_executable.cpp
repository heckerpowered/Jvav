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
            const char* image;
            bool kernel;
            std::initializer_list<const char*> symbols;
        };
        constexpr windows_library system_libraries[] = {
#include <windows_imports.inc>
        };

        std::string system_imports(const fs::path& directory, llvm::COFF::MachineTypes machine, const std::string& image, std::initializer_list<const char*> names) {
            std::vector<llvm::object::COFFShortExport> exports;
            exports.reserve(names.size());
            for (const auto* name : names) exports.emplace_back().Name = name;
            const auto path = (directory / coff_library_name(image)).string();
            if (auto error = llvm::object::writeImportLibrary(image, path, exports, machine, false))
                throw std::runtime_error(llvm::toString(std::move(error)));
            return path;
        }
    }

    void append_windows_inputs(std::vector<std::string>& command, const fs::path& directory, const llvm::Triple& target, std::span<const std::string> libraries, bool driver, std::string_view subsystem) {
        const bool arm = target.isAArch64();
        const auto machine = arm ? llvm::COFF::IMAGE_FILE_MACHINE_ARM64 : llvm::COFF::IMAGE_FILE_MACHINE_AMD64;
        command.insert(command.end(), {arm ? "/machine:arm64" : "/machine:x64", "/nodefaultlib", "/opt:ref", "/opt:icf"});
        std::set<std::string, std::less<>> requested;
        if (driver) {
            // LLD defaults to /tsaware even for drivers. Windows can reject such images with ERROR_INVALID_ADDRESS.
            command.insert(command.end(), {"/driver", "/subsystem:native", "/entry:DriverEntry", "/tsaware:no", "/fixed:no", "/dynamicbase", "/nxcompat", "/release"});
        } else {
            command.insert(command.end(), {subsystem == "windows" ? "/subsystem:windows" : "/subsystem:console", "/entry:.jvav.entry"});
            requested = {"KERNEL32.DLL", "KERNELBASE.DLL", "USER32.DLL", "NTDLL.DLL", "WS2_32.DLL", "BCRYPT.DLL", "SHELL32.DLL"};
        }
        for (const auto& library : libraries)
            if (coff_import_image(library)) requested.insert(llvm::StringRef(library).upper());
        std::set<std::string, std::less<>> imports;
        for (const auto& [image, kernel, symbols] : system_libraries) {
            if (kernel != driver || !requested.contains(image)) continue;
            command.push_back(system_imports(directory, machine, image, symbols));
            imports.insert(image);
        }
        // /nodefaultlib also disables .drectve requests. Honor explicit user
        // libraries, but don't search the host for a DLL import we just supplied.
        for (const auto& library : libraries) {
            const llvm::StringRef image(library);
            if (coff_import_image(library) && imports.contains(image.upper())) continue;
            command.push_back(coff_library_name(library));
        }
    }
}
