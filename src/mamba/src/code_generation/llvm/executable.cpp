#include "executable.h"
#include <messages.h>

#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Process.h>
#include <llvm/Support/Program.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/IPO/Internalize.h>

#ifdef MAMBA_HAS_LLD
#include <lld/Common/Driver.h>
#include <mutex>
LLD_HAS_DRIVER(coff)
LLD_HAS_DRIVER(elf)
LLD_HAS_DRIVER(macho)
#endif

#include <fstream>
#include <optional>
#include <stdexcept>

namespace mamba::codegen {
    namespace fs = std::filesystem;

    namespace {
        // Stage on the output filesystem. A failed link must leave an existing
        // executable intact, including when the linker writes a partial image.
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

        int run_linker(const std::vector<std::string>& command, bool windows, const language_pack& language) {
            std::optional<std::string> driver;
            if (windows) driver = llvm::sys::Process::GetEnv("MAMBA_LLD_LINK");
#ifdef MAMBA_HAS_LLD
            if (!driver || driver->empty()) {
                // LLD's command-line state is process-wide, even across flavors.
                static std::mutex mutex;
                const std::lock_guard lock(mutex);
                static bool reusable = true;
                if (!reusable) throw std::runtime_error(language(msg::lld_restart));
                const lld::DriverDef drivers[] = {
                    {lld::WinLink, &lld::coff::link}, {lld::Gnu, &lld::elf::link}, {lld::Darwin, &lld::macho::link}
                };
                std::vector<const char*> args;
                for (const auto& arg : command) args.push_back(arg.c_str());
                const auto result = lld::lldMain(args, llvm::outs(), llvm::errs(), drivers);
                reusable = result.canRunAgain;
                if (!reusable) throw std::runtime_error(language(msg::lld_restart));
                return result.retCode;
            }
#else
#ifdef MAMBA_LLD_LINK
            if (windows && (!driver || driver->empty()) && fs::is_regular_file(MAMBA_LLD_LINK)) driver = MAMBA_LLD_LINK;
#endif
            if (!driver || driver->empty()) {
                auto path = llvm::sys::findProgramByName(command.front());
                if (!path && windows) throw std::runtime_error(language(msg::windows_linker));
                if (!path) throw std::runtime_error(language(msg::lld_missing, command.front()));
                driver = *path;
            }
#endif
            std::vector<llvm::StringRef> args(command.begin(), command.end());
            args.front() = *driver;
            std::string error;
            const auto status = llvm::sys::ExecuteAndWait(*driver, args, std::nullopt, {}, 0, 0, &error);
            if (!error.empty()) throw std::runtime_error(*driver + ": " + error);
            return status;
        }
    }

