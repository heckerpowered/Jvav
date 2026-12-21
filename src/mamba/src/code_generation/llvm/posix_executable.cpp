#include "executable.h"
#include <code_generation/llvm/constant_time.h>
#include <code_generation/native_libraries.h>

#include <llvm/BinaryFormat/ELF.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/InterfaceStub/ELFObjHandler.h>
#include <llvm/InterfaceStub/IFSStub.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <fstream>
#include <stdexcept>

namespace mamba::codegen {
    namespace fs = std::filesystem;

    namespace {
        // Describe only known system exports. An unknown import must still
        // fail at link time instead of becoming an unchecked runtime lookup.
        constexpr const char* libc_functions[] = {
            "abort", "exit", "_exit", "atexit", "malloc", "free", "calloc", "realloc", "aligned_alloc",
            "posix_memalign", "memcpy", "memset", "memmove", "memcmp", "memchr", "bzero", "bcmp",
            "strlen", "strnlen", "strcmp", "strncmp", "strchr", "strstr", "strcpy", "strncpy", "strdup",
            "puts", "putchar", "getchar", "printf", "fprintf", "sprintf", "snprintf", "vprintf", "vsnprintf",
            "fopen", "fclose", "fread", "fwrite", "fflush", "fputs", "perror", "strerror", "qsort", "bsearch",
            "abs", "labs", "llabs", "atoi", "strtol", "strtoul", "strtoll", "strtoull", "strtod", "getenv",
            "getpid", "getppid", "getentropy", "getrlimit", "setrlimit", "clock_gettime", "time", "sleep",
            "read", "write", "open", "close", "mmap", "munmap", "mprotect", "poll", "socket", "connect",
            "send", "recv", "bind", "listen", "accept", "shutdown", "getsockname", "getaddrinfo", "freeaddrinfo"
        };
        constexpr const char* math_functions[] = {
            "floor", "ceil", "trunc", "round", "fmod", "remainder", "sqrt", "cbrt", "hypot", "exp", "exp2",
            "expm1", "log", "log2", "log10", "log1p", "sin", "cos", "tan", "asin", "acos", "atan", "atan2",
            "sinh", "cosh", "tanh", "asinh", "acosh", "atanh", "copysign", "nextafter", "fma", "pow", "fabs",
            "fmin", "fmax", "ldexp", "frexp", "modf", "nearbyint", "rint"
        };
        constexpr const char* loader_functions[] = {"dlopen", "dlsym", "dlclose", "dlerror"};

        void write_libsystem(const fs::path& path, const char* arch) {
            std::ofstream file;
            file.exceptions(std::ios::failbit | std::ios::badbit);
            file.open(path);
            file << "--- !tapi-tbd\n"
                 << "tbd-version: 4\n"
                 << "targets: [ " << arch << "-macos ]\n"
                 << "install-name: '/usr/lib/libSystem.B.dylib'\n"
                 << "exports:\n"
                 << "  - targets: [ " << arch << "-macos ]\n"
                 << "    symbols: [ dyld_stub_binder, ___error, ___stack_chk_fail, ___stack_chk_guard, ___chkstk_darwin";
            for (auto name : libc_functions) file << ", _" << name;
            for (auto name : loader_functions) file << ", _" << name;
            for (auto name : math_functions) file << ", _" << name << ", _" << name << "f";
            file << " ]\n...\n";
            file.close();
        }

        enum class linux_library { libc, libm, libdl };

        void write_elf_stub(const fs::path& directory, const llvm::Triple& target, linux_library library) {
            llvm::ifs::IFSStub stub;
            stub.Target.Arch = target.isAArch64() ? llvm::ELF::EM_AARCH64 : llvm::ELF::EM_X86_64;
            stub.Target.BitWidth = llvm::ifs::IFSBitWidthType::IFS64;
            stub.Target.Endianness = llvm::ifs::IFSEndiannessType::Little;
            auto add = [&](std::string name) {
                stub.Symbols.emplace_back(std::move(name)).Type = llvm::ifs::IFSSymbolType::Func;
            };
            switch (library) {
                case linux_library::libc:
                    stub.SoName = "libc.so.6";
                    add("__libc_start_main");
                    add("__errno_location");
                    add("__stack_chk_fail");
                    for (auto name : libc_functions) add(name);
                    break;
                case linux_library::libm:
                    stub.SoName = "libm.so.6";
                    for (auto name : math_functions) {
                        add(name);
                        add(std::string(name) + "f");
                    }
                    break;
                case linux_library::libdl:
                    stub.SoName = "libdl.so.2";
                    for (auto name : loader_functions) add(name);
                    break;
            }
            const auto path = directory / *stub.SoName;
            if (auto error = llvm::ifs::writeBinaryStub(path.string(), stub))
                throw std::runtime_error(llvm::toString(std::move(error)));
        }

