# LLVM backend

Use the LLVM backend to inspect intermediate representation, compile a native object file or [build an executable](#native-executables) for the host or another target.

## Build requirements

The examples use a [source build](../CONTRIBUTING.md#build-from-source). In an extracted toolchain, use `bin/mamba` for the compiler.

By default, CMake looks for LLVM using `llvm-config --cmakedir` and its package search paths. Set `LLVM_DIR` to the directory containing `LLVMConfig.cmake` to select a specific installation. If CMake cannot find LLVM or you set `MAMBA_ENABLE_LLVM=OFF`, the options `--emit-llvm` and `-c` are unavailable. The front end, language server, [JVM and .NET backends](managed.md) and [Jvav-defined machine targets](../src/stdlib/intrinsic/README.md#native-aarch64-objects) work independently of LLVM.

For [mixed C++ builds](#mixed-c-builds), install the matching Clang development libraries and `clang++`. CMake looks for `ClangConfig.cmake` alongside the LLVM package. Use `Clang_DIR` for a separate installation of the same version or `MAMBA_ENABLE_CLANG=OFF` to omit C++ support. At runtime, set `MAMBA_CLANGXX` to an absolute executable path to override the configured driver. Mamba falls back to `clang++` on `PATH` if the configured driver is absent.

## Integer widths

The front end and language server accept `bitint(N)` and `ubitint(N)` for positive widths through 8,388,608 bits, the maximum of [LLVM IntegerType](https://llvm.org/doxygen/classllvm_1_1IntegerType.html). This range also applies to widths supplied by template arguments. Arithmetic retains the declared width. For example, adding one to the maximum `ubitint(65536)` produces zero.

This limit describes the IR type. Compiling operations on very wide values can require substantial memory and time. On AArch64, object emission uses LLVM's DAG path for integers wider than 128 bits to avoid deep recursive instruction selection at `-O0`. This preserves the declared width and debug information. The [managed backends](managed.md) and the machine description language have separate restrictions on run-time integers and register sizes.

On AArch64 and x86-64, the LLVM backend can expand a wide integer multiplied by a zero-extended word into 64-bit limb products. For example, `x * (word as ubitint(1024))` qualifies when `x` is a `ubitint(1024)` and `word` is a `uint64`. Either operand can supply the word. The result keeps the low 1024 bits. This optimization applies to user code and library code at widths from 256 through 8192 bits in multiples of 64. [Constant-time functions](#constant-time-functions) use a separate lowering path.

At `-O2` and `-O3` on the same targets, the backend also recognizes `x * x` when both operands refer to the same value after optimization. It accumulates one output word at a time, counting each off-diagonal product twice. The result width must be a multiple of 64 from 1024 through 8192 bits. For a zero-extended input, the original width must also be a multiple of 64 and at least 512 bits. This rewrite skips `constant_time` functions.

On AArch64 at `-O2` and `-O3`, `x * y + z` and `z + x * y` can accumulate eight output words at a time. The product must feed just that addition in the same basic block. The result width ranges from 1024 through 8192 bits. Each factor must have at least 512 bits before zero extension, all widths must be multiples of 64, and the product of the two input word counts must be at most 4096. A multiply by a single word uses the packed rows described above. For results of at least 2048 bits with multiple uses, the backend can add the accumulator to the first row before adding the other row.

For complete products in these multiply-adds and squares, the AArch64 backend can use one Karatsuba step. The two input widths must match, be multiples of 128 from 3072 through 4096 bits, and be half the result width. These optimizations skip `constant_time` functions and dedicated cryptographic primitives.

For a `ubitint(1024)` input, `x * x` keeps the low 1024 bits. Widen before multiplying to retain the full square.

```jvav
fun square(x: ubitint(1024)): ubitint(2048) {
    val wide = x as ubitint(2048)
    return wide * wide
}
```

On AArch64 and x86-64 at `-O2` and `-O3`, a short loop that repeatedly calls the same in-place square can become one counted call. The backend looks for adjacent identical calls after loop unrolling and a switch with existing fixed-width square implementations. It reuses the selected case and its successful span length check. If the selector comes from memory, the backend reloads it between iterations so a write through an alias can change the selected width. Other widths keep the original dispatch. The single-call interface remains available and shares the same implementation. This optimization skips `constant_time` functions and dedicated cryptographic primitives.

On AArch64 at `-O2` and `-O3`, the backend can shorten the carry chain in `(a + (b << 64) + c) >> 64`. When it can prove that an operand of the first addition has a zero low word, it adds the other two operands first and adds the aligned term after the logical shift. That last addition wraps at the narrower width. When the shifted result feeds the next iteration and the initial value also has a zero high word, the loop can carry one fewer word. The addition before the shift still uses the full width. This applies to multiples of 64 from 1024 through 8192 bits and skips `constant_time` functions.

The same targets and optimization levels can also split a chain such as `(a + b + c + d + e) >> 64` into blocks of 12 words to reduce register pressure. The backend looks for a logical shift by one word after a single-use chain of at least four additions in the same basic block. The width must be a multiple of 64 from 2048 through 8192 bits. Each block passes its carry to the next block. The final sum wraps at the original width before the shift. The rewrite skips `constant_time` functions.

When emitting AArch64 objects at `-O2` and `-O3`, the backend also checks register allocation in single-block loops with at least twelve 64-bit `ADCS` instructions. If a spill slot carries one word from an addition to the next iteration, a temporary register may be free from the producing addition through the next consuming addition. In that case the backend moves the initial load to the entry edge and the final store to the exit edge. The register remains available for unrelated work between the consumer and producer. The loop needs a dedicated entry and exit, and the slot must have exactly one load and one store in the loop.

In loops where this succeeds, the backend can issue independent integer multiplies and loads earlier without changing the order of the carry-dependent additions. These changes apply to ordinary user and library code. They skip functions with debug subprograms, `constant_time` functions and dedicated cryptographic primitives. Inspect the object disassembly to see the changes. The emitted LLVM IR precedes register allocation.

## Binary floating-point formats

`bitfloat(N, E)` uses one sign bit, E exponent bits and N − E − 1 stored fraction bits. Mamba accepts 4 through 2,097,152 total bits and 2 through min(60, N − 2) exponent bits. The upper width reserves space for 4N-bit integer intermediates. A target must support both the stored type and the operations on those intermediates. Very large specializations can exhaust compiler or target resources.

| Type | Equivalent spelling | Lowering |
| --- | --- | --- |
| `bitfloat(16)` | `bitfloat(16, 5)` | Software |
| `bitfloat(16, 8)` | bfloat16 layout | Software |
| `bitfloat(32)` | `float` | LLVM `float` |
| `bitfloat(64)` | `double` | LLVM `double` |
| `bitfloat(128)` | `bitfloat(128, 15)` | Software |

The driver includes [the software implementation](../src/stdlib/math/bitfloat.jvav) automatically. Its storage is a record containing a single `ubitint(N)`. Use explicit serialization for interchange. The record follows the target's integer alignment and record calling convention, including any padding. It does not promise a platform C floating-point ABI.

## Command line

| Command | Result |
| --- | --- |
| `build/mamba main.jvav math.jvav` | Run front-end analysis and report diagnostics. |
| `build/mamba main.jvav -o app` | Build and link a native executable for the host. |
| `build/mamba --target aarch64_linux main.jvav -o app` | Build and link a Linux ARM64 executable. |
| `build/mamba --target x86_64_windows main.jvav -o main.exe` | Build a Windows x64 console executable with Jvav startup and LLD. |
| `build/mamba main.jvav math.cpp -o app` | Build and link a mixed executable for the host. |
| `build/mamba --target x86_64_windows Calculator.jvav math.cppm -o calculator.exe` | Cross-compile a mixed executable with MinGW-w64. |
| `build/mamba --emit-llvm main.jvav math.jvav -o app.ll` | Emit one module as textual LLVM IR. |
| `build/mamba --emit-llvm main.jvav -o -` | Write IR to standard output and diagnostics to standard error. |
| `build/mamba -c main.jvav math.jvav -o app.o` | Emit a relocatable object file for the host platform. |
| `build/mamba -g -O0 -c --project . -o app.o` | Emit a project object with source locations, parameters and local variables for debugging. |
| `build/mamba -c --target x86_64_windows main.jvav -o app.obj` | Emit a Windows x64 COFF object from any supported host. |
| `build/mamba -c --target aarch64_linux --cpu-feature sve sum.jvav -o sum.o` | Enable SVE for an AArch64 ELF object. |

With `-c` or `--emit-llvm`, omitting `-o` writes to the current directory using the first input file's name with the extension replaced by `.o` or `.ll`. Place filenames that begin with a hyphen after `--`. The driver replaces an existing regular output file only after successful generation. It refuses to overwrite an input file.

Named arguments and defaults use the full function signature. For example, a call to `resize(width: 800)` with a default height of `width * 9 / 16` passes both `800` and `450`. A runtime default can call a function generated in the declaring module. After linking the input modules, the compiler gives these functions internal linkage. A foreign caller must supply every runtime argument. Changing a default does not update existing callers that folded its value. Recompile callers when defaults change.

The `-c` option stops at the object file. Supply an entry point appropriate for the target platform. The backend emits a process entry wrapper for a [Jvav `main` that can propagate exceptions](#exception-propagation) and for POSIX applications importing [`std.system.command_line`](../src/stdlib/README.md#command-line-arguments). For example, link a macOS program with `clang app.o -o app`. The object includes the Jvav code it needs. The platform linker still supplies the normal process startup.

Use `-g` with `-c` or `--emit-llvm` to include debug information for the input files. Pair it with `-O0` for source stepping. Optimizations can remove variables or combine several source statements. On macOS, run `dsymutil app -o app.dSYM` after linking while the object file is still available. The [VS Code extension](../src/vscode/README.md#run-and-debug) performs these steps for F5.

For native `-g -O0` builds, select a Jvav exception breakpoint in LLDB before running the program.

| Stop condition | LLDB command |
| --- | --- |
| Uncaught exception | `breakpoint set -r '^__jvav_debug_uncaught_' -K false` |
| Entry into a matching catch handler | `breakpoint set -r '^__jvav_debug_catch_' -K false` |
| Any throw or failed check | `breakpoint set -r '^__jvav_debug_(throw\|check)_' -K false` |
| Failed runtime check | `breakpoint set -r '^__jvav_debug_check_' -K false` |

The uncaught breakpoint maps a synthetic frame to the source expression after propagation, including across suspended tasks. To inspect live locals, stop at the throw and select its caller frame. The hooks do not capture stacks or trigger traps without a debugger.

By default the compiler emits sites for all four commands. Set `MAMBA_DEBUG_EXCEPTIONS` on the compiler process to `uncaught`, `caught`, `all`, `runtime` or `none` to emit only the requested sites. This also avoids extra locations for ordinary line breakpoints on the same expression. Optimized builds and builds without `-g` omit the hooks and site tracking.

The `caught` hook maps to the selected `catch` keyword after the binding and any guard have succeeded. It covers explicit handlers in statements, expressions and function bodies. A guard that fails or throws never reaches the hook. Compiler-generated cleanup, `try?` and `try!` have no catch site. A direct protected access that reports a fault also counts as a failed runtime check at the access expression.

For protected memory accesses on macOS or Linux, load the [Jvav stop hook](../src/vscode/jvav_faults.py) with `command script import /absolute/path/to/jvav_faults.py` after creating the executable target and before launching it. CodeLLDB does this automatically for Jvav launches. The hook uses file addresses from the executable's recovery tables, so it can recognize the exact instructions across load slides. On macOS it lets Darwin deliver [BSD signals for bad accesses](https://lldb.llvm.org/use/settings.html#platform-plugin-darwin-ignored-exceptions). Both signals still stop by default. The [stop hook](https://lldb.llvm.org/use/tutorials/extending-target-stop-hooks.html) votes to continue only for a listed instruction and signal pair. The native handler retains responsibility for accepting the fault.

For debugger integration, set `MAMBA_DEBUG_OPTIMIZATIONS=1` on the compiler process and use `-g` with a file output. After successful emission, Mamba writes a JSON object to stdout. For example, `{"jvavDebugOptimizations":{"/src/main.jvav":{"5":"inline"}}}` records an inlined call on line 5. Paths are absolute and lines start at 1. Explicit inlining takes precedence over `optimized`, which covers loop batching and instructions removed during IR optimization. The report excludes machine-level changes and locations without source lines. With `-o -`, stdout remains reserved for the generated code.

Both `-c` and `--emit-llvm` accept `--target`. Choose `aarch64` or `x86_64` to keep the host operating system, or append `_darwin`, `_linux` or `_windows`. LLVM must include the requested target. The selection also determines which platform sources enter the program. Link with a toolchain and libraries for the target. For example, `x86_64-w64-mingw32-clang app.obj -o app.exe` links the Windows object for [hello.jvav](../src/mamba/tests/machine/hello.jvav).

[Instruction statements](../src/stdlib/intrinsic/README.md#instruction-statements) use the selected architecture. Repeat `--cpu-feature` to enable several extensions. The compiler checks the native operands and encodings before publishing either IR or an object. A function made entirely of instructions ending in a control transfer owns the ABI, including any stack adjustment and the return.

## Vulkan shaders

Use `--emit-spirv vertex`, `--emit-spirv fragment` or `--emit-spirv compute` with an LLVM-enabled Mamba build. Mamba checks the Jvav source, translates the selected function and its helpers to GLSL 450, then runs [Shaderc's glslc](https://github.com/google/shaderc/blob/main/glslc/README.asciidoc) for Vulkan 1.0. Install `glslc` on PATH or set `MAMBA_GLSLC` to its executable path. No GPU or Vulkan driver is needed for compilation.

### Vertex and fragment pair

Save both functions in `Color.jvav`. Supply two four-component floating-point vertex attributes, clip-space position at location 0 and color at location 1. The vertex stage passes color to the fragment stage through location 0. The fragment writes the first color attachment.

```jvav
import std.vulkan

fun vertex() {
    vertex_position(shader_input(0, 0), shader_input(0, 1), shader_input(0, 2), shader_input(0, 3))
    shader_output(0, shader_input(1, 0), shader_input(1, 1), shader_input(1, 2), shader_input(1, 3))
}

fun fragment() {
    shader_output(0, shader_input(0, 0), shader_input(0, 1), shader_input(0, 2), shader_input(0, 3))
}
```

```sh
build/mamba --emit-spirv vertex --entry vertex --shader-f32 Color.jvav -o color.vert.spv
build/mamba --emit-spirv fragment --entry fragment --shader-f32 Color.jvav -o color.frag.spv
```

`--entry` selects a parameterless Jvav function returning `void`. It defaults to `main`. Use `pName = "main"` for each emitted Vulkan pipeline stage. Provide different output paths when compiling several stages from one file. The default file name replaces the source extension with `.spv`. Use `-o -` to write binary output to stdout.

Stage interfaces use 32-bit floating-point vectors. By default, runtime `double` expressions use double precision and may require the Vulkan [shaderFloat64 feature](https://docs.vulkan.org/spec/latest/chapters/features.html). With `--shader-f32`, runtime floating-point values use single precision and may round differently. The Jvav front end still folds constants at source precision.

### Compute

Save the following function in `Increment.jvav`. Bind a writable storage buffer at set 0, binding 0. Each workgroup contains one invocation. Dispatch `(N, 1, 1)` groups for a buffer of at least N unsigned 32-bit elements.

```jvav
import std.vulkan

fun main() {
    val i = global_id(0)
    buffer_write(0, i, buffer_read(0, i) + 1 as uint32)
}
```

```sh
build/mamba --emit-spirv compute Increment.jvav -o increment.comp.spv
```

### Supported shader operations

| Stage | Operations in [std.vulkan](../src/stdlib/vulkan/shader.jvav) |
| --- | --- |
| Vertex | `vertex_index()`, `instance_index()`, `vertex_position(x, y, z, w)` |
| Vertex and fragment | `shader_input(location, component)`, `shader_output(location, x, y, z, w)` |
| Fragment | `frag_coord(component)`, `sample_2d(binding, u, v, component)` with a combined image sampler in set 0 |
| Compute | `global_id(axis)`, `buffer_read(binding, index)`, `buffer_write(binding, index, value)` with std430 storage buffers in set 0 |

Locations, components, axes and bindings must be nonnegative `int` constants. Components range from 0 through 3 and axes from 0 through 2. Vertex shaders must write a position on every path. Mamba checks for a position write in the call graph. The application must match interfaces, respect device limits, synchronize accesses and keep buffer indices in range.

The initial subset supports `bool`, `int`, `uint32`, `double`, local variables, scalar arithmetic, conditionals, loops and nonrecursive functions with positional arguments. Place stage writes in void functions. Enclose shader-only files in `#if target.vulkan` and `#endif`. File-level runtime initializers, host calls, pointers, managed storage, exceptions and CPU instructions are unavailable. Use `-O0`, `-O1` through `-O3` or `-Os`/`-Oz` to select Shaderc's unoptimized, performance or size modes.

## Native crash dumps

For a crash you can reproduce, use the LLVM-enabled Mamba driver to launch your executable under a native debugger. This works with an existing executable. The debugger prints each available thread's backtrace and registers, then requests a memory dump. Pass application arguments after the executable.

```sh
mamba --run-with-crash-dump ./app
```

Run from a private, writable directory. Mamba creates a fresh `jvav-crash-<number>` directory there. A capture leaves `memory.core` on Linux or macOS and `memory.dmp` on Windows. An empty directory is removed on normal exit. A capture produces a failing command status. If capture is interrupted, the file may be incomplete. Check the debugger's diagnostics.

To print a report again, pass the matching executable and an uncompressed local dump. This mode opens the saved state without launching the program.

```sh
mamba --crash-report ./app ./jvav-crash-12345/memory.core
```

| Host | Required debugger on PATH | Live capture |
| --- | --- | --- |
| Windows | CDB from Debugging Tools for Windows | Second-chance exception commands print stacks and registers and request a [full-memory minidump](https://learn.microsoft.com/en-us/windows-hardware/drivers/debuggercmds/-dump--create-dump-file-) with `/mA`. |
| Linux | GDB | Stops on SIGSEGV, SIGILL, SIGBUS, SIGFPE, SIGABRT or SIGSYS. [Core generation](https://sourceware.org/gdb/current/onlinedocs/gdb.html/Core-File-Generation.html) respects the default mapping exclusions. |
| macOS | LLDB with Python support and `process save-core --style full` | Runs LLDB's on-crash commands and reads each thread's [register sets](https://lldb.llvm.org/python_api/lldb.SBFrame.html) from its top frame. |

Debugger stops can change program behavior. In particular GDB can stop before the application handles a signal. Use this mode for diagnosis. For source locations, build with `-g` and keep the executable and matching symbols, including any PDB or dSYM. Inlining and damaged stacks can limit the available frames.

### Enable collection without a debugger

For an unattended program, compile the executable's main module once with `--crash-dump`. It enables native collection at startup and requests frame pointers and asynchronous unwind tables for generated functions with compiler-managed frames. The option is off by default. It supports hosted 64-bit LLVM objects, IR, Windows executables and linked mixed C++ programs. Leave it off for libraries and unloadable plugins because it changes process-wide state.

```sh
# Linux or macOS
mamba -g -O0 --crash-dump -c main.jvav -o app.o
cc app.o -o app

# Windows x64, including cross-compilation
mamba --crash-dump --target x86_64_windows main.jvav -o app.exe
```

* **Windows** loads the system copy of DbgHelp at startup. An unhandled exception signals a dedicated [MiniDumpWriteDump](https://learn.microsoft.com/en-us/windows/win32/api/minidumpapiset/nf-minidumpapiset-minidumpwritedump) worker. It requests accessible memory, the memory map, thread information and the original fault context. The output is `%LOCALAPPDATA%\jvav-crash-<pid>-<start-time>.dmp` with hexadecimal identifiers. An existing file is never overwritten. The filter waits up to 60 seconds. Severe corruption, a later filter replacement, an attached debugger or immediate process termination can prevent capture. Use the debugger commands above for interactive diagnosis.
* **Linux and macOS** raise the process's soft core size limit to its existing hard limit. The kernel owns signal handling, dump routing, filenames and memory coverage. System policy, storage availability, file permissions and resource limits can prevent or truncate a dump. On [Linux](https://man7.org/linux/man-pages/man5/core.5.html) check `/proc/sys/kernel/core_pattern` and the configured collector. On macOS check `sysctl kern.corefile kern.coredump`. Mamba leaves system settings unchanged.

The unattended mode saves native state for later inspection with `--crash-report`. It does not require a debugger on the deployed machine. Neither mode can guarantee a dump after a forced kill, power loss or disk failure.

**Protect crash data.** Memory, registers and debugger output can contain credentials, private user data and other sensitive information. Allow enough disk space, restrict access to the files and review them before sharing.

## Native executables

Use `mamba main.jvav -o app` for the host. Add `--target` to select the operating system and architecture. For desktop executables use a global parameterless `main()` returning `int` or `void`. Import `std.system.command_line` and call `try arguments()` inside it to read the process arguments. POSIX executables also accept a native `main(argc: int, argv: view char8**)`. The program returns the integer result or zero for `void`. Executable builds default to `-O2`. With no output path or format, `mamba main.jvav` only checks the source.

| System | x64 | ARM64 | Output |
| --- | --- | --- | --- |
| Windows | `x86_64_windows` | `aarch64_windows` | PE console program |
| Linux | `x86_64_linux` | `aarch64_linux` | ELF executable |
| macOS | `x86_64_darwin` | `aarch64_darwin` | Mach-O executable |
| Android | `x86_64_android` | `aarch64_android` | ELF shared library |
| iOS / iPadOS device | — | `aarch64_ios` | Mach-O dynamic library |
| UEFI | `x86_64_uefi` | `aarch64_uefi` | PE32+ EFI application |

See [native sysroots](native-sysroots.md) for the generated header modules, sample programs and platform limits.

For example, build [hello.jvav](../src/mamba/tests/machine/hello.jvav) for three different machines from a single installation.

```sh
mamba --target aarch64_windows src/mamba/tests/machine/hello.jvav -o hello.exe
mamba --target x86_64_linux src/mamba/tests/machine/hello.jvav -o hello-linux
mamba --target aarch64_darwin src/mamba/tests/machine/hello.jvav -o hello-macos
```

Mamba generates target code with LLVM and stages the object and linked image beside the destination. It replaces the output only after the linker succeeds. Use `-c` to link separately when a program needs a custom SDK, startup files or third-party libraries. Cross-compiling foreign headers still requires the target headers. [Mixed C++ builds](#mixed-c-builds) use their own driver and target selection.

KDJ embeds the [LLVM LLD](https://lld.llvm.org/) drivers in Mamba. A source build without those libraries looks for `ld.lld`, `ld64.lld` or `lld-link` on `PATH`. Keep LLVM and LLD versions aligned. See [building KDJ](kdj.md#build-from-source) for configuration.

### Linux

Mamba emits an architecture-specific `_start` and checks the generated ELF object's undefined symbols. Programs that use only Jvav code and direct system calls link statically. Their entry calls the Jvav startup wrapper, then passes the result to `exit_group`.

Programs with system imports use the target's glibc loader and `__libc_start_main`. Mamba writes temporary ELF interface stubs for known functions in `libc.so.6`, `libm.so.6` and `libdl.so.2`. The target machine must provide the loader and the imported symbols. The stubs contain no implementations. Use `-c` and a target toolchain for additional libraries, other C runtimes or versioned symbol requirements.

### macOS

Pure Jvav object files target macOS 11.0 by default, both for native builds and for explicit Darwin targets. When linking these objects with Clang, the final executable can have a higher deployment target.

Mamba links a Mach-O executable for macOS 11 or newer and requests an ad hoc signature from LLD. The target supplies the actual libraries. A build without an Apple SDK uses temporary text-based stubs for the supported system exports, including the [framework symbols used by the macOS UI host](../src/stdlib/system/darwin/frameworks.tsv).

For a framework link, the built-in linker uses the SDK directory specified by `SDKROOT`, or the macOS SDK found at compiler configuration time if it is still available for a macOS target. Additional frameworks and exports require a matching SDK. For a framework outside the SDK, emit an object with `-c` and supply the framework search directory with `-F` at the final link.

### Windows executables

Choose the [PE subsystem](windows-sysroot.md#choose-the-application-subsystem) with `--subsystem console` (default) or `--subsystem windows` (GUI). Both use the Jvav startup entry and the same source-level `main`.

The [Windows sysroot](windows-sysroot.md) supplies Jvav declarations grouped by their [source headers](../src/stdlib/system/windows/headers/). The original Kernel32, User32 and Ntdll modules remain available. Mamba generates import libraries for the selected architecture from the bundled declarations, so the examples need neither a Windows SDK nor MinGW. Set `MAMBA_LLD_LINK` to an absolute executable path to override the embedded COFF driver.

The entry point initializes globals, calls the global parameterless `main`, runs cleanup and calls `ExitProcess`. An `int` result becomes the process status and a `void` result yields zero. Executables default to `-O2`, remove unreachable definitions and omit debug information. Explicit optimization levels still apply.

This path links without a default C runtime. Supply any additional import libraries requested by the program in the linker's search path. For debugging or code that needs a platform runtime, use `-c` and link the object with the appropriate toolchain. The `-c` and `--emit-llvm` formats retain their externally visible functions and normal constructor tables. Mixed C++ builds use their C++ driver.

## Import C headers

A native Mamba build can ask an external Clang to read C headers. This path works with `-DMAMBA_ENABLE_CLANG=OFF`. It needs LLVM for native output and the `clang` executable at build time. The separate mixed C++ feature below still uses the optional Clang libraries. On macOS the driver defaults to `/usr/bin/clang` to use the selected SDK. Elsewhere it searches `PATH` for `clang`. Set `MAMBA_CLANG` to choose another Clang executable with JSON AST support.

Save this macOS example as `main.jvav`.

```jvav
import C "unistd.h"
import C "stdio.h"

fun main(): int {
    val process: pid_t = getpid()
    discard printf(c"pid=%d\n", process)
    return 0
}
```

```sh
build/mamba -c main.jvav -o main.o
clang main.o -o app
./app
```

For a local declaration such as `int twice(int value);` in `api.h`, use `import C "./api.h"` and call `twice(21)`. The driver first checks paths relative to the importing source. Absolute paths are supported. For remaining names, Clang applies its forced-include search rules. Pass `-I`, `-D` and `-U` for include directories and preprocessor definitions. Link the implementation separately, for example `clang main.o api.c -o app`. Headers supply declarations only. To request a native library, use either of the following forms.

```jvav
import C "sqlite3.h" link "sqlite3"
```

```jvav
import C "sqlite3.h"
link "sqlite3"
```

A standalone link directive can appear anywhere among the imports. Place all directives before declarations and statements. The compiler combines these requests with static native imports in first-seen order, keeping each exact library name once. Library names follow the filename rules for static native imports below. Header search paths and linker search paths are independent. When invoking a linker that ignores library metadata, pass the library explicitly, for example `cc main.o -lsqlite3 -o app`.

On Mach-O targets use the `.framework` suffix to request a framework by name.

```jvav
link "AppKit.framework"
link "Foundation.framework"
```

These directives add link dependencies without importing headers. Use [Objective-C imports](#objective-c-header-imports-on-macos) to bind declarations from the SDK. When linking an object yourself, pass `-Wl,-needed_framework,AppKit` to Clang if the program looks up classes by name and has no direct symbol reference to keep the framework loaded.

The driver includes the selected headers in source order in one GNU C17 translation unit, removes repeated paths, and reads Clang's JSON AST and macro definitions. All header imports share the `C` namespace. Names such as `C.getpid` are also available unqualified in an importing source. The driver generates bindings on demand for identifiers present in the program. A cross build needs target headers available to the external driver.

Supported declarations include external prototypes with fixed or variadic arguments, integer types up to 64 bits, `_Bool`, `double`, multi-level pointers, scalar aliases, incomplete structures, ordinary named and typedef structs, and fixed-size scalar array fields. A C `const char *` becomes `view char*`. Simple signed 32-bit integer literals from object macros and representable enumeration constants can be used as constants. The caller is responsible for the C API's preconditions.

C allows a structure tag and a function to share a name. The function keeps its name. For the structure, Mamba uses an available typedef for the value type. For example, with `import C "mach/mach_time.h"`, declare `var info = mach_timebase_info_data_t(0, 0)` and call `mach_timebase_info(&info)`. The pointer typedef `mach_timebase_info_t` still names a pointer. Without a usable value typedef, the structure is named `struct_<tag>` with trailing underscores added as needed to avoid collisions.

### Calls checked at the import boundary

A scalar call such as `getpid()` needs no `unsafe` block. For selected system APIs Mamba also checks the declaration's origin, its C prototype and the arguments at each direct call. These checks work in both the compiler and the editor. A local declaration with the same name, a handwritten `extern` or an indirect call receives no such exemption.

| System API | What Mamba can check |
| --- | --- |
| `mach_timebase_info`, `clock_gettime`, `clock_getres` | The output pointer addresses one live, writable local of the exact type with suitable alignment. |
| `gettimeofday`, `time` | The same output check applies. Pass `null` for the timezone. `time` also accepts `null` instead of an output address. |
| `read`, `write` | A fixed local byte array covers the entire requested range from the given offset. `read` needs writable storage. `write` can also use a narrow C string literal, including its terminator. |
| `puts`, `strlen`, `strcmp` | Each string is a narrow C string literal. |
| `printf` | A literal format matches the count and promoted types of the arguments. Each `%s` argument is a narrow C string literal. |

The checked subset of `printf` includes `%%`, `%c`, `%s`, standard integer and floating-point conversions, numeric widths and precisions, and integer lengths `hh`, `h`, `l`, `ll` and `z`. For example, `%u` takes a `uint32` and `%zu` takes a target-sized unsigned integer. Dynamic formats, `*` widths, `%n`, raw strings of unknown length and other unverified calls still require `unsafe`. System headers and supported prototypes vary by target. Check return values for operating system errors as usual.

### C structures and callbacks

A C forward declaration imports as an incomplete Jvav structure. Pointer depth is preserved even if a later header completes the structure. For example, the C type `sqlite3 *` becomes `sqlite3*` and `sqlite3 **` becomes `sqlite3**`. Pass the address of a writable pointer to an output parameter.

```jvav
import C "sqlite3.h" link "sqlite3"

fun main(): int {
    var db: sqlite3* = null
    unsafe {
        val status = sqlite3_open(c":memory:", &db)
        if (db != null) {
            val closed = sqlite3_close(db)
            if (status == SQLITE_OK) return closed
        }
        return status
    }
}
```

A C function parameter can be a pointer to a nonvariadic function with a prototype, either written directly or named by a typedef. Callback arguments and results must fit the native scalar or pointer ABI. Pass a named function or a closure without captures. For example, with `import C "stdlib.h"`, a writable fixed array `data` and a comparison function `compare`, an unsafe block can call `qsort(&data[0] as void*, data.length, sizeof(data[0])) { a, b -> compare(a, b) }`.

Unsupported declarations are omitted and a reference can produce an undeclared-name diagnostic. These include complex numbers, bit fields, packed or recursive structs, unions, nested function pointers, globals, inline definitions, function-like macros, Objective-C APIs and C++ templates. Headers are parsed as C. The [regression test](../src/mamba/tests/machine/c_headers.py) exercises local and macOS SDK calls.

## Objective-C header imports on macOS

Use `import objc <Foundation/Foundation.h>` for a framework or `import objc "./Model.h"` for a project header. The compiler and language server use the active Apple developer toolchain's libclang and macOS SDK. Building these tools with Objective-C support requires `clang-c/Index.h`. Set `MAMBA_CLANG_C_INCLUDE` to its include root if CMake cannot find it.

```jvav
import objc <Foundation/Foundation.h>

fun main(): int {
    try {
        unsafe {
            val text = NSString.stringWithUTF8String(c"Hello")
            val key = NSString.stringWithUTF8String(c"title")
            val dict = NSMutableDictionary.dictionary()
            dict.setObject(text.substringFromIndex(2), forKey: key)
        }
        return 0
    } catch {
        return 1
    }
}
```

Use a host check or pass `-o` with an executable path. Mamba generates a separate ARC translation unit, sends the selected messages through Clang and links the frameworks. No handwritten adapter is needed. Object references share a retained result. A nil object result raises `objc_error.nil_result`. A caught Objective-C exception raises `objc_error.exception`.

Use the first selector component as the method name and subsequent components as argument labels. For example, `forKey:` selects `setObject:forKey:` over `setObject:forKeyedSubscript:`. A class method sharing its first component with an instance method acquires the prefix `class_`. Use the completion list inside `unsafe` and hover over a method to see its original selector.

The binding supports object references, common scalar types and `const char *` input. Generic and protocol constraints remain the caller's responsibility. Use factory methods. Separate `alloc` and `init` calls, variadic methods, blocks, record arguments and raw pointer results are outside this binding.

## C++ header imports and the STL

Import any header that the host C++20 compiler can include with your build flags. This includes standard headers, third-party libraries and project files with or without a conventional header extension. Mamba passes the include directives to external Clang++, indexes names and checks the C++ expressions your Jvav program uses. Unrelated declarations do not need a Jvav representation.

Save the following program as `sequence.jvav`. It prints `value=42,8`.

```jvav
import cpp <vector>
import cpp <iostream>

fun main(): int {
    try {
        val xs: vector<int> = vector<int>()
        xs.push_back(42)
        xs.push_back(1 << 3)
        cout << "value=" << xs[0] << ',' << xs.at(1) << '\n'
        return 0
    } catch {
        return 1
    }
}
```

```sh
mamba sequence.jvav -o stl
./stl
```

Omit `-o stl` to check the Jvav source. To build the executable, Mamba generates a C++ adapter and calls external Clang++ to instantiate the templates and link the C++ standard library. This requires the LLVM backend, a host C++20 toolchain and its headers. Set `MAMBA_CLANGXX` to select Clang++. Use a single host build, without `-c`, `--gcc` or a cross target.

Header imports contribute names to `cpp`. If a Jvav library also provides `vector`, qualify the type and constructor as `cpp.vector<int>` and `cpp.vector<int>()`. A Jvav binding holds a shared reference to the C++ object. After `val other = xs`, changes through either name affect the same container. The last reference releases the object, including on early return or exception. A `val` fixes the binding and allows operations such as `push_back`.

### Calls checked by Clang++

A subscript write can insert a new key. Reads call `at` and return a copy, so a missing key raises `cpp_error.out_of_range` without modifying the map.

```jvav
import cpp <algorithm>
import cpp <iostream>
import cpp <map>
import cpp <numeric>

fun main(): int {
    try {
        unsafe {
            val scores = map<string, int>()
            scores["Alice"] = 100
            scores["Bob"] = clamp(85, 0, 100)
            cout << gcd(scores["Alice"], scores["Bob"]) << endl
        }
        return 0
    } catch { return 1 }
}
```

For general bindings, use `unsafe`. A call can use a free function, an inferred function template, an explicit class template such as `optional<int>` or `map<string, int>`, a public constructor or an instance method. Mamba uses the argument types to ask Clang++ to resolve overloads and deduce results. Each newly resolved call can supply types for an enclosing call. Only selected overloads need linkable definitions. Passing an unsupported argument or using an unsupported result produces a diagnostic at the call. A standalone call can discard an object result on the C++ side, as in `scores.insert_or_assign("Alice", 100)`.

Use a short name when it identifies one declaration group. For example, `gcd(a, b)` selects `std::gcd` from `<numeric>`. Spell a C++ path with dots after `cpp` to choose a particular namespace, as in `cpp.std.gcd(a, b)` or `cpp.boost.integer.gcd(a, b)` when the corresponding Boost header is included. Configure the same include directories and preprocessor definitions as the library.

Jvav also accepts `a.gcd(b)` when `gcd` is visible by its short name. This works for Jvav functions and imported C++ functions. A dot call looks for a member or built-in operation first, then an explicit extension, then a visible free function. A name found at a higher priority keeps that priority even if the arguments are invalid. Use `gcd(a, b)` to request the free function directly.

The receiver is evaluated once as the first argument. It participates in overload selection, template deduction, argument binding and safety checks just like an explicit argument. For example, `x.clamp(low, high)` still requires proof that `low <= high` outside `unsafe`.

The bridge copies supported integers, `char`, `bool`, `double` and UTF-8 `string` values. A Jvav `string` maps to an owning `std::string`. Copies preserve embedded zero bytes. Invalid UTF-8 returned by C++ raises `cpp_error.other`. References to these scalar and string results yield independent values.

### Passing and returning C++ objects

An imported object argument is an lvalue of its C++ type. Clang selects the overload. A parameter of type `T&` can change the original object, `const T&` provides read-only access to it, and `T` calls the C++ copy constructor. The bridge never implicitly moves from a Jvav binding. Keep the object alive for as long as C++ retains any reference to it.

For example, a local header `counter.hpp` can expose a factory and two functions that access its result by reference.

```cpp
struct Counter {
    int value;
};
inline Counter make_counter(int n) { return Counter{n}; }
inline void increment(Counter& counter) { ++counter.value; }
inline int read_counter(const Counter& counter) { return counter.value; }
```

```jvav
import cpp "./counter.hpp"

fun read(): int {
    unsafe {
        val counter = make_counter(41)
        counter.increment()
        return counter.read_counter()
    }
}
```

For a named, non-template user class returned by value, the adapter constructs the result directly in C++ storage. The class must be visible in the header index and have an accessible, nonthrowing destructor. The last Jvav owner invokes its typed C++ deleter. This also works for factory results with deleted copy and move constructors.

The bridge cannot bind a returned pointer or class reference as an owned object. STL object results, non-type template arguments, nested containers, custom operators and C++ macros remain outside this interface. For example, `import cpp <filesystem>` works, while assigning the `std::filesystem::path` returned by `current_path()` to a Jvav variable requires a wrapper.

### Operations available outside `unsafe`

| Header | Available operations |
| --- | --- |
| `<vector>`, `<deque>`, `<list>` | Construct with no arguments, a count, or a count and fill value. Use `size`, `empty`, `clear`, `resize(count)`, `push_back`, `pop_back`, `front` and `back`. |
| `<vector>`, `<deque>` | Read a copy with `at(i)` or `[i]` and assign with `[i] = value`. All check bounds. |
| `<vector>` | `reserve` and `capacity` |
| `<deque>`, `<list>` | `push_front` and `pop_front` |
| `<iostream>` | `cout`, `cerr`, `clog` and `endl` |
| `<optional>` | Default construction or construction from the exact element type, `has_value`, `value`, `value_or` with the same type and `reset` |
| `<algorithm>` | Integer `min` and `max`. For `clamp(value, low, high)`, prove `low <= high`. |
| `<numeric>` | Integer `gcd(a, b)` when both absolute values fit the result type |

The last three rows apply when the C++ translation unit uses only system headers. The integer algorithms require matching `int`, `int64`, `uint32` or `uint64` operands and result. For example, `optional<int>(gcd(84, 42)).value()` is checked. A signed argument that may be the minimum value needs a guard or an explicit `unsafe` context. A known violation of a safety precondition is an error even inside `unsafe`.

Use the prefix form for a single expression whose requirements you have checked. In `val result = unsafe gcd(n, 4) + adjustment()`, the prefix covers the call to `gcd` and its arguments. The call to `adjustment` still requires its own safety checks. Parentheses can extend the operand to a whole expression. Use `unsafe { ... }` for a sequence of statements.

Use integral elements such as `byte`, `int`, `uint32` or `char`, or use `double` or `string`. The C++ header adapter represents a Jvav `byte` as `std::uint8_t`. The bridge excludes `bool` elements and non-owning views. Accessing or popping an element of an empty container raises `cpp_error.out_of_range`. The adapter maps C++ range, allocation and length exceptions to `cpp_error.out_of_range`, `cpp_error.allocation_failed` and `cpp_error.length_error`. Other caught exceptions become `cpp_error.other`.

The left operand selects the meaning of `<<`. With an imported output stream, each insertion returns the same stream for chaining. Clang++ resolves the insertion of a scalar or `endl`, which writes a newline and flushes. The adapter writes a Jvav string view as UTF-8 bytes using its length. Integer operands such as `1 << 3` keep their usual shift semantics.

### Local C++ headers

Use `import cpp "./metrics.hpp"` to resolve a quoted path beside the importing file. Angle names use the C++ include search path. Pass `-I`, `-D` and `-U` as needed. For example, put this header next to the Jvav file.

```cpp
namespace metrics {
template<class T> struct Box {
    T value;
    explicit Box(T v) : value(v) {}
    T get() const { return value; }
};
inline int twice(int n) { return n * 2; }
}
```

```jvav
import cpp "./metrics.hpp"

fun read(): int {
    unsafe {
        val box = Box<int>(twice(21))
        return box.get()
    }
}
```

Use nonthrowing destructors and supply definitions for the operations you call. Each imported file is included in the generated C++ translation unit. Importing a `.cpp` file this way also includes its definitions. When an implementation is compiled separately, import its public header and link the implementation once. A translation unit with its own `main` cannot also supply the entry point of the Jvav program.

## Mixed C++ builds

Pass both languages to one invocation. Mamba makes the supported functions and structs visible to the other language automatically. No header, external declaration or manual link step is required.

In `calculator.jvav`, define a value type and call a C++ function.

```jvav
namespace calculator

import geometry

struct Point {
    val x: int
    val y: int
}

fun square(x: int): int = x * x

fun main(): int {
    return squared_length(Point(3, 4))
}
```

In `geometry.cpp`, use the Jvav type and call back into Jvav.

```cpp
namespace geometry {
    int squared_length(calculator::Point p) {
        return calculator::square(p.x) + calculator::square(p.y);
    }
}
```

```sh
build/mamba calculator.jvav geometry.cpp -O2 -o app
```

The program returns 25 as its exit status. Omitting `-o app` checks both languages without linking. `--project` also discovers `.cpp`, `.cc` and `.cxx` files under the project's `src/`. Supply a global `int main` in one language. If neither language defines a global entry point, Mamba can use a single parameterless Jvav `main` in a namespace returning `int` or `void`.

The C++ dialect defaults to `-std=gnu++20`. Pass `-std=gnu++23`, for example, to change it. The driver forwards `-I`, `-D`, `-U`, `-march=…` and `-mcpu=…` to Clang. The optimization level and `-g` apply to both languages. [Clang language extensions](https://clang.llvm.org/docs/LanguageExtensions.html) such as `__builtin_expect`, `__builtin_prefetch` and target-specific GNU inline assembly can be used inside C++ implementations. Extension support depends on the Clang version and target. Check availability with `__has_builtin` and `__has_extension`. Jvav code calls the enclosing function.

### Named C++ modules

Save this primary module interface as `math.cppm`. Mamba finds the exported functions in the Clang AST and adds the Jvav callback declarations after the module declaration.

```cpp
export module math;

export int calculate(int x) {
    return calculator::square(x) + 1;
}
```

Use the module name in `Calculator.jvav`.

```jvav
namespace calculator

import math

fun square(x: int): int = x * x

fun main(): int {
    return calculate(5)
}
```

```sh
build/mamba --gcc Calculator.jvav math.cppm -o app
./app
```

The program returns 26. A global exported function appears under the module name. Functions exported inside a C++ namespace keep that namespace. Module-private functions stay inside C++. Define exported functions in the primary interface and use scalar signatures or the constant text results described below. Separate implementation units, partitions and resolving C++ imports of other modules are outside this first stage.

### What crosses the boundary

* Define a non-overloaded free function with external C++ linkage in a C++ source file. Give it an explicit return type. Namespaces map from `a::b` to `a.b`. Use the normal Jvav import rules. The declaration pass skips ordinary function bodies, so keep calls into Jvav inside those bodies.
* Jvav exports ordinary non-private functions whose signatures are supported and whose bodies cannot propagate exceptions. C++ callers supply every argument. Keep C++ exceptions inside C++ because the generated boundary is `noexcept`. An escaping C++ exception terminates the process.
* Pass `bool`, `double`, signed or unsigned 32-bit and 64-bit integers by value. A function may return `void`. A flat struct with fields of these scalar types can also pass in either direction. Use a named, standard-layout, trivially copyable C++ aggregate with ordinary writable fields and no bases or bit-fields. Define the type once. A C++ struct must be visible in each C++ file that uses it. Put shared types in a named namespace when accessing them across namespaces.
* Templates, overloaded imports, methods, references, pointers, variadic functions, managed values, and STL objects are outside this interface. A C++ implementation may use them internally. Mixed builds support checks and executables for the host and Windows x64. Single-object output, IR output and managed targets remain separate Jvav workflows.

Mamba uses Clang's AST to collect C++ declarations, then binds Jvav to determine the available exports. It generates temporary adapters and passes records field by field over a scalar C ABI. The C++ compiler and the Jvav backend produce separate objects. The selected C++ driver links them and Mamba replaces the output after successful linking.

### Compile-time strings with GCC

Use `--gcc` to compile and link with GNU C++ in `gnu++26` mode. Clang still reads the declarations using the selected libstdc++ headers. Both front ends must accept the declarations. Set `MAMBA_GNU_CXX` to the absolute path of GNU g++ when configuring CMake. Reconfigure after changing the toolchain or its include paths.

A parameterless C++ `constexpr` function returning `std::string` or `std::string_view` can expose a constant UTF-8 result. The target compiler evaluates the call. Mamba reads the bytes from a temporary object file without executing it, then generates a Jvav `constexpr` function for the compiler and editor. The selected standard library must support constant evaluation of the operations used in the function. Results containing CR or LF retain the runtime string interface because Jvav string literals cannot contain line breaks.

Save as `math.cpp`.

```cpp
#include <format>
#include <string>

namespace math {
    constexpr std::string label() {
        return std::format("Jvav {:04} + {:#x}", 25, 42);
    }
    static_assert(label() == "Jvav 0025 + 0x2a");
    int calculate(int x) { return calculator::square(x) + 1; }
}
```

Save as `Calculator.jvav`.

```jvav
namespace calculator

import math
import std.io

fun square(x: int): int = x * x

constexpr val message = label()

fun main(): int {
    println(message)
    if (message != "Jvav 0025 + 0x2a") return 1
    return calculate(5)
}
```

The stock GCC 16.2 libstdc++ rejected the assertion in this example. For a local experiment on macOS arm64, use the pinned GCC development header below in a separate directory. `MAMBA_GCC16_FORMAT_DIR` enables two compatibility definitions for this header in GCC mode. Keep the directory available at build and editor runtime. This experimental combination covers the example only. Leave the option empty with a library that provides constexpr formatting directly.

```sh
mkdir -p build/gcc-16-constexpr-format
curl -fL 'https://raw.githubusercontent.com/gcc-mirror/gcc/194a642237c4015f17617b197c94918962151230/libstdc%2B%2B-v3/include/std/format' \
    -o build/gcc-16-constexpr-format/format
echo 'f1b6fe953d5613400f5d8e73e0a1fabbf931bd84e0a59400f14a3f3610351d3c  build/gcc-16-constexpr-format/format' | shasum -a 256 -c -
cmake -S . -B build -DMAMBA_GNU_CXX="$(command -v g++-16)" \
    -DMAMBA_GCC16_FORMAT_DIR="$PWD/build/gcc-16-constexpr-format"
cmake --build build --target mamba
build/mamba --gcc Calculator.jvav math.cpp -O2 -o app
./app
```

The program prints `Jvav 0025 + 0x2a` and exits with 26 after C++ calls back into Jvav. The [VS Code extension](../src/vscode/README.md#mix-jvav-and-c) uses `--cpp-index` to generate declarations for both language servers on save.

### Cross-compile a mixed program for Windows x64

Install MinGW-w64 on the build machine and configure Mamba with its C++ driver. For the formatting example above, keep the GCC 16 compatibility header configured if the cross-compiler also uses GCC 16.

```sh
brew install mingw-w64
cmake -S . -B build -DMAMBA_MINGW_CXX="$(command -v x86_64-w64-mingw32-g++)"
cmake --build build --target mamba
build/mamba --target x86_64_windows Calculator.jvav math.cppm -O2 -o calculator.exe
```

The target selects the Windows Jvav sources, the MinGW headers for Clang, and the MinGW C++ compiler and linker. The linker uses static GCC runtime libraries. Windows system DLLs remain dynamically linked. Use portable code or select target-specific sources for processor instructions.

## Optimization levels

Use the same level with `--emit-llvm` to inspect the optimized IR and with `-c` to generate a native object. The flags also work with `--project`. If you pass several levels, the last one wins.

```sh
build/mamba -O2 --emit-llvm main.jvav -o main.ll
build/mamba -O2 -c main.jvav -o main.o
build/mamba -Oz -c --project . -o small.o
```

| Option | Behavior |
| --- | --- |
| Omitted | Executables and release builds default to `-O2`. Plain `-c` and `--emit-llvm` still optimize eligible local class arrays, skip LLVM's default IR pipeline and use the default machine code generation level. |
| `-O0` | Skip LLVM's default IR optimization pipeline and select its lowest machine code generation level. |
| `-O1` | Favor short compilation times. |
| `-O2` | Balance execution speed, compilation time and code size. |
| `-O3` | Favor execution speed, allowing more code growth. |
| `-Os` | Favor smaller code while retaining speed optimizations. |
| `-Oz` | Give code size the highest priority. |

Mamba merges the input files and expands explicit [inline calls](#inline-calls) at every level. With optimization enabled, LLVM can also inline ordinary functions across files, including imported standard library functions. LLVM decides separately for each call. The size levels express a preference and do not guarantee a smaller executable.

For large native executables at `-O2`, Mamba uses persistent LLVM partitions by default with LLVM 23 or later. Files produce IR concurrently. Jvav links that IR once for ABI lowering, runtime integration and analysis of the complete program. It selects the entry point and removes unreachable code before assigning functions to partitions. Small groups of callers and callees can stay together. Each worker has a private LLVM context and a local copy of any required inline bodies.

After local optimization, workers publish summaries and immutable bitcode for imports. Mamba combines the summaries in memory. LLVM uses this index to select definitions for cross-partition inlining. Workers retain their original IR, import the selected bodies and emit objects for a single ordered link. No full IR merge or second split is needed between the two rounds. There is no persistent cache. Partitioning can affect inlining, code layout, size and speed.

Set `MAMBA_LLVM_THINLTO=0` to keep the whole-program inliner. This is the default at `-O3` and with older LLVM versions. In that mode the first round of parallel optimization produces IR that Mamba merges in partition order. Entry-point selection, dead-code removal and whole-program optimization run on the merged program before the final parallel optimization and emission stage. With LLVM 23 or later, `MAMBA_LLVM_THINLTO=1` requests persistent partitions at either `-O2` or `-O3`. At `-O3` each persistent partition runs the full module pipeline and Jvav loop rewrites before publishing its summary.

Set `MAMBA_LLVM_JOBS=1` to keep LLVM optimization and machine code generation serial. The default (`0` or unset) selects up to four partitions based on module size and available cores. Explicit values above one request up to eight partitions, including for smaller programs. This setting leaves front-end work and per-file IR generation unchanged.

Debug builds with `-g`, single-object and textual IR output, freestanding targets and mobile libraries keep the single-module pipeline. Module-level assembly and block addresses prevent splitting. If a helper or its dependencies cannot safely be shared, the first optimization pipeline stays in one module. If a naked function remains after dead-code removal, object emission stays in one module.

With optimization enabled, Mamba can lower direct calls to the hosted `std.math` functions `ceil`, `floor`, `trunc`, `round`, `copysign` and `fma` to LLVM intrinsics. This requires the embedded standard library declaration. At `-O3`, Mamba also recognizes checked loops that fill contiguous elements with a repeated byte. The first iteration runs normally. If the remaining indices fit and the stores cannot overlap each other or change the loop's inputs, Mamba can fill the rest in bulk. Otherwise the original checks run on each iteration.

Two optional flags control native Jvav code generation. For example, `build/mamba -O3 -mtune=native -ffp-contract=fast main.jvav -o app` enables both.

- `-mtune=native` requests instruction scheduling for the host CPU. The macOS ARM64 target defaults to Apple M1 scheduling even when cross-compiling. The target must match the host architecture and operating system. This option does not enable additional instruction set extensions.
- `-ffp-contract=fast` allows LLVM to fuse a floating-point multiplication with an addition or subtraction, including across statements. A fused operation rounds once and can change the result. This option does not enable general fast math. The default `-ffp-contract=off` keeps the separate roundings. Explicit `std.math.fma` always requests a fused operation.

## Local array layout

On AArch64 at `-O2` and `-O3`, Mamba can ask LLVM to interleave two vectors in a loop that combines eight 64-bit inputs using seven masked blends of the form `x ^ ((x ^ y) & mask)`. Each mask must be invariant within the loop. The loop can also read the destination to accumulate a result. LLVM still checks whether vectorization is legal and handles the remaining words. The hint requires SIMD, respects explicit loop hints and skips checked `constant_time` functions.

At `-O3`, Mamba can store each field of a local fixed array in its own contiguous column (structure of arrays, or SoA). For example, a loop reading only `points[i].x` can step directly from one `x` to the next. The source type, `sizeof` and external ABI stay the same.

Mamba considers local fixed arrays of at least 16 elements with 2 to 16 naturally laid out fields of type `float`, `double` or 8-, 16-, 32- or 64-bit integer. At least one loop must advance by one element at a time and use only some of the fields. A separate loop can initialize whole elements.

The compiler compares the original array of structures (AoS) with SoA. When a nonsequential access uses several fields together, it also considers blocks of 4, 8, 16 or 32 elements (AoSoA). Each block stores adjacent values of each field. The width must divide the array length and leave at least two blocks. Only 32-bit integer and `float` fields can go into blocks. Mamba can group just the fields used together at nonsequential indices and leave the remaining fields in full-length columns. It requests loop unrolling for sequential accesses to grouped fields and gives LLVM another opportunity to combine adjacent operations into vectors.

For example, one loop might update positions in order and another use `val r = indices[i] & mask` to update several fields of `points[r]`. Mamba groups field accesses that share an index within a basic block. It weights each group by estimated execution frequency, using LLVM's scalar evolution analysis for known trip counts and static branch probabilities for conditional paths. The model compares vector operations, cache lines touched and block addressing work. It uses the target's fixed vector width and cache information when available. Without a reported cache line size it assumes 64 bytes. Without a reported vector width it assumes scalar operations.

If the inner loop bound is unknown, Mamba also scores a scenario with at least one iteration per array element. It chooses the layout with the smallest worst-case cost relative to the best layout in each scenario. Ties favor the original layout, then SoA. These are estimates. A runtime parameter can change how often the second loop runs, but the compiled function uses one layout for all calls. No training run is required.

Mamba checks every use of the array before changing its layout. Passing an element address to a function, reading the raw bytes, or using atomic or volatile accesses prevents the split. Functions with source debug information retain the original layout in this pass. Layout selection does not guarantee SIMD code generation.

## Library-defined loop specialization

At `-O3`, a library can offer a batch implementation of a scalar operation. For example, a counter that accepts every item can update its total once. The caller still writes a loop over `add_item(counter, i)`.

```jvav
class counter {
    var total: int
}

fun make_counter(): counter = counter(0)

fun add_item(c: counter, i: int): bool {
    c.total += 1
    return true
}

private unsafe noexcept fun add_many(c: counter, first: int, limit: int): int batch_for(add_item, make_counter) {
    if (first < 0 || limit - first < 16) return first
    c.total += limit - first
    return limit
}
```

The batch function must be a private, unsafe, nonthrowing function in the namespace that defines both the receiver class and its factory. Its arguments are the receiver, the first index to process and an exclusive upper bound. The first name in `batch_for` selects a nonthrowing operation taking the class and an `int` and returning `bool`. An imported operation can be qualified. The rule covers matching free functions and extension methods after template selection.

The return value is the first unprocessed index. Returning `first` must have no observable effect. Mamba then executes the original scalar call, including its failure branch. Returning `next` greater than `first` promises the same observable effects as successful scalar calls over `[first, next)` in order. Stop before any call that can fail. A return outside `[first, limit]` traps. The library author is responsible for equivalence, which the compiler cannot prove.

The [binder](../src/mamba/src/code_analysis/binding/loop_specialization.cpp) resolves the factory, operation and batch function to symbols. The [LLVM pass](../src/mamba/src/code_generation/llvm/loop_specialization.cpp) requires a direct factory result, a signed `int` index, a strict upper bound, a unit increment and a body consisting of the one call with its optional success check. A different step or additional work retains the original loop. A library rule is disabled if a supplied file changes the bundled namespace or any of its direct imports.

### Consecutive integer output

On Darwin and Linux AArch64, [the buffer library](../src/stdlib/io/decimal_arm64.jvav) supplies a rule for the following loop.

```jvav
val out = buffered_output(stdout(), 131072)
for (var i: int = 0; i < limit; i += 1) {
    if (!println(out, i)) return 1
}
if (!out.flush()) return 1
```

The library chooses runs of equal-width decimal numbers. A `consteval` function generates byte indices for the current and following hundred. The library's NEON instruction body uses those indices to assemble aligned 128-byte blocks. Only complete lines that leave room in the buffer can be batched. Ordinary `println` handles an exact fill and every flush, preserving the original failure point.

## Lock retention

The [language draft](draft/chapters/design.tex#L282) permits the calling thread to keep a mutex held across adjacent critical sections. Mamba considers lock retention at every level, including `-O0` and builds without an `-O` flag. The choice is optional. For example, in `println("a") && println("b")`, the successful path can reuse the first acquisition. If the first write fails, that path still releases the lock and skips the second write. Each call keeps its own buffering, flushing and error handling. Code that requires both writes to be atomic as a group must still acquire the lock explicitly.

Mamba looks for a release store of zero immediately followed on the same path by an acquire loop that exchanges one into the same 32-bit word until it reads zero. The compiler tracks `__exclusive` contracts through inlining and checks for a preceding acquisition in the current iteration. It can also recognize a private word used only by a simple spinlock in one function. An intervening call, a different lock address, a try-lock or additional work in the retry loop prevents retention.

When LLVM's default pipeline is off, Mamba promotes local slots to SSA values, simplifies redundant expressions and folds control flow only in functions containing a potential lock sequence. Additional inlining at higher levels can expose more pairs.

## Freestanding programs

To generate standalone ELF for a board or kernel, select `--target x86_64_freestanding` or `--target aarch64_freestanding`. These targets select the provider sources without changing the compiler build. Use `-c` for a relocatable object, `--emit-llvm` for IR or `-o` alone to link a static ELF with an external `_start` entry. The loader and entry must establish the stack, initialize the platform, run any required constructors and avoid returning to a nonexistent caller.

```sh
build/mamba --target x86_64_freestanding --no-red-zone --no-simd --code-model kernel -O2 -c kernel.jvav -o kernel.o
```

Each option is independent. `--no-red-zone` covers module startup and linked support functions. `--no-simd` suppresses automatic vectorization and disables x87, MMX and SSE on x86-64 or FP and NEON on AArch64. Explicit assembly and separately linked objects remain the author's responsibility. `--code-model` accepts `small`, `kernel` and `large`. Standalone ELF and the x86-64 kernel model use static relocation. For standalone ELF, pass `--linker-script kernel.ld` when linking with `-o` to control section placement and the entry point. The linker also searches the script directory for included files. A [custom ELF layout](kdj.md#custom-elf-layouts) in `build.jvav` can generate the script or select an existing one.

Mamba compiles the required [native support](../src/stdlib/detail/) from Jvav and links it into the LLVM module before optimization. Strings, managed arrays, classes, vectors and buffers use the [same heap](#native-allocation). There is no separate Jvav runtime archive. The `extern "C"` declarations for opaque owners describe the calling convention between Jvav translation units.

On Linux and macOS the [page provider](../src/stdlib/detail/os/memory/pages_posix.jvav) uses direct system calls. The [Windows provider](../src/stdlib/detail/os/memory/pages_windows.jvav) calls the operating system directly. Link the appropriate platform import libraries when using those APIs.

For a board, configure the compiler with `-DMAMBA_USE_STREAM_PROVIDER=ON`. The [default arena](../src/stdlib/memory/pages_provider.jvav) has 1 MiB of zero-initialized storage. Select its size at compiler configuration time with `-DMAMBA_FREESTANDING_HEAP_BYTES=1048576`. If you import standard streams, provide the [three getters](../src/stdlib/system/stream.h) and flush explicitly. The board owns each channel and its buffers.

Set `MAMBA_FREESTANDING_HEAP_BYTES=0` to omit the arena entirely. Literal strings, views, slicing and comparisons still work. With the default heap, `allocator<T>().try_allocate(n)` then returns null. Ordinary requests for dynamic object storage stop execution, including a nonempty view copy or a concatenation that needs a new string.

For an arena, choose a positive multiple of 4096 bytes. The [freestanding provider](../src/stdlib/memory/pages_provider.jvav) assigns contiguous runs of 4 KiB blocks to the [object allocator](../src/stdlib/memory/resource.jvav). Small objects share a block by size class. Empty blocks return to the pool. A large allocation can fail when free blocks are fragmented. Use `try_allocate` to recover from allocation failure. The default policy stops on allocation failure or length overflow. Invalid array access always stops execution. Freestanding LLVM objects include weak [byte operations](../src/stdlib/detail/bytes.jvav) for compiler-emitted calls to `memcpy`, `memmove`, `memset` and `memcmp`.

The target supplies startup code, zero-initializes static storage and runs any module constructors before invoking Jvav functions. Programs with global references also have module destructors. The target toolchain may require its own arithmetic or other compiler support routines.

### Freestanding atomics

The [native atomic API](../src/stdlib/README.md#atomic-operations) lowers directly to LLVM atomic loads, stores, `atomicrmw`, strong `cmpxchg` and `fence`. Booleans occupy a byte in memory. The compiler accepts naturally aligned words of 1, 2, 4 or 8 bytes, including native data pointers. It rejects wider integer cells to avoid implicit runtime calls. A runtime order selects among instructions with fixed orderings. Constant orders allow the optimizer to remove that selection.

On x86-64 a returning integer addition can use `lock xadd`. Generic AArch64 targets use exclusive loads and stores with retry on interference. ARM64 macOS has Large System Extensions (LSE) in its baseline, so operations such as fetch-add and compare-exchange can use `ldadd` and `cas`. Use `--cpu-feature lse` on other AArch64 targets only when all intended CPUs support it. Mamba disables out-of-line atomic helpers on AArch64, so the sequence remains in the object. Lock-free operations can still retry under contention. Use ordinary coherent memory aligned to the width of the atomic word. The library stores the representation of each accepted value in an unsigned word of the same size. Only private snapshots are converted between that word and the declared type. An atomic reference checks the address against the word width before use.

## Native allocation

Mamba defaults to `--allocation-failure terminate`. Choose `--allocation-failure propagate` on a native compilation or set `allocation_failure = propagate_allocation_failure` in [the product settings](kdj.md). A command-line setting takes precedence. The compiler includes allocation failures in exception inference before optimization. Ordinary functions forward the error to callers. A `noexcept` function must handle every possible error.

In propagation mode class construction and dynamic array literals can throw `allocation_error.out_of_memory`. Sized dynamic arrays, copies from string views and runtime string concatenation can also throw `allocation_error.size_overflow` when their storage size is unrepresentable. Import `std.memory.allocator` to catch these errors by name. Fixed arrays and string literals need no such allocation. Empty strings can still use a null handle on success.

Boxing a value too large for an interface or `object` and copying an erased value can run out of memory. Inline values and non-owning descriptors need no separate payload. Taking a pointer through a replaceable object or array can also allocate a record that keeps its former owner alive. A failed request leaves existing references valid.

Creating a coroutine, a task, an iterator or a completion can fail at the call site. The runtime releases any partially created task and its captured arguments. Exceptions raised by the body still arrive through `await`, `resume` or iteration. A failed allocation for an async iterator's next completion leaves its cursor in place.

The container alias `default_allocator<T>` follows the product policy. Explicit `allocator<T>` and `throwing_allocator<T>` retain their own behavior. This choice governs element storage. Constructing the container object itself follows the class policy. Explicit calls to `heap.allocate` still terminate on exhaustion.

In propagation mode a shared allocation reserves one extra `usize` for reference count overflow, rounded up to the object's alignment. Field offsets from the handle stay unchanged. Retaining and releasing a live object therefore need no new overflow storage. This mode also skips the native class page pool and deferred ownership logs. Compile source dependencies with the same policy because exception signatures, allocation layouts and default container types can differ.

[`allocator<T>`](../src/stdlib/README.md#typed-allocation) and managed objects share one heap. A program can replace the [bundled provider](../src/stdlib/memory/resource.jvav) by passing a source file declaring `namespace std.memory.resource` to the compiler. Define both public methods on `struct heap` with these signatures and supply their bodies.

```jvav
static unsafe noexcept fun allocate(bytes: usize, alignment: usize): void*
static unsafe noexcept fun deallocate(address: void*, bytes: usize, alignment: usize)
```

Alignment is a nonzero power of two in bytes. Return `null` for zero bytes. For a positive size, return a distinct writable region of at least that size with the requested alignment or stop execution. The region must stay at the same address until released. Deallocation receives the original pointer, size and alignment. Accept a null pointer with zero bytes as a no-op.

To support `allocator<T>().try_allocate(n)`, a replacement heap can also define the following namespace function in `std.memory.resource`.

```jvav
unsafe noexcept fun try_allocate_bytes(bytes: usize, alignment: usize): void*
```

Return null on exhaustion or size overflow. A successful block must meet the same alignment and lifetime requirements and be releasable by `heap.deallocate`. Without this function, `try_allocate` returns null and implicit allocations in propagation mode report exhaustion without calling `heap.allocate`. For a valid positive count, `throwing_allocator<T>` translates that null result into `allocation_error.out_of_memory`. When replacing only `std.memory.pages`, supply `try_map_pages(bytes)` to let fallible requests obtain new pages. Existing free slots and cached pages remain usable without it.

The provider can run during global initialization and cleanup. Keep its backing storage available throughout that interval. Avoid recursively calling the heap through `allocator<T>`, managed allocations or their cleanup. A replacement heap must provide its own synchronization when used by multiple threads. The default heap serializes both allocation paths, deallocation and trimming in [concurrent modules](#concurrent-class-lifetimes).

On desktop POSIX and Windows the heap retains at most one empty 64 KiB page in each of its eleven small size classes. The dedicated cache holds at most sixteen mappings and 2 MiB in total, including metadata. It prefers an exact match, then the smallest mapping up to a quarter larger than requested. The oldest entries leave first when either bound is reached. Page providers opt into caching by defining `constexpr fun idle_mapping_limit(): usize` in `std.memory.pages`. This limit caps the dedicated cache as a whole and applies separately to each small page. The fixed arena releases blocks immediately.

The native 64-bit class pool keeps up to four empty pages per reference-count layout. Separating the layouts keeps object bytes out of the side counter table. Each page is 256 KiB on desktop POSIX and 64 KiB on Windows. The last release still destroys the object immediately. Call `heap.trim()` from `std.memory.resource` to return all idle pages at a phase boundary. Replacement heaps need only the two operations above.

The compiler resolves both methods by their qualified Jvav names. The generated ownership code uses the same definitions as explicit allocator calls.

Before linking the native library, the LLVM backend chooses storage for each construction and ownership for each use. A caller keeps a class argument passed without transferring ownership alive throughout the call. The compiler follows each such parameter through direct calls, including recursive calls. Field access, identity comparison and forwarding to another function known not to retain the argument allow local copies to share the caller's lifetime without updating a counter. Returning the handle, publishing it to another owner or passing it to unknown code prevents this inference for that parameter and the arguments that feed it.

For a reference loaded from a replaceable slot, the callee could still invalidate the source through another alias. Removing the temporary protection also requires proof that the source stays alive until the matching release. In particular, the compiler checks the effects of a call even if its parameter never escapes.

The [container analysis](../src/mamba/src/code_generation/llvm/container_borrows.cpp) applies this rule to private arrays of class references. A private destination can omit retaining its elements when their original owners keep them alive through the destination's last use. The source can expose a slot by reference or return a copy through a visible read-only getter. For the latter, only the proven call site uses a private version that skips the retain and release. Other callers still receive owning results.

### Deferred reference updates in ordinary containers

The native optimizer can also combine reference updates when the destination remains live after a loop. No import or annotation is needed. For example, if `Item` has a plain layout and `row` already contains four elements, this function can settle at most four slot changes on return.

```jvav
fun refresh(source: vector<Item>, row: vector<Item>, n: usize) {
    for (var i: usize = 0; i < n; i += 1) row[i & 3] = source[i & 127]
}
```

Each subscript still performs its bounds checks. Every store takes effect at its original position, so a later read sees the current value even when both parameters refer to the same container. A skipped store contributes no ownership change.

The compiler examines the body of a setter, including user-defined methods. It looks for one owning store to a receiver field or an indexed element of its buffer and the corresponding retain and release operations. It requires an invariant receiver, one replacement site in an innermost loop and a dedicated exit. Unknown effects, potentially observable destruction, thread synchronization inside the loop and escaping writes keep ordinary ownership operations. A private container whose elements are all non-owning references can still use the earlier lifetime proof.

The index determines how the compiler records changes.

- For a constant or invariant slot, keep the original and final owners. For a varying index, discard high and low bits proven constant. For example, `(i & 15) * 256 + 7` needs just 16 pairs of owners. Compact arrays share a 1 KiB budget per function.
- For larger or unknown ranges, cache low indices locally when the index is available and the budget permits. An exchange outside this cache can use direct reference updates or a table of signed balances by object identity. Each logged exchange subtracts one from the displaced owner and adds one to the incoming owner. Intermediate changes cancel, including when a setter computes its own subscript. The table grows independently of the largest subscript.

In a serial program, the first uncached change settles the cache and switches to direct counting for the rest of the loop. In a concurrent program, the runtime samples the first 12 uncached exchanges that change identity. If at least 18 distinct owners appear among their 24 endpoints, the runtime settles both the table and the cache before the first resize and continues with direct counting. Changing the sampled slot again resumes logging. When the setter computes its own subscript, displacing the sampled incoming identity serves as a hint instead. These choices affect cost only. All incoming references are secured before any displaced owner is released at a transition. Reads whose lifetime guards span the store keep their original protection.

Workers may share stable source objects and edit independent destinations. In the concurrent desktop runtime, writers with sufficiently large logs can join a group while partitioning their records at loop exit. The first writer to finish partitioning closes admission. Only admitted writers wait for one another. Each object belongs to one of 64 hash partitions, distributed among the participants. More writers can contribute than there are partitions. A lone writer settles locally. All positive balances take effect before the group releases any displaced references, and all workers finish using the records before their storage is reclaimed.

Grouping is opportunistic. It does not synchronize application accesses to a mutable slot or provide an application-visible rendezvous. Use [shared views](../src/stdlib/README.md#shared-views) when the application needs published counts across workers.

The analysis runs at the default native optimization level and at `-O2` and `-O3` for eligible functions without debug information. Inspect `--emit-llvm` without an explicit level for `!jvav.deferred_settlement` on exit operations. The private exchange variant preserves the original public signature for unoptimized callers.

### Local class storage

A local instance without owned fields can use a stack slot containing only the fields. An empty instance still gets a distinct address. A loop can reuse the slot when no reference survives to the next iteration. When a plain instance is passed to a function known not to retain the argument that remains out of line, its stack slot preserves the ordinary field offsets without initializing a reference count. LLVM can subsequently eliminate the slot itself.

When every return transfers the same fresh instance, the analysis follows its result through direct callers, including functions that forward the result. Each call site is checked separately. A caller using a stack slot passes its address down to the constructor through private versions of the factories. An exclusive heap allocation stays at the original construction site. The original entry point keeps the shared ABI for unknown callers.

An exclusive heap object normally needs only its fields. The compiler supplies the allocation size, alignment and owned field count at each final release. This also applies to local instances with owned fields or instances exceeding the 4 KiB stack budget per function. A direct allocation can keep padding for an out-of-line call that does not retain its argument. A factory that can only supply a packed exclusive layout falls back to shared storage when the caller needs those offsets and cannot supply a stack slot.

A transfer into a module-private global qualifies only when all assignments supply fresh instances of the same layout, all readers keep the handle private, and the compiler can identify every replacement and final cleanup. A single unverified writer or reader keeps the shared layout for the entire global.

The native backend follows class references through local arrays by default, including with `-c` and `--emit-llvm`. Explicit `-O2` and `-O3` also enable this step. Functions with debug information and builds with `-O0`, `-O1`, `-Os` or `-Oz` keep the ordinary array layout.

When every slot holds a known fresh instance of the same layout, each allocation site runs at most once and all uses stay private, the function can store the payloads together without headers. The array slots then hold 8- or 16-bit indices into that pool. A cleared slot uses index zero. Equal immutable sequences can share a constant index table. Writable arrays keep separate slots even if their initial contents agree.

For instances without owned fields or observable cleanup, the pool expires with the function. A private destructor requires separate counts sized for the maximum number of live references. Replacing a slot still releases its old value at the assignment. When an immutable array expires, the compiler combines repeated releases of each identity at its last use in reverse element order. Unknown aliases, escaping references, unproven cleanup, inheritance and owned fields keep the ordinary layout. This optimization does not change the shared calling convention or make concurrent reference updates safe.

### Repeated construction in private arrays

A constructor or factory in a loop may produce many distinct objects while only a few remain live. Mamba traces all connected fixed arrays, their loads and stores, fresh results, field accesses and ownership operations. A small visible projection may be inlined before this check. Returning a reference, exposing the slots to a callback, using an unknown owner or mixing incompatible layouts keeps the whole group on its ordinary path.

For a closed group the compiler counts one claim per slot, including an empty slot. Replacing a slot passes its displaced claim to the cleanup code. A clear creates a fresh empty claim. The analysis tracks outstanding temporary claims through the control-flow graph. It requires the same balance on incoming edges, including loop back edges, and no outstanding temporaries on return. The number of slots plus the peak temporary balance bounds simultaneous identities independently of the iteration count.

The compiler can cancel a temporary retain and release of the same private value within a block. Each intervening drop consumes a known additional owner, even if its argument might only alias the value. Without enough protection, both operations stay in place.

The batch holds the payloads, 32-bit counts and private indices in one allocation. The index width is the smallest of 8, 16 and 32 bits that can encode the bound and the empty key. The last release runs any user destructor immediately, then reuses the count cell as a link to the next free index. The payload does not move while it has an owner. Independent invocations, including concurrent workers, have separate batches. The indices never cross the public ABI.

Eligible default native builds use the remaining 4 KiB function stack budget first. A larger batch up to 256 KiB uses one allocation on entry and frees it on every return, including an early return. These are optimization budgets. Recoverable allocation failures and custom allocation providers retain the existing paths. The analysis makes no assumption that an external call joins threads or returns every reference it receives.

### Shared class representation

The compact shared class ABI uses a 32-bit state word. The low byte identifies the layout and the high 24 bits count additional owners. A class without owned fields whose payload fits in 248 bytes at alignment 4 or less stores its allocation size directly in the low byte. Other compact classes use a second 32-bit word for the allocation size, alignment flag and number of leading owned handles. The allocation must fit in 20 bits and the count in 12 bits. The eight-byte header includes no type pointer. For 16-byte alignment, eight bytes of padding follow the header. Larger layouts use full-width metadata. Runtime regions retain their own layout.

For a class variable `a`, `&a` points to the variable holding the reference. Reading `*p` loads the current reference. Assigning through a writable pointer replaces it with the same ownership rules as assigning to `a`. Two distinct variables can refer to the same object and have different addresses. A pointer to a field such as `&a.item` continues to address the original field if `a` is reassigned.

The non-owning `view void*` returned by `__addressof(a)` identifies the object. It grants no access to its representation and implies no header or fixed offset to any field. When a count saturates, the runtime stores additional retains in a separate record and releases the record when its last high digit is consumed. Neither operation moves the payload. Recompile all native objects together when changing this ABI.

A compact class groups its owned handles first. Inheritance and nontrivial cleanup may require the extended layout. A polymorphic structure has a dispatch pointer, while a plain structure needs no runtime type header. An owning `object` or interface value carries a descriptor and a second word holding a small value, a class reference or a pointer to separate storage. A non-owning reference can refer directly to existing storage. These are internal implementation layouts.

The compiler evaluates explicit arguments in source order, followed by omitted defaults in parameter order. Each completed field participates in cleanup. A failing initializer unwinds just the completed fields in reverse order. On final release the user destructor runs before field cleanup and the base destructor runs last.

This analysis also runs at `-O0` and can inline small leaf methods to inspect their uses. Merging handles at a control-flow join or passing one to an unanalyzed call keeps the shared layout. Functions with debug information skip the transformation. Source-level `noalloc` checking remains independent of this optimization.

## Concurrent class lifetimes

On desktop macOS, Linux and Windows, Mamba selects one lifetime policy for the native module. A visible thread launch, a Jvav function passed directly as a callback to an external declaration, an exported entry point marked by Mamba or an import of `std.concurrency.shared` selects the concurrent policy. Explicitly import that module when the host can reenter through an indirect callback, an opaque context or another boundary that the compiler cannot see. Compile all code sharing managed references together. A synchronous callback can conservatively select this policy too. The single-threaded async loop by itself requires no change.

Local lifetime and retain optimizations precede this choice. For remaining shared objects, concurrent retain and release use atomic updates to a compact state word or a side byte. At 255, an additional retain transfers 64 units to the overflow record. A decrement at 128 checks for a digit to borrow. Both transitions recheck the counter under the overflow lock. The last owning thread still runs cleanup immediately, outside the allocator and pool locks. Each pool shape has a separate lock. A module without a concurrency signal keeps the ordinary counter and pool operations.

For shared objects left in the native class page pool, Mamba can change the placement of fresh slots. The analysis runs after local promotion and retain elision for container elements at the default optimization level, `-O2` and `-O3`. It follows integer arguments of visible external callbacks and exported entries through direct calls, local record projections and address calculations to retained class loads inside loops. Access estimates are grouped by source class. Classes with identical field layouts can receive different orders. Independent uses of the same class can influence one another.

A regular writer-dependent subscript gives an estimated stride. The compiler compares ordinary order, XOR, transposition, diagonal and wider XOR permutations. Only complete groups are permuted. Indirect indices can select wider spacing for inline counters or a transposition for side bytes. The model assumes 128-byte cache lines on arm64 macOS and 64 bytes elsewhere. Each wide pool shape can use up to 512 KiB of active wide pages. A full pool falls back to ordinary storage until a slot becomes available. The budget does not include ordinary or cached idle pages.

These are placement heuristics. A callback can run synchronously, and the compiler does not know the actual writer schedule. The handle representation, field addresses, overflow protocol and destruction order stay unchanged. Live objects never move. A missing access pattern retains ordinary placement. Custom allocation providers and recoverable allocation failures retain their existing paths.

A thread must already have a live reference, or acquire it through a synchronized handoff. Synchronize concurrent access to a mutable reference slot, to fields and to container bookkeeping separately. Join all workers before global cleanup. This policy does not supply a scheduler, protect arbitrary library globals or make a raw pointer an owning reference.

For independent rows of references to a fixed set of live objects, the [shared view API](../src/stdlib/README.md#shared-views) tracks slot counts at explicit publication boundaries. Its root snapshot keeps every registration alive even at a slot count of zero. Mamba therefore keeps ordinary assignments on their original destruction schedule. The view selects sparse block lists or dense scans per row and sizes the merge team from the number of touched blocks. Each output block belongs to one participant. A common reset snapshot is counted once with the writer multiplicity and copied on the first independent change. Exchanging two slots preserves their histogram.

## Native vectors

[Vector](../src/stdlib/collections/vector.jvav) is a generic class with a stored allocator, a `T*` pointing to contiguous [storage](../src/stdlib/memory/allocator.jvav), a length and a capacity. For a class type, each element holds one reference. During growth the class allocates a new buffer, moves the live prefix and releases the old allocation. The allocator stays at the same address. Final release destroys live elements in reverse order, releases the buffer and then destroys the allocator.

An owning parameter declared with `move`, as in `push_back(move defer value: T)`, allows the native caller to hand over an explicitly moved local's storage. For an indirectly passed value evaluated last, the callee can move directly from that slot into its final destination.

A deferred expression saves strict operands in source order. A parameter declared as `defer value: T` specializes on the producer's concrete closure or on the ready type `T`. The closure reserves a handle slot. If all bindings in the forwarding chain have only one use outside loops, this slot stays empty. The dispatcher passes the initialization destination through the ordinary result ABI to the factory or constructor.

Repeated reads, global bindings and uses in loops conservatively select a shared cache for that producer type. Each evaluation of the creating expression gets a fresh cache. Forwarding copies retain the same handle. The dispatcher records success or the original exception, including its payload. A successful void operation records completion. A by-value read copies the stored result, so a copy failure does not restart the producer. Recursive demand traps. This cache provides no cross-thread synchronization.

In `items.push_back(defer make_item(x()))` the caller evaluates `x()` before growth. The library reserves space, guards against reentry and demands the result at `construct_at`. Only successful construction advances the length and revision. Ordinary arguments still finish evaluation before entry. Existing elements move during growth according to `reserve`.

The [expression emitter](../src/mamba/src/code_generation/llvm/expressions.cpp) distinguishes accessing a live source in place from initializing fresh storage. For an address-sensitive result, `allocator<T>().construct_at(p, make_item())` passes the already evaluated address through the factory to its constructor. A conversion returning a fresh `T` can receive the same destination. A conversion returning `ref T` supplies a source for a copy. Parentheses preserve the distinction. An existing element being replaced stays live until the replacement is ready.

The [native optimizer](../src/mamba/src/code_generation/llvm/destination.cpp) removes a redundant relocation when the value passed to `construct_at` already occupies the requested address. It also skips aggregate writebacks on paths that constructed the result in place, including branches of `match`, `try` and `??`. For example, the fallback in `cached ?? make()` can receive the caller's result slot and still runs only when the optional is empty.

The [collection defaults](../src/stdlib/collections/vector.jvav) implement traversal in Jvav. The compiler specializes each method for its concrete receiver and lowers a range loop to calls to `iterator()`, `has_next()` and `next()`. A vector cursor checks the source version on each visit. Mapping reserves the input size when the receiver satisfies `sized`. Filtering grows the result as matches arrive.

The [LLVM emitter](../src/mamba/src/code_generation/llvm/expressions.cpp) passes a synchronous trailing block with a stack environment containing its entry address and references to capture slots. The callback reports exceptions through the native status parameter. Unwinding releases the cursor, retained input and partially constructed output.

## Native streams and value types

The external provider declares `struct stream_state` and `using stream = stream_state*`. Each stream uses a pointer owned by the provider. Copying the pointer shares the channel without extending its lifetime. Only the provider implementation needs the storage layout.

A `struct` is a value. Constructors support positional and named arguments and default values. A primary parameter marked `val` or `var` also declares a field. A field initializer can supply the field type by inference. A pointer field can refer to the enclosing type or a struct declared later. Embedding a struct in itself by value would require infinite storage and is rejected.

```jvav
struct node {
    val key: int
    var next: node*
}
```

Given a `node*` named `p`, `p.next` and `(*p).next` select the same field. Taking `&p.next` yields a pointer to that slot. A `view node*` permits reading both fields but prevents replacing either. Assigning a struct copies its pointer values without allocating or copying the pointed-to objects. The native backend uses the field offsets and padding of the target layout.

An ordinary `n: node` receives a read-only value. `n: view node` provides read-only access to it and restricts escape. `n: mut node` permits writing to `n.next`. A `mut var` field permits writes through a read-only receiver. External declarations retain their platform ABI.

A local `val b = a` fixes the stored value independently of `a`. A structure follows its copy or move rules. A copied class reference keeps the same object alive. `ref b = a` provides read access to the existing slot. `mut ref b = a` can also write that slot. An explicit `return ref` ties the result to the storage of the receiver or an argument. The compiler checks those sources, including declared `ensures result from` contracts.

Ordinary structure methods access the receiver in place. A `view fun` accepts read-only or writable receivers. A `mut fun` requires writable access. Omitted access modes are inferred from the body. A method without virtual dispatch needs no dispatch slot. The [polymorphism backend](../src/mamba/src/code_generation/llvm/polymorphism.cpp) handles virtual calls and erased values. The [lifetime backend](../src/mamba/src/code_generation/llvm/lifetime.cpp) tracks completed construction, destructive moves and cleanup on normal and exceptional exits.

The [stream API](../src/stdlib/README.md#system-streams-and-integer-formatting) uses buffered input and output without the managed object allocator. Hosted builds line-buffer terminal output and fully buffer redirected output. Normal returns from `main` flush standard output after computing the return value. Check an explicit flush when write errors should affect that value. The optional external provider uses [three stream getters](../src/stdlib/system/stream.h) and retains control of buffering and final delivery.

## Async functions and coroutines

On desktop and freestanding native targets, the [LLVM backend](../src/mamba/src/code_generation/llvm/async.cpp) uses stackless suspension. Manual coroutines and generators run on the calling thread without an event loop. A parameterless `async fun main()` drives the default scheduler until its own completion. Explicit [schedulers](../src/stdlib/README.md#schedulers-and-thread-pools) maintain independent queues and timers on the same event thread. A synchronous entry point does not implicitly run it. Blocking calls and CPU-intensive work delay other tasks, even after a timer expires.

Each [scheduler step](../src/stdlib/detail/async.jvav) waits at most until the first timer deadline, delivers external events, completes expired timers and resumes at most one queued frame. Runnable work limits the wait to zero so a yielding task cannot starve child exits. The [desktop reactor](../src/stdlib/detail/async_reactor.jvav) opens its OS queue on the first child or worker registration and closes it after the last one. The [freestanding provider](../src/stdlib/detail/async_provider.jvav) accepts application callbacks for the clock and idle wait. Firmware and kernel entry points can [drive the executor explicitly](../src/stdlib/README.md#events-and-freestanding-execution) without a system clock or an OS event queue. Frames still require storage from the program's heap.

The frame must own its arguments. Parameters bound to argument storage, raw pointers, structures and fixed arrays are unsupported as parameters. Results and generator elements can be booleans, integers up to 64 bits, floating-point values, enumerations, non-optional shared references or structures without reference fields. Async functions and manual coroutines also support `void` completion. Cancellation is cooperative. Forced cancellation and scheduling a single executor across multiple threads are unsupported.

The native backend reserves aligned space for a structure in the same allocation as the completion or cursor. This storage stays valid when the producer frame is released. Each successful `await` or `result()` copies the stored structure, so the type must support implicit copying. A failed copy leaves the stored outcome intact. If a copy constructor closes a manual coroutine through another handle, the coroutine closes immediately and destroys its stored result after the last active copy finishes or throws. Both generator kinds move the buffered structure into the caller on `next()`. They accept move-only elements. Closing a cursor destroys any unconsumed element.

[Custom await operators](../src/stdlib/README.md#asynchronous-tasks) produce an ordinary task before the suspension point. The same protocol works with a freestanding executor. [Native threads](../src/stdlib/README.md#native-threads) require a desktop host. A worker resumes a private manual frame, which stores either the return value or the exception. Only the joining thread reads it after the OS join. On Darwin and Linux an atomic handshake between registration and completion sends one kqueue user event or one eventfd write, even when the worker finishes first. Windows registers the thread handle with the existing completion port. The executor dispatches these notifications and resumes the waiting tasks.

`when_all` joins tasks that have already started. The [runtime](../src/stdlib/detail/async.jvav) consumes completed inputs in argument order and records the first failure. It saves the remaining handles in one frame only if an input is pending. The same continuation handles subsequent inputs. A join of void tasks returns this completion directly. A value join awaits it once and reads the shared results only on success.

`when_any` scans for ready inputs once. If all are pending, one frame holds a separate observer for each input. The first completion records its index and queues that frame once. On resumption the frame detaches every observer and releases the input handles. The operation neither reads their results nor cancels the remaining work. Timeout helpers remove their own losing timers. `yield_now` queues a continuation without reading the clock.

See the [draft](draft/J0001R1.pdf) for `[stmt.async]` and `[stmt.yield]`. The library examples in `[lib.async]`, `[lib.coroutine]` and `[lib.generator]` show how to join timers, resume a computation and stop iteration early.

## Protected memory access

On hosted x86-64 and AArch64 desktop targets, a handler naming `std.system.fault.system_fault` or a member protects the corresponding `try` body, including synchronous calls on the same thread. [Exception analysis](../src/mamba/src/code_analysis/binding/exceptions.cpp) follows calls from these regions and generates private guarded entries for paths that can fault. A separate result carries a fault through Jvav cleanup and handler selection. Ordinary calls keep their signatures. Faults do not affect inferred exception sets or `noexcept`. An explicit `throw` of an enum value still raises an ordinary exception.

Only explicit fault patterns participate in fault dispatch. A false guard resumes the search. Catch-all handlers, `try?` and `try!` do not consume faults. Guards and handler bodies can be protected by an outer handler. Protection ends at suspension or a change of thread. Unmatched faults and `fastfail()` remain fatal.

* Guarded integer division and remainder check for a zero divisor. Span and dynamic array indexing check the range. These checks work even when the hardware would silently return a value. Compile-time errors are unchanged.
* [LLVM lowering](../src/mamba/src/code_generation/llvm/fault_access.cpp) uses small leaf routines for mapped transfers and protected direct loads and stores through spans and pointers. Recovery checks the saved instruction address, transfer direction and byte range. A match resumes at the leaf's return instruction. These operations need no jump buffer. This path excludes accesses through borrowed references and implicit resource management. A failed write can be partial. Delayed writeback errors still require a separate `flush()`.
* For native instructions, external calls, floating-point operations, volatile accesses and atomic operations, lowering isolates the operation from argument evaluation and Jvav cleanup. Volatile accesses retain their width and atomics retain their memory ordering. Windows uses an SEH filter. Linux and macOS use a thread-local stack of saved signal contexts. Only [recognized synchronous causes](../src/mamba/include/code_analysis/binding/native_faults.h) qualify. Masked floating-point exceptions cause no delivery. The fatal trap has a separate instruction address even when a native call re-enters Jvav.

On Linux and macOS, mapped transfers require `SIGBUS`. Direct accesses also require `SIGSEGV`. Native boundaries additionally require `SIGILL`, `SIGTRAP`, `SIGFPE` and, on Linux, `SIGSYS`. Each signal has an independent `pthread_once` initializer. Installation requires the default disposition and failure is sticky. Keep the image loaded and the signals unblocked. Leave installed handlers under implementation control. A debugger can stop before delivery. The [status ABI](../src/stdlib/detail/status_abi.h) records the signal domain and cause or the Windows NTSTATUS.

Use native recovery only when the operation can safely be abandoned. The POSIX handler returns to the innermost native boundary with [siglongjmp](https://man7.org/linux/man-pages/man3/longjmp.3.html). It skips intervening foreign cleanup. Leaving a non-async-signal-safe function this way can make further calls unsafe. Recovery cannot restore resources, locks or data modified by foreign code. Stack exhaustion, corrupted process state and asynchronous signals are outside this contract.

The [native fault classifiers](../src/stdlib/memory/fault.jvav) interpret records independently of the recovery path. The Windows classifier takes [ExceptionCode](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-exception_record). For an in-page error the transfer routine instead preserves the underlying status from `ExceptionInformation[2]`. The [Linux](https://github.com/torvalds/linux/blob/master/include/uapi/asm-generic/siginfo.h) and [Darwin](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/sys/signal.h) classifiers interpret signal numbers and codes without inspecting registers. In particular, Darwin arm64 can report `BUS_ADRALN` for a page failure. The recovery handler additionally checks the saved syndrome, instruction and address. Adding an enum member never enables recovery.

### Standalone ELF and UEFI faults

On x86-64 and AArch64, standalone ELF kernels and UEFI kernels after `ExitBootServices` own the [interrupt entries](../src/stdlib/intrinsic/README.md#recovering-synchronous-faults). Use `--no-simd --no-red-zone` for the kernel and the code it can interrupt. A handler offers unresolved synchronous faults to `dispatch_fault`. The handler does not run any Jvav cleanup. It redirects the saved PC to a recovery instruction and writes a private status in RAX or X0. Returning through `iretq` or `eret` lets the protected operation return that status to the caller. Normal scope cleanup and explicit fault matching then run outside the handler.

The read-only recovery table contains four 64-bit words per row. They give the first PC, exclusive limit, recovery PC and allowed operation kinds. Transfer entries cover only the user operand and check the access direction when the architecture supplies it. Other native operations use isolated code with a common return path. Register-only native leaves with a straight-line stack-neutral body and a final `ret` can be placed inside this region. Foreign bodies and unregistered instructions remain the kernel's responsibility. No POSIX signal handler, per-thread jump buffer or Windows personality is required.

For UEFI the COFF linker orders the start marker, records and end marker in `.jvf$A`, `.jvf$M` and `.jvf$Z`. The resulting `.jvf` section contains absolute addresses with PE base relocations. Keep the loaded image mapped at the addresses established by the firmware. The kernel installs its own IDT or EL1 vectors before relying on hardware recovery.

For standalone ELF keep the `jvav_faults` section at its linked address. With a custom linker script that merges or renames sections, define the two bounds explicitly inside a read-only output section.

```ld
. = ALIGN(8);
__start_jvav_faults = .;
KEEP(*(jvav_faults))
__stop_jvav_faults = .;
```

## Exception propagation

Mamba infers which enumeration members and runtime failures can escape each function. An empty set keeps the ordinary signature, whether or not the declaration spells `noexcept`. For a nonempty set the initial IR passes the address of a caller-owned status containing a local 32-bit exception identity followed by a word-aligned native cause. Zero identity means success. The caller dispatches to the first matching handler or propagates both fields after cleanup.

On x86-64 and AArch64, direct calls can use a smaller physical result. The lowering pass inspects all stores to the output. If none can carry a native cause, it can return a scalar error code. With one known exception the status can be a single failure bit. A pointer result can instead reserve a failure marker when every successful result excludes that marker. Unknown writes and forwarded causes retain both fields. A void function can return those fields directly. Unsupported signatures and indirect calls retain the output pointer.

A materialized `exception` uses a pointer to static member metadata and a `uintptr` payload. Copies and rethrows require no dynamic storage. A typed enum handler binds the member alone. A catch-all binding also retains the native cause. Equality and type tests inspect identity alone. The desktop runtime translates a saved code on demand when reading `message` or reporting an uncaught exception. Standard library members and built-in failures have static descriptions. A missing or unusable translation falls back to that description, then to the qualified name. In the 64-bit desktop payload of the bundled network and device errors, the high words `0x4a560001` through `0x4a560004` identify resolver, ALSA, OSStatus and Npcap statuses respectively. The low 32 bits retain the original signed status. Application-defined enums use all bits of `uintptr`.

The bootstrap compiler still passes the member alone. Its native frame adapters read only the identity from the runtime status. In that profile, `code` is zero and the string properties fall back to the original type and member names.

Exception codes and signature selection are local to a compilation. Rebuild calling and called modules together. Rebuild callers when the set of escaping exceptions or the result representation changes. Use a checked `noexcept` wrapper at a foreign boundary and translate failures into the host API's own representation.

`try f()` explicitly marks ordinary exception propagation. It adds no handler or runtime overhead. `try!` emits a trap on the failure path. An optional uses a spare representation when available or an inline presence tag and a payload. Nested optionals preserve each empty state. A failed `!!`, ordinary access through an absent optional, or failed runtime type check in `as` propagates a catchable exception. A direct `try? f() ?: fallback` branches to the fallback without allocating an intermediate optional.

A global Jvav `main` may propagate an exception. In that case, Mamba generates a native entry wrapper that supplies the exception slot. A normal return preserves the `int` result. A `void` return or reaching the end of `main(): int` gives status 0. An escaping exception writes its name to standard error in the compiler's selected language and returns status 1. Jvav calls to `main` still propagate to the caller's handlers. An explicitly `noexcept` entry must handle all exceptions itself.

```jvav
enum input_error { missing }

fun read_value(): int { throw input_error.missing }
fun main(): int = try read_value()
```

With `--locale en`, this example reports `uncaught exception 'input_error.missing'`. Run [the native regression suite](../src/mamba/tests/native/verify.py) on macOS or Linux with `python3 src/mamba/tests/native/verify.py build/mamba` to exercise the entry wrapper and wide integer arithmetic at `-g -O0`.

## Constant-time functions

On x86-64 and AArch64, the LLVM backend marks each `constant_time` definition `noinline` and `optnone`. The front end checks the instantiated body, including calls to other checked functions. Recursive calls are rejected. The bundled byte comparison and zeroing functions are trusted separately. Their addresses and lengths are public.

After the ordinary optimization pipeline, [a dedicated pass](../src/mamba/src/code_generation/llvm/constant_time.cpp) promotes eligible nonescaping stack slots to SSA values. It can inline small scalar functions with no memory accesses or conditional control flow into other checked functions. The tied-register barriers stay in place. At `-O2` and `-O3` the pass can also expand short, fixed-trip public loops within a per-function code size budget. It forms loop-closed SSA first so values used after the loop come from the correct iteration. Scalar replacement can then split local aggregates accessed at fixed offsets, preserving the control-flow graph. All these transformations are disabled at `-O0`.

The backend verifies the original IR and checks the transformed IR again. If a constant-time check rejects the candidate in IR or during object emission, the compiler discards it and retries once without the dedicated pass. The retry runs the same checks and must pass before the compiler writes output.

A conditional with two direct scalar returns can become a masked choice when each result is a name or literal. Both values are read. Boolean-to-integer casts and generated masks use an empty inline assembly barrier with a tied input and output register. The generic multiplier expands one masked shift and addition per operand bit. It omits high bits known to be zero after a zero extension or a constant mask. For a constant operand it emits shifts and additions only for the set bits. These choices depend solely on compile-time information. This avoids relying on the timing of a hardware multiplier and can increase code size substantially.

Integer `/`, `%`, `/=` and `%=` require a compile-time proof that the divisor is nonzero. Both native backends use [restoring division](../src/mamba/include/code_generation/fixed_division.h) with one step per operand bit. Each step compares unsigned magnitudes and subtracts a masked divisor. The quotient uses the combined signs of the operands and the remainder uses the dividend's sign. LLVM uses the same register barrier as masked selection for each comparison bit. A nonzero precondition places an obligation on the caller and leaves the divisor secret.

The compiler marks branches for fixed loop tests and public byte-span bounds checks. An invalid span index still traps. Linked IR is checked before and after any optimization pipeline. A `select`, an unmarked conditional branch, integer multiplication or division, remainder or an unapproved call causes compilation to fail.

The IR checker independently traces the operands of conditional branches, memory addresses, allocation sizes, shift counts and span arguments back to their sources. A `jvav.public` branch marker alone cannot establish that the condition is public. The address of a directly bound argument and the address and length of a `jvav.span` parameter are public. Ordinary data parameters, buffer contents and runtime call results are secret. The tied-register barrier preserves the classification of its input.

For a local stack slot, the checker follows every store, including loop updates. It requires direct accesses and rejects dependencies on a slot whose address escapes. Unknown dependencies fail the check. The analysis can therefore reject a safe program that reuses the same slot for secret and public values.

For object output, an LLVM machine function pass runs immediately before the target assembly printer. It checks instruction families, direct call targets and the IR origin of conditional branches. An unknown opcode or a skipped function check prevents output. The self-hosted AArch64 object backend checks encoded words as it writes them, including branch fixups. Other self-hosted targets cannot emit checked functions.

The LLVM pass sees machine instructions before final pseudo-instruction expansion, assembly and linking. It does not prove register or address dependencies in the final binary or processor latency. An exported IR file receives only the IR checks. Review the deployed code, target and caller before handling secrets.

## Inline calls

Mamba expands direct calls after linking the input files, before it writes IR or an object file. An `inline` function is expanded regardless of size when possible. A recursive call or a declaration without a body can keep its call silently. A `forceinline` function must have a body and every call must expand. A cycle consisting entirely of such functions is an error. Both modifiers preserve exported definitions for host callers.

## Memory orders

Use `atomic_thread_fence(memory_order.release)` to emit a release fence. The argument has type `memory_order` and can also come from a variable or a function call. A fence orders memory accesses. It does not make a load or store atomic.

Mamba emits no fence for `relaxed`. The remaining orders `acquire`, `release`, `acquire_release` and `sequentially_consistent` map to LLVM `acquire`, `release`, `acq_rel` and `seq_cst` fences respectively. A runtime order is evaluated once and dispatched to the corresponding fence. External signatures cannot use `memory_order`.

## Native symbol attributes

Use the LLVM backend to place a top-level function or global in an object-file section, preserve it during linking or publish a stable symbol name.

```jvav
[section(".meta"), keep]
private val signature: byte[4] = {74, 86, 65, 86}

[export("boot_entry"), section(".init.text")]
private fun start(): int = 0

[export]
var boot_count: uint32 = 0
```

- `[section("name")]` selects an input section. An unused private definition may still disappear. The linker controls the final section name, address and permissions. On Mach-O a single name uses `__TEXT` for code and `__DATA` for data. An explicit pair such as `"__DATA,__meta"` selects both names, with a limit of 16 bytes each.
- `[keep]` preserves the definition during optimization and section garbage collection, with its existing linkage. The linker must support retention for the target (for example, GNU retain on ELF). An archive member still has to be selected for linking.
- `[export]` uses the unqualified declaration name. `[export("name")]` sets the name explicitly. Both imply retention and give the symbol external linkage. Windows uses DLL export directives. Platform symbol decoration and the final linker's dynamic export policy still apply. The Jvav visibility, calling convention and data layout are unchanged.

For bytes that a loader reads before initialization, use a fixed array of integer literals as above. The array occupies the section directly. A pointer or handle places only its value there. Dynamic initializers still require module startup.

Save the example as `symbols.jvav` and inspect its ELF data with an LLVM toolchain.

```sh
build/mamba -c -O2 --target x86_64_linux symbols.jvav -o symbols.o
llvm-objdump -s -j .meta symbols.o
llvm-nm symbols.o
```

## External functions

Use a top-level `extern` declaration for a function implemented in another library. This `main.jvav` calls the C standard library function `putchar` to print the letter A followed by a newline.

```jvav
extern "" fun putchar(character: int): int

fun main(): int {
    putchar(65)
    putchar(10)
    return 0
}
```

On macOS, compile and link the example with the following commands. It passes only integers, so you can omit the Jvav string runtime.

```sh
build/mamba -c main.jvav -o app.o
clang app.o -o app
```

Several functions can share an ABI. Replace the single declaration above with this block to make both `getchar` and `putchar` available.

```jvav
extern "C" {
    fun getchar(): int
    fun putchar(character: int): int
}
```

| Declaration | Calling convention |
| --- | --- |
| `extern ""`, `extern "C"` | The target platform's C ABI |
| `extern "system"` | `stdcall` on 32-bit x86 Windows and the C ABI on other targets |

The double quotes are required. Mamba stores the ABI on the declaration and uses it when emitting LLVM declarations and call instructions. Functions in an `extern` block share the namespace of other top-level functions. Two functions with the same name produce a duplicate declaration error even if their ABIs differ. External functions cannot have bodies.

Scalar parameters and results include `bool` (C `_Bool`), `float`, `double`, signed and unsigned integers of 8, 16, 32 or 64 bits, native handles, pointers and compatible callbacks. Write `void` or omit the result for a procedure. A pointer parameter or result normally requires an `unsafe` block. The caller must respect the library's ownership, length and alignment requirements.

Linked declarations also support fixed-layout records by value on x86-64 and AArch64. Match the C definition's field order, widths, packing and alignment. The LLVM backend selects register classes, stack arguments, temporary copies and hidden result pointers for the target. By-value records exclude alignments above 16 bytes, spans and top-level fixed arrays. Dynamic imports pass records by address.

`ref` and `mut ref` on an external parameter or result use a native pointer to its storage. The declaration can describe a result that refers to an argument with `ensures result from data`. Calling a function with an unannotated external reference result requires `unsafe`. See the [reference rules](draft/chapters/access.tex).

### C strings and variadic calls

```jvav
extern "C" fun printf(format: view char*, ...): int

fun main(): int {
    val level: uint8 = 7
    unsafe {
        discard printf(c"level=%d name=%s\n", level, c"Jvav")
    }
    return 0
}
```

Use `c"..."`, `cu"..."` and `cU"..."` for pointers to static, read-only UTF-8, UTF-16 and UTF-32 data. Their types are `view char*`, `view char16*` and `view char32*`. Each has one trailing zero code unit and requires no managed string allocation. The contents use character escapes, including `\n`, `\xNN`, `\uNNNN` and `\UNNNNNNNN`. Embedded zeros are rejected.

A linked variadic function needs at least one fixed parameter. Handwritten variadic declarations require `unsafe` even when the fixed parameters are integers. Use positional arguments without defaults. The trailing arguments accept native pointers, `null`, function pointers, `float`, `double`, `bool` and the integer widths above. Narrow integers and Boolean values promote to `int`. A `float` promotes to `double`. The caller must match the resulting types to the callee's expectations. For checked literal formats, [import the system declaration of printf](#calls-checked-at-the-import-boundary). A variadic function cannot serve as a callback.

Managed values are excluded except for an opaque class returned by an explicitly `unsafe` native factory. A declaration such as [`class file_mapping`](../src/stdlib/io/file_device.jvav) has no field list or Jvav constructor. The factory transfers one owned reference or a null handle for an absent resource. An ordinary OS handle or data pointer cannot serve as that reference. The [file implementation](../src/stdlib/detail/file.jvav) attaches the original address, byte count and unmap operation to this reference.

A newly constructed class instance starts with one owner. A local copy can omit a retain when another owner keeps the instance alive for all its uses. Passing a class reference to an ordinary parameter permits retention when the source allows it. Storing the reference in a separate owning slot acquires a share. Returning a named local owner transfers it to the caller. Scope exit releases owning slots only. When the compiler cannot prove a shorter lifetime or exclusive ownership, the shared layout counts additional owners and the last release destroys the object. For [mapped files](../src/stdlib/README.md#memory-mapped-files), the span refers to the owner's storage. A temporary owner lasts through the full expression. Bind the file to a local `val` to keep a span across expressions.

By default the external symbol is the unqualified function name. Mamba checks calls against the Jvav declaration. Check the parameters, return type and calling convention against the external library and supply the implementation at link time.

### Static native imports

Use `extern "system" import "library!symbol"` to bind a local name to one native function. For a group, specify only the library and use the native names in the headers.

```jvav
extern "system" import "kernel32.dll!ReadFile"
fun read_file(file: uintptr, buffer: void*, count: uint32,
              read: uint32*, overlapped: void*): int

extern "system" import "kernel32.dll" {
    fun GetLastError(): uint32
    fun CloseHandle(handle: uintptr): int
}
```

Both a direct call to `read_file` and a use of its function address reference `ReadFile`. The ABI still controls target-specific decoration. The library name is a filename or short library name. Supply search directories to the linker separately. Each distinct library is requested once in declaration order, even if its declarations are unused.

| Object format | Declaration example | Link request |
| --- | --- | --- |
| COFF | `"kernel32.dll!ReadFile"` | `/DEFAULTLIB:kernel32.lib` in `.drectve`. Mamba supplies this import when [linking an executable directly](#windows-executables). For a separate linker, provide a matching import library. The LLVM backend uses `dllimport` for `.dll`, `.exe` and `.sys` images and requests the corresponding `.lib`. An explicit `.lib` keeps ordinary symbol references. |
| Mach-O | `"libSystem.dylib!getpid"` | `LC_LINKER_OPTION` with `-lSystem`. Conventional `libNAME.a` and `libNAME.dylib` names both request `-lNAME`. |
| Mach-O | `link "AppKit.framework"` | One `LC_LINKER_OPTION` containing the two arguments `-framework` and `AppKit`. Static native imports use the same suffix rule. |
| ELF | `"libm.so.6!cos"` | `.deplibs` with the library name for linkers such as LLD. For a linker that ignores this section, pass `cc main.o -l:libm.so.6 -o main`. For a short name such as `"m!cos"`, pass `-lm`. |

On Linux the VS Code build and mixed Jvav/C++ driver also pass the library arguments explicitly. The standalone `-c` command stops at the object file. The final linker chooses the provider using its usual search order. Where both static and shared libraries are available, use linker options to control the choice. A DLL import can depend on a shared library at process startup. There is no explicit runtime loading or optional symbol lookup in this declaration.

### Dynamic native imports

Use `dynamic import?` when an export may be absent. The call checks availability before it evaluates any argument. For a scalar result, use `?:` to supply a value on a miss.

```jvav
extern "C" dynamic import? "plugin.dll!score"
fun score(x: int): int

fun points(x: int): int {
    return score?.(x) ?: 10
}
```

`score?.(x)` has type `int?`. A native return of zero is present. The compiler rejects `score(x)` and taking the address of a dynamic import. Optional imports support `void` and external result types with an optional representation. A successful reference result copies the referenced value into the optional. If lookup fails, argument evaluation is skipped. A missing `void` call has no effect. An optional block uses `dynamic import? "plugin.dll" { ... }` and makes every member optional.

Use `else` when the caller should see an ordinary function. The fallback can forward to a function with matching parameter and result types or run a Jvav block with the parameters in scope.

```jvav
extern "system" import "kernel32.dll!GetSystemTimeAsFileTime"
fun coarse_time(time: void*)

extern "system" dynamic import "kernel32.dll" {
    fun GetSystemTimePreciseAsFileTime(time: void*) else coarse_time
}

extern "C" dynamic import "plugin.dll!add"
fun add(a: int, b: int): int else { return a + b }
```

The required form evaluates arguments once. Only a missing library or export selects the fallback. A native error return is passed through. Exceptions from argument evaluation and fallback code propagate normally. A required import without `else` raises `dynamic_import_error` on a miss. Use a catch-all handler or, for a supported value type, `try?`. A file initializer must handle the error. If it escapes `main`, the native entry wrapper reports it and exits with status 1. Raw-pointer calls retain the usual safety requirements.

The [LLVM backend](../src/mamba/src/code_generation/llvm/dynamic_imports.cpp) shares a library handle per filename and resolves each export on first use. Concurrent callers share the first published result, including a miss. Successful loads stay resident until exit. Supplying the library later does not retry a cached miss. The requested library and symbol do not generate a static link request.

Use literal filenames without paths and exact export names. The hosted backends use the following loaders.

| Target | Lookup and linking |
| --- | --- |
| Windows | The resident `kernel32.dll` uses `GetModuleHandleW`. Other DLLs use [LoadLibraryExW](https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-loadlibraryexw) with `LOAD_LIBRARY_SEARCH_DEFAULT_DIRS`, which requires KB2533623 on Windows 7. Exports use `GetProcAddress`. |
| Linux | [dlopen](https://man7.org/linux/man-pages/man3/dlopen.3.html) and `dlsym` use the system loader. Link standalone objects with `cc main.o -ldl -o main`. The VS Code build and mixed Jvav/C++ driver supply `-ldl`. |
| macOS | `dlopen` and `dlsym` use the platform loader. Supply the export name without a Mach-O underscore prefix. |

For [runtime libraries installed by Lakers](kdj.md#runtime-libraries-for-an-explicit-target), Mamba prefixes the filename passed to `dlopen` with [`$ORIGIN/`](https://man7.org/linux/man-pages/man8/ld.so.8.html) on glibc Linux and `@loader_path/` on macOS. This lets the executable find a sibling library from any working directory. Windows already searches the application directory.

The standalone machine-code and managed backends reject dynamic imports.

## From control-flow graphs to a module

C++ callers link against `mamba_llvm` and include [llvm.h](../src/mamba/include/code_generation/llvm.h). [`emit_llvm`](../src/mamba/src/code_generation/llvm/backend.cpp) reads a complete `compilation_context`. Front-end errors stop generation. Warnings allow it to proceed. LLVM verifies the module before the backend writes it.

The backend starts after front-end analysis returns. For a single file, it generates the target module directly. For multiple files, it uses an [LLVM thread pool](../src/mamba/src/code_generation/llvm/module.cpp). Each task owns an `LLVMContext` and a module. Workers deliver bitcode to a thread that reads and links the modules in input order. The number of tasks in flight is bounded by the thread pool's concurrency. Workers can generate later files while the linker merges earlier modules. Verification and output of the final module run serially.

[Function generation](../src/mamba/src/code_generation/llvm/function.cpp) looks up parameters, local variables and file-local globals by symbol ID. It allocates storage for parameters and locals at function entry. Initializers run at their original positions in the control-flow graph. The backend emits only reachable basic blocks. Each file has a separate initializer for its top-level statements. A constructor in the merged module calls these initializers in input order.

[Expression generation](../src/mamba/src/code_generation/llvm/expressions.cpp) uses the operators and conversions selected during binding. Integers use their declared width, with `int` mapping to `i32`. [Character types](lexer.md#character-types-and-literals) use `i8` for `char` and `char8`, `i16` for `char16` and `i32` for `char32`. Boolean values use `i1`. Binary32 and binary64 use LLVM `float` and `double` respectively. Outside `constant_time` functions, integer division checks for zero before dividing and handles the minimum signed value divided by −1 with wraparound. The front end splits short-circuit conditions into branches. For `&&` and `||` in value expressions, the backend emits branches and merges the results with a `phi` instruction.

## String ownership

In optimized native code without debug information, the [LLVM backend](../src/mamba/src/code_generation/llvm/destination.cpp) can defer building the contiguous result of `a + b + c` until it knows how the result is used. A stored string can use one allocation. A consumer that accepts separate parts can avoid allocating the concatenated string entirely, including through a single-use local.

```jvav
val message = prefix + name + suffix
println(message)
```

The standard UTF-8 `print` and `println` overloads can consume a single such item on standard output, a system stream or a `byte_buffer`. The stream stays locked through the entire write. The byte buffer checks space for all parts and the optional newline before publishing its new size. Length and emptiness queries, owning-string equality and the standard `hash_code()` also support segmented UTF-8, UTF-16 and UTF-32 strings. Equality compares the bytes across differing part boundaries. Hashing carries the running hash across code units in order.

The optimizer keeps the operands alive through the consumer and checks the total byte length for overflow. It can look through a small visible function returning the concatenation of two arguments or literals. It groups up to 64 owning strings at a time and stops at control-flow boundaries, unknown calls and other side effects. Multiple readers, escaping addresses and concatenations involving non-owning views retain their ordinary materialization paths.

The [string implementation](../src/stdlib/detail/text.jvav) stores immutable UTF-8, UTF-16 and UTF-32 strings behind opaque pointers. A null pointer represents the empty string. The object stores the byte length separately and preserves embedded zeros. The [LLVM emitter](../src/mamba/src/code_generation/llvm/text.cpp) places literal objects in read-only static storage. Their zero allocation size tells the runtime to skip reference-count updates.

A [string view](../src/stdlib/README.md#strings-and-views) consists of the first byte address followed by a native-sized byte count. Its ABI occupies two words for every encoding. Slicing adjusts the address and count. Copying or dropping a view, including a view in an array, performs no reference counting. Recompile all callers and callees together when changing from the previous three-word layout.

The [lifetime analysis](../src/mamba/src/code_analysis/binding/view_lifetime.cpp) tracks storage dependencies across assignments, control-flow joins and function returns. A temporary owning value used as a view argument lives until its full expression completes, including exception cleanup. A view cannot extend that lifetime.

- Each owning string slot owns one reference to the underlying storage. Reading retains a reference. Writing releases the old value and takes ownership of the new one.
- Jvav functions take ownership of string arguments and transfer one reference to the caller when returning a string. Discarded expression results are released after evaluation.
- Local string slots are cleaned up on function exit and global slots at module destruction. The [native lifetime policy](#concurrent-class-lifetimes) also applies to the underlying managed storage. The [native allocation policy](#native-allocation) controls allocation failure and storage size overflow.
