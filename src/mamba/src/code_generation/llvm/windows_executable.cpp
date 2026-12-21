#include "executable.h"
#include <code_generation/native_libraries.h>

#include <llvm/Object/COFFImportFile.h>
#include <llvm/Support/Path.h>

#include <algorithm>
#include <filesystem>
#include <stdexcept>

namespace mamba::codegen {
    namespace fs = std::filesystem;

    namespace {
        // Generate ordinary COFF import archives for the standard library's
        // Win32 calls. LLD selects only referenced members, even without an SDK.
        std::string system_imports(const fs::path& directory, llvm::COFF::MachineTypes machine, const std::string& dll, std::initializer_list<const char*> names) {
            std::vector<llvm::object::COFFShortExport> exports;
            for (auto* name : names) exports.emplace_back().Name = name;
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
        const std::string imports[] = {
            system_imports(directory, machine, "KERNEL32", {
                "ExitProcess", "GetStdHandle", "GetConsoleMode", "ReadFile", "WriteFile", "GetLastError",
                "VirtualAlloc", "VirtualFree", "MultiByteToWideChar", "CreateFileW", "GetFileType",
                "GetFileSizeEx", "CreateFileMappingW", "MapViewOfFile", "UnmapViewOfFile", "CloseHandle",
                "GetModuleHandleW", "GetProcAddress", "GetCurrentProcess", "LoadLibraryExW", "FreeLibrary",
                "SetHandleInformation", "GetEnvironmentVariableW", "GetSystemTimeAsFileTime",
                "GetCurrentProcessId", "GetCurrentThreadId", "CreateEventW", "SetEvent",
                "CreateThread", "WaitForSingleObject", "SetUnhandledExceptionFilter"
            }),
            system_imports(directory, machine, "WS2_32", {
                "WSAStartup", "WSACleanup", "WSAGetLastError", "WSASocketW", "connect", "bind", "listen",
                "getsockname", "accept", "send", "recv", "shutdown", "closesocket"
            }),
            system_imports(directory, machine, "BCRYPT", { "BCryptGenRandom" })
        };
        command.insert(command.end(), std::begin(imports), std::end(imports));
        // /nodefaultlib also disables .drectve requests. Honor explicit user
        // libraries, but don't search the host for a DLL import we just supplied.
        for (const auto& library : libraries) {
            const auto name = coff_library_name(library);
            if (llvm::StringRef(library).ends_with_insensitive(".dll") && std::ranges::any_of(imports, [&](const auto& path) {
                return llvm::sys::path::filename(path).equals_insensitive(name);
            })) continue;
            command.push_back(name);
        }
    }
}