    void prepare_executable(llvm::Module& module, const language_pack& language) {
        const llvm::Triple triple(module.getTargetTriple());
        if (triple.isUEFI()) {
            auto* main = module.getFunction("efi_main");
            if (!main || main->isDeclaration() || main->arg_size() != 2 || main->isVarArg() ||
                !main->getArg(0)->getType()->isPointerTy() || !main->getArg(1)->getType()->isPointerTy() ||
                !main->getReturnType()->isIntegerTy(64))
                throw std::invalid_argument(language(msg::uefi_entry));
            auto& context = module.getContext();
            auto* entry = llvm::Function::Create(main->getFunctionType(), llvm::GlobalValue::ExternalLinkage, ".jvav.entry", module);
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
            emit_registrations(module, ir, "llvm.global_ctors", false);
            // A PC-relative application might otherwise have no relocation directory.
            // Keep the firmware entry address relocatable even with LTO and section GC.
            auto* address = new llvm::GlobalVariable(module, main->getType(), true, llvm::GlobalValue::InternalLinkage, main, ".jvav.efi.entry_address");
            auto* call = ir.CreateLoad(main->getType(), address, true);
            auto* status = ir.CreateCall(main->getFunctionType(), call, {entry->getArg(0), entry->getArg(1)});
            emit_registrations(module, ir, "llvm.global_dtors", true);
            ir.CreateRet(status);
            llvm::internalizeModule(module, [entry](const llvm::GlobalValue& value) { return &value == entry; });
            return;
        }
        const bool windows = triple.isOSWindows();
        auto* main = module.getFunction("main");
        const bool process_arguments = !windows && main && main->arg_size() == 2 &&
            main->getArg(0)->getType()->isIntegerTy(32) && main->getArg(1)->getType()->isPointerTy();
        if (!main || main->isDeclaration() || (!main->arg_empty() && !process_arguments) || main->isVarArg() ||
            !(main->getReturnType()->isVoidTy() || main->getReturnType()->isIntegerTy(32)))
            throw std::invalid_argument(language(windows ? msg::windows_entry : msg::posix_entry));

        // Keep calls from Jvav to main directed at its original body. Only the
        // process entry owns startup and cleanup, on all three platforms.
        auto& context = module.getContext();
        if (!windows) main->setName(".jvav.user.main");
        auto* result = windows ? llvm::Type::getVoidTy(context) : llvm::Type::getInt32Ty(context);
        auto* entry = llvm::Function::Create(llvm::FunctionType::get(result, main->getFunctionType()->params(), false), llvm::GlobalValue::ExternalLinkage, windows ? ".jvav.entry" : "main", module);
        llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
        emit_registrations(module, ir, "llvm.global_ctors", false);
        llvm::SmallVector<llvm::Value*, 2> arguments;
        for (auto& arg : entry->args()) arguments.push_back(&arg);
        llvm::Value* status = ir.CreateCall(main, arguments);
        if (status->getType()->isVoidTy()) status = ir.getInt32(0);
        emit_registrations(module, ir, "llvm.global_dtors", true);
        if (windows) {
            entry->setDoesNotReturn();
            auto exit = module.getOrInsertFunction("ExitProcess", ir.getVoidTy(), ir.getInt32Ty());
            ir.CreateCall(exit, {status})->setDoesNotReturn();
            ir.CreateUnreachable();
        } else {
            ir.CreateRet(status);
        }
        llvm::internalizeModule(module, [entry](const llvm::GlobalValue& value) {
            return &value == entry || value.hasDLLExportStorageClass();
        });
    }

    void link_executable(llvm::TargetMachine& target, llvm::ArrayRef<char> object, std::string_view output, std::span<const std::string> libraries, const language_pack& language) {
        const auto& triple = target.getTargetTriple();
        const bool windows = triple.isOSWindows() || triple.isUEFI();
        const link_directory work(output);
        const auto input = work.path / (windows ? "program.obj" : "program.o");
        const auto image = work.path / (windows ? "program.exe" : "program");
        std::ofstream file;
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file.open(input, std::ios::binary);
        file.write(object.data(), object.size());
        file.close();

        std::vector<std::string> command;
        if (windows) {
            command = {"lld-link", "/out:" + image.string(), input.string()};
            if (triple.isUEFI()) {
                if (!libraries.empty()) throw std::invalid_argument(language(msg::uefi_entry));
                command.insert(command.end(), {triple.isAArch64() ? "/machine:arm64" : "/machine:x64", "/subsystem:efi_application",
                    "/entry:.jvav.entry", "/nodefaultlib", "/opt:ref", "/opt:icf", "/fixed:no", "/base:0"});
            } else append_windows_inputs(command, work.path, triple, libraries);
        } else {
            command = {triple.isOSLinux() ? "ld.lld" : "ld64.lld", "-o", image.string(), input.string()};
            append_posix_inputs(command, work.path, fs::path(output).filename().string(), target, object, libraries, language);
        }
        if (run_linker(command, windows, language) != 0) {
            if (triple.isOSWindows()) throw std::runtime_error(language(msg::windows_link_failed, std::string(output)));
            throw std::runtime_error(language(msg::posix_link_failed, triple.str(), std::string(output)));
        }
        fs::rename(image, output);
    }
}
