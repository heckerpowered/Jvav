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

#include <algorithm>
#include <fstream>
#include <set>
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
            "posix_spawn", "posix_spawn_file_actions_init", "posix_spawn_file_actions_destroy",
            "posix_spawn_file_actions_adddup2", "posix_spawn_file_actions_addchdir_np", "waitpid", "kill", "sigaction",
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

        struct system_exports {
            std::string_view platform;
            std::string_view library;
            std::initializer_list<const char*> functions;
        };

        auto system_functions(std::string_view platform, std::string_view library) {
            static const system_exports exports[] = {
#include "system_imports.inc"
            };
            std::set<std::string> names;
            for (const auto& entry : exports) {
                if (entry.platform == platform && entry.library == library)
                    names.insert(entry.functions.begin(), entry.functions.end());
            }
            // Keep the original desktop ABI available to handwritten extern declarations.
            if (platform == "darwin" || library == "libc.so.6")
                names.insert(std::begin(libc_functions), std::end(libc_functions));
            if (platform == "darwin") names.insert("_NSGetEnviron");
            if (library == "libSystem.dylib") names.insert("sysctlbyname");
            if (library == "libc.so.6" || library == "libc.so") names.insert("getauxval");
            if (platform == "darwin" || library == "libdl.so.2")
                names.insert(std::begin(loader_functions), std::end(loader_functions));
            if (platform == "darwin" || library == "libm.so.6") {
                for (auto name : math_functions) {
                    names.insert(name);
                    names.insert(std::string(name) + "f");
                }
            }
            if (library == "libc.so.6") names.insert({"__libc_start_main", "__errno_location", "__stack_chk_fail"});
            if (library == "libc.so") names.insert({"__errno", "__stack_chk_fail"});
            return names;
        }

        void write_libsystem(const fs::path& path, const std::string& arch, bool ios) {
            const auto target = arch + (ios ? "-ios" : "-macos");
            std::ofstream file;
            file.exceptions(std::ios::failbit | std::ios::badbit);
            file.open(path);
            file << "--- !tapi-tbd\n"
                 << "tbd-version: 4\n"
                 << "targets: [ " << target << " ]\n"
                 << "install-name: '/usr/lib/libSystem.B.dylib'\n"
                 << "exports:\n"
                 << "  - targets: [ " << target << " ]\n"
                 << "    symbols: [ dyld_stub_binder, ___error, ___stack_chk_fail, ___stack_chk_guard, ___chkstk_darwin";
            // The dispatch primitives used by std.concurrency.sync are outside the POSIX headers.
            if (!ios) file << ", _dispatch_semaphore_create, _dispatch_semaphore_wait, _dispatch_semaphore_signal, _dispatch_time, _dispatch_release";
            for (const auto& name : system_functions(ios ? "ios" : "darwin", "libSystem.dylib")) file << ", _" << name;
            file << " ]\n...\n";
            file.close();
        }

        void write_elf_stub(const fs::path& directory, const llvm::Triple& target, const char* library) {
            llvm::ifs::IFSStub stub;
            stub.Target.Arch = target.isAArch64() ? llvm::ELF::EM_AARCH64 : llvm::ELF::EM_X86_64;
            stub.Target.BitWidth = llvm::ifs::IFSBitWidthType::IFS64;
            stub.Target.Endianness = llvm::ifs::IFSEndiannessType::Little;
            stub.SoName = library;
            for (const auto& name : system_functions(target.isAndroid() ? "android" : "linux", library))
                stub.Symbols.emplace_back(name).Type = llvm::ifs::IFSSymbolType::Func;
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
                    ldr w0, [sp]
                    add x1, sp, #8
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
                movl (%rsp), %edi
                leaq 8(%rsp), %rsi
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

    void append_posix_inputs(std::vector<std::string>& command, const fs::path& directory, const std::string& output_name, llvm::TargetMachine& target, llvm::ArrayRef<char> object, std::span<const std::string> libraries, const language_pack& language) {
        const auto& triple = target.getTargetTriple();
        const bool arm = triple.isAArch64();
        if (triple.isOSDarwin()) {
            const bool ios = triple.isiOS();
            const auto arch = arm ? "arm64" : "x86_64";
            const auto deployment = triple.getOSVersion().getAsString();
            write_libsystem(directory / "libSystem.tbd", arch, ios);
            command.insert(command.end(), {"-arch", arch, "-platform_version", ios ? "ios" : "macos", deployment, deployment,
                "-Z", "-L" + directory.string(), "-lSystem", "-dead_strip", "-adhoc_codesign"});
            if (ios) command.insert(command.end(), {"-dylib", "-install_name", "@rpath/" + output_name});
            for (const auto& library : libraries) {
                const auto option = macho_library_option(library);
                if (option != "-lSystem") command.push_back(option);
            }
            return;
        }

        if (triple.isAndroid()) {
            command.insert(command.end(), {"-m", arm ? "aarch64linux" : "elf_x86_64", "-shared", "-soname", output_name,
                "-z", "defs", "-z", "noexecstack", "-z", "max-page-size=16384", "--gc-sections", "--no-dependent-libraries",
                "-L" + directory.string(), "--as-needed"});
            for (auto library : {"libc.so", "libm.so", "libdl.so", "liblog.so", "libandroid.so"}) {
                write_elf_stub(directory, triple, library);
                command.push_back(std::string("-l:") + library);
            }
            for (const auto& library : libraries) {
                auto option = elf_library_option(library);
                if (std::find(command.begin(), command.end(), option) == command.end()) command.push_back(option);
            }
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
        for (auto library : {"libc.so.6", "libm.so.6", "libdl.so.2"})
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
