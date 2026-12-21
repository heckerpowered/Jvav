#include "windows_executable.h"
#include <code_generation/native_libraries.h>
#include <messages.h>

#include <llvm/ADT/SmallString.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Object/COFFImportFile.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/Path.h>
#include <llvm/Transforms/IPO/Internalize.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace mamba::codegen {
    namespace fs = std::filesystem;

    namespace {
        // The optional crash collector is registered before Jvav startup.
        // The CRT normally traverses these tables.
        void emit_registrations(llvm::Module& module, llvm::IRBuilder<>& ir, llvm::StringRef name, bool reverse) {
            auto* table = module.getNamedGlobal(name);
            if (!table) return;
            auto* entries = table->getInitializer();
            for (unsigned i = 0, n = entries->getNumOperands(); i < n; ++i) {
                auto* record = entries->getAggregateElement(reverse ? n - i - 1 : i);
                auto* callback = record->getAggregateElement(1u);
                ir.CreateCall(llvm::FunctionType::get(ir.getVoidTy(), false), callback);
            }
            table->eraseFromParent();
        }

        std::string linker(const language_pack& language) {
            if (auto* path = std::getenv("MAMBA_LLD_LINK"); path && *path) return path;
#ifdef _WIN32
            // The install directory can move after the release build.
            const auto executable = llvm::sys::fs::getMainExecutable("mamba.exe", nullptr);
            if (!executable.empty()) {
                llvm::SmallString<256> bundled(llvm::sys::path::parent_path(executable));
                llvm::sys::path::append(bundled, "lld-link.exe");
                if (llvm::sys::fs::is_regular_file(bundled)) return bundled.str().str();
            }
#endif
#ifdef MAMBA_LLD_LINK
            if (fs::is_regular_file(MAMBA_LLD_LINK)) return MAMBA_LLD_LINK;
#endif
            if (auto path = llvm::sys::findProgramByName("lld-link")) return *path;
            throw std::runtime_error(language(msg::windows_linker));
        }

        // Generate ordinary COFF import archives for the standard library's
        // Win32 calls. LLD selects only referenced members, even without an SDK.
        std::string system_imports(const fs::path& directory, const std::string& dll,
            std::initializer_list<const char*> names) {
            std::vector<llvm::object::COFFShortExport> exports;
            for (auto* name : names) exports.emplace_back().Name = name;
            const auto path = (directory / (dll + ".lib")).string();
            if (auto error = llvm::object::writeImportLibrary(dll + ".dll", path, exports,
                    llvm::COFF::IMAGE_FILE_MACHINE_AMD64, false))
                throw std::runtime_error(llvm::toString(std::move(error)));
            return path;
        }

        struct link_directory {
            fs::path path;

            explicit link_directory(const fs::path& output) {
                llvm::SmallString<256> temporary;
                const auto prefix = (fs::absolute(output).parent_path() / ".mamba-link").string();
                if (auto error = llvm::sys::fs::createUniqueDirectory(prefix, temporary))
                    throw std::system_error(error);
                path = temporary.str().str();
            }

            ~link_directory() {
                std::error_code ignored;
                fs::remove_all(path, ignored);
            }
        };
    }

    void prepare_windows_executable(llvm::Module& module, const language_pack& language) {
        auto* main = module.getFunction("main");
        if (!main || main->isDeclaration() || !main->arg_empty() || main->isVarArg() ||
            !(main->getReturnType()->isVoidTy() || main->getReturnType()->isIntegerTy(32)))
            throw std::invalid_argument(language(msg::windows_entry));

        auto& context = module.getContext();
        auto* entry = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(context), false),
            llvm::GlobalValue::ExternalLinkage, ".jvav.entry", module);
        entry->setDoesNotReturn();
        llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
        emit_registrations(module, ir, "llvm.global_ctors", false);
        llvm::Value* status = ir.CreateCall(main);
        if (status->getType()->isVoidTy()) status = ir.getInt32(0);
        emit_registrations(module, ir, "llvm.global_dtors", true);
        auto exit = module.getOrInsertFunction("ExitProcess", ir.getVoidTy(), ir.getInt32Ty());
        ir.CreateCall(exit, { status })->setDoesNotReturn();
        ir.CreateUnreachable();

        // Keep the entry and explicit exports. LLVM can now remove unreachable
        // standard library functions before selecting target instructions.
        llvm::internalizeModule(module, [entry](const llvm::GlobalValue& value) {
            return &value == entry || value.hasDLLExportStorageClass();
        });
    }

    void link_windows_executable(llvm::ArrayRef<char> object, std::string_view output,
        std::span<const std::string> libraries, const language_pack& language) {
        const auto driver = linker(language);
        const link_directory work(output);
        const auto input = work.path / "program.obj";
        const auto image = work.path / "program.exe";
        std::ofstream file;
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file.open(input, std::ios::binary);
        file.write(object.data(), object.size());
        file.close();

        std::vector<std::string> command{
            driver, "/machine:x64", "/subsystem:console", "/entry:.jvav.entry", "/nodefaultlib",
            "/opt:ref", "/opt:icf", "/out:" + image.string(), input.string(),
            system_imports(work.path, "KERNEL32", {
                "ExitProcess", "GetStdHandle", "GetConsoleMode", "ReadFile", "WriteFile", "GetLastError",
                "VirtualAlloc", "VirtualFree", "MultiByteToWideChar", "CreateFileW", "GetFileType",
                "GetFileSizeEx", "CreateFileMappingW", "MapViewOfFile", "UnmapViewOfFile", "CloseHandle",
                "GetModuleHandleW", "GetProcAddress", "GetCurrentProcess", "LoadLibraryExW", "FreeLibrary",
                "SetHandleInformation", "GetEnvironmentVariableW", "GetSystemTimeAsFileTime",
                "GetCurrentProcessId", "GetCurrentThreadId", "CreateEventW", "SetEvent",
                "CreateThread", "WaitForSingleObject", "SetUnhandledExceptionFilter"
            }),
            system_imports(work.path, "WS2_32", {
                "WSAStartup", "WSACleanup", "WSAGetLastError", "WSASocketW", "connect", "bind", "listen",
                "getsockname", "accept", "send", "recv", "shutdown", "closesocket"
            }),
            system_imports(work.path, "BCRYPT", { "BCryptGenRandom" })
        };
        // /nodefaultlib also disables .drectve requests. Honor explicit user
        // libraries as positional inputs without pulling in a default CRT.
        for (const auto& library : libraries) command.push_back(coff_library_name(library));
        std::vector<llvm::StringRef> args(command.begin(), command.end());
        if (llvm::sys::ExecuteAndWait(driver, args) != 0)
            throw std::runtime_error(language(msg::windows_link_failed, std::string(output)));
        fs::rename(image, output);
    }
}
