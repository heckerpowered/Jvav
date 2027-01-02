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

    void prepare_executable(llvm::Module& module, const language_pack& language, bool driver) {
        const llvm::Triple triple(module.getTargetTriple());
        if (triple.isOSUnknown() && triple.isOSBinFormatELF()) {
            // The platform supplies the entry ABI and owns the initialization tables.
            auto* entry = module.getFunction("_start");
            if (!entry || entry->isDeclaration() || entry->hasLocalLinkage())
                throw std::invalid_argument(language(msg::freestanding_entry));
            llvm::internalizeModule(module, [entry](const llvm::GlobalValue& value) { return &value == entry; });
            return;
        }
        if (driver) {
            auto* entry = module.getFunction("DriverEntry");
            if (!entry || entry->isDeclaration() || entry->isVarArg() || entry->arg_size() != 2 ||
                !entry->getArg(0)->getType()->isPointerTy() || !entry->getArg(1)->getType()->isPointerTy() ||
                !entry->getReturnType()->isIntegerTy(32))
                throw std::invalid_argument(language(msg::driver_entry));
            // The loader has no process exit hook. Never drop an actual destructor.
            if (auto* table = module.getNamedGlobal("llvm.global_dtors"); table && table->getInitializer()->getNumOperands())
                throw std::invalid_argument(language(msg::driver_entry));
            entry->setName(".jvav.driver");
            auto* start = llvm::Function::Create(entry->getFunctionType(), llvm::GlobalValue::ExternalLinkage, "DriverEntry", module);
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(module.getContext(), "entry", start));
            emit_registrations(module, ir, "llvm.global_ctors", false);
            // Keep a base relocation even for a completely PC-relative driver.
            auto* address = new llvm::GlobalVariable(module, entry->getType(), true, llvm::GlobalValue::InternalLinkage, entry, ".jvav.driver.address");
            auto* target = ir.CreateLoad(entry->getType(), address, true);
            ir.CreateRet(ir.CreateCall(entry->getFunctionType(), target, {start->getArg(0), start->getArg(1)}));
            llvm::internalizeModule(module, [start](const llvm::GlobalValue& value) {
                return &value == start || value.hasDLLExportStorageClass();
            });
            return;
        }
        if (triple.isUEFI()) {
            auto* main = module.getFunction("efi_main");
            if (!main || main->isDeclaration() || main->arg_size() != 2 || main->isVarArg() ||
                !main->getArg(0)->getType()->isPointerTy() || !main->getArg(1)->getType()->isPointerTy() ||
                !main->getReturnType()->isIntegerTy(64))
                throw std::invalid_argument(language(msg::uefi_entry));
            if (triple.getArch() == llvm::Triple::x86_64) {
                // The x64 COFF prologue probes large frames (including an IDT)
                // before subtracting RAX from RSP. Firmware provides no CRT.
                // Start at the caller's SP, preserve RAX and touch each page.
                module.appendModuleInlineAsm(std::string(R"(
.pushsection .text$chkstk,"xr",discard,__chkstk
.globl __chkstk
__chkstk:
    leaq 8(%rsp), %r11
    movq %rax, %r10
1:  cmpq $4096, %r10
    jbe 2f
    subq $4096, %r11
    testb $0, (%r11)
    subq $4096, %r10
    jmp 1b
2:  subq %r10, %r11
    testb $0, (%r11)
    retq
.popsection
)"));
            }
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
        // The x86 COFF backend can reference _fltused after IR optimization.
        // Our process entry links without the CRT. A common definition
        // leaves an explicit definition from a linked library in control.
        if (windows && triple.isX86() && !module.getNamedValue("_fltused"))
            new llvm::GlobalVariable(module, ir.getInt32Ty(), false, llvm::GlobalValue::CommonLinkage, ir.getInt32(0), "_fltused");
    }

    void link_executable(llvm::TargetMachine& target, std::span<const module_bytes> objects, std::string_view output, std::span<const std::string> libraries, const language_pack& language, bool driver, const native_options& options) {
        const auto& triple = target.getTargetTriple();
        const bool windows = triple.isOSWindows() || triple.isUEFI();
        const link_directory work(output);
        const auto image = work.path / (windows ? "program.exe" : "program");
        std::vector<std::string> command;
        if (windows) command = {"lld-link", "/out:" + image.string()};
        else if (triple.isOSUnknown()) command = {"ld.lld", "-static", "--gc-sections", "-o", image.string()};
        else command = {triple.isOSLinux() ? "ld.lld" : "ld64.lld", "-o", image.string()};

        for (std::size_t i = 0; i < objects.size(); ++i) {
            const auto name = i ? "part" + std::to_string(i) : "program";
            const auto input = work.path / (name + (windows ? ".obj" : ".o"));
            std::ofstream file;
            file.exceptions(std::ios::failbit | std::ios::badbit);
            file.open(input, std::ios::binary);
            file.write(objects[i].data(), objects[i].size());
            file.close();
            command.push_back(input.string());
        }

        if (windows) {
            if (triple.isUEFI()) {
                if (!libraries.empty()) throw std::invalid_argument(language(msg::uefi_entry));
                command.insert(command.end(), {triple.isAArch64() ? "/machine:arm64" : "/machine:x64", "/subsystem:efi_application",
                    "/entry:.jvav.entry", "/nodefaultlib", "/opt:ref", "/opt:icf", "/fixed:no", "/base:0"});
            } else append_windows_inputs(command, work.path, triple, libraries, driver, options.subsystem);
        } else if (triple.isOSUnknown() && triple.isOSBinFormatELF()) {
            if (!libraries.empty()) throw std::invalid_argument(language(msg::freestanding_entry));
            if (options.custom_layout()) {
                auto script = fs::path(options.linker_script);
                if (!options.layout.empty()) {
                    script = work.path / "layout.ld";
                    std::ofstream stream;
                    stream.exceptions(std::ios::badbit | std::ios::failbit);
                    stream.open(script, std::ios::binary);
                    stream << options.layout;
                    stream.close();
                }
                // Let ENTRY select the start symbol. Missing entries must
                // fail the build instead of publishing an ELF with entry 0.
                command.insert(command.end(), {"--fatal-warnings", "-L", fs::absolute(script).parent_path().string(), "-T", script.string()});
            } else command.insert(command.end(), {"-e", "_start"});
        } else {
            append_posix_inputs(command, work.path, fs::path(output).filename().string(), target, objects, libraries, language);
        }
        if (run_linker(command, windows, language) != 0) {
            if (triple.isOSWindows()) throw std::runtime_error(language(msg::windows_link_failed, std::string(output)));
            throw std::runtime_error(language(msg::posix_link_failed, triple.str(), std::string(output)));
        }
        fs::rename(image, output);
    }
}