        bool needs_linux_runtime(llvm::ArrayRef<char> bytes) {
            // Inspect after code generation, which can introduce library calls.
            llvm::MemoryBufferRef buffer(llvm::StringRef(bytes.data(), bytes.size()), "program.o");
            auto object = llvm::object::ObjectFile::createObjectFile(buffer);
            if (!object) throw std::runtime_error(llvm::toString(object.takeError()));
            for (const auto& symbol : (*object)->symbols()) {
                auto flags = symbol.getFlags();
                if (!flags) throw std::runtime_error(llvm::toString(flags.takeError()));
                if (!(*flags & llvm::object::SymbolRef::SF_Undefined)) continue;
                auto name = symbol.getName();
                if (!name) throw std::runtime_error(llvm::toString(name.takeError()));
                if (!name->empty() && *name != "_GLOBAL_OFFSET_TABLE_") return true;
            }
            return false;
        }

        // The kernel enters with a stack, not a C call frame. Static programs
        // call the Jvav wrapper and terminate the process with exit_group.
        // Hosted programs forward argc, argv, the loader finalizer and the
        // original stack to glibc, which initializes libc and flushes stdio.
        llvm::StringRef linux_entry(bool arm, bool hosted) {
            if (arm) {
                if (!hosted) return R"(
                    bl main
                    mov x8, #94
                    svc #0
                    brk #0
                )";
                return R"(
                    mov x29, xzr
                    mov x30, xzr
                    mov x5, x0
                    mov x6, sp
                    ldr x1, [sp]
                    add x2, sp, #8
                    mov x3, xzr
                    mov x4, xzr
                    adrp x0, main
                    add x0, x0, :lo12:main
                    bl __libc_start_main
                    brk #0
                )";
            }
            if (!hosted) return R"(
                andq $-16, %rsp
                call main
                movl %eax, %edi
                movl $231, %eax
                syscall
                ud2
            )";
            return R"(
                xorl %ebp, %ebp
                movq %rdx, %r9
                movq (%rsp), %rsi
                leaq 8(%rsp), %rdx
                movq %rsp, %rax
                andq $-16, %rsp
                subq $8, %rsp
                pushq %rax
                xorl %ecx, %ecx
                xorl %r8d, %r8d
                leaq main(%rip), %rdi
                call __libc_start_main@PLT
                ud2
            )";
        }

        void write_linux_start(const fs::path& path, llvm::TargetMachine& target, bool hosted, const language_pack& language) {
            llvm::LLVMContext context;
            llvm::Module startup("jvav.start", context);
#if LLVM_VERSION_MAJOR >= 21
            startup.setTargetTriple(target.getTargetTriple());
#else
            startup.setTargetTriple(target.getTargetTriple().str());
#endif
            startup.setDataLayout(target.createDataLayout());
            startup.appendModuleInlineAsm(llvm::StringRef(".text\n.globl _start\n.type _start,%function\n_start:"));
            startup.appendModuleInlineAsm(linux_entry(target.getTargetTriple().isAArch64(), hosted));
            startup.appendModuleInlineAsm(llvm::StringRef(".size _start, .-_start"));
            std::error_code error;
            llvm::raw_fd_ostream output(path.string(), error);
            if (error) throw std::system_error(error);
            run_object_passes(startup, target, output, language);
            output.close();
            if (output.has_error()) {
                error = output.error();
                output.clear_error();
                throw std::system_error(error);
            }
        }
    }

    void append_posix_inputs(std::vector<std::string>& command, const fs::path& directory, llvm::TargetMachine& target, llvm::ArrayRef<char> object, std::span<const std::string> libraries, const language_pack& language) {
        const auto& triple = target.getTargetTriple();
        const bool arm = triple.isAArch64();
        if (triple.isMacOSX()) {
            const auto arch = arm ? "arm64" : "x86_64";
            write_libsystem(directory / "libSystem.tbd", arch);
            command.insert(command.end(), {"-arch", arch, "-platform_version", "macos", "11.0", "11.0",
                "-Z", "-L" + directory.string(), "-lSystem", "-dead_strip", "-adhoc_codesign"});
            for (const auto& library : libraries) command.push_back(macho_library_option(library));
            return;
        }

        const bool hosted = !libraries.empty() || needs_linux_runtime(object);
        const auto start = directory / "start.o";
        write_linux_start(start, target, hosted, language);
        command.insert(command.end(), {"-m", arm ? "aarch64linux" : "elf_x86_64", "-e", "_start", start.string(),
            "--gc-sections", "--no-dependent-libraries", "-z", "noexecstack"});
        if (!hosted) {
            command.push_back("-static");
            return;
        }
        for (auto library : {linux_library::libc, linux_library::libm, linux_library::libdl})
            write_elf_stub(directory, triple, library);
        const auto loader = arm ? "/lib/ld-linux-aarch64.so.1" : "/lib64/ld-linux-x86-64.so.2";
        command.insert(command.end(), {"-pie", "--dynamic-linker", loader, "-L" + directory.string(), "--as-needed",
            "-l:libc.so.6", "-l:libm.so.6", "-l:libdl.so.2"});
        for (const auto& library : libraries) {
            if (library == "c" || library == "m" || library == "dl" ||
                library == "libc.so" || library == "libm.so" || library == "libdl.so") continue;
            command.push_back(elf_library_option(library));
        }
    }
}
