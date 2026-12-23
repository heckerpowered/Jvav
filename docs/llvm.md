# LLVM backend

Use the LLVM backend to inspect intermediate representation, compile a native object file or [build an executable](#native-executables) for the host or another target.

## Build requirements

The examples use a [source build](../CONTRIBUTING.md#build-from-source). In an extracted toolchain, use `bin/mamba` for the compiler.

By default, CMake looks for LLVM using `llvm-config --cmakedir` and its package search paths. Set `LLVM_DIR` to the directory containing `LLVMConfig.cmake` to select a specific installation. If CMake cannot find LLVM or you set `MAMBA_ENABLE_LLVM=OFF`, the options `--emit-llvm` and `-c` are unavailable. The front end, language server, [JVM and .NET backends](managed.md) and [Jvav-defined machine targets](../src/stdlib/intrinsic/README.md#native-aarch64-objects) work independently of LLVM.

For [mixed C++ builds](#mixed-c-builds), install the matching Clang development libraries and `clang++`. CMake looks for `ClangConfig.cmake` alongside the LLVM package. Use `Clang_DIR` for a separate installation of the same version or `MAMBA_ENABLE_CLANG=OFF` to omit C++ support. At runtime, set `MAMBA_CLANGXX` to an absolute executable path to override the configured driver. Mamba falls back to `clang++` on `PATH` if the configured driver is absent.

## Integer widths

The front end and language server accept `bitint(N)` and `ubitint(N)` for positive widths through 8,388,608 bits, the maximum of [LLVM IntegerType](https://llvm.org/doxygen/classllvm_1_1IntegerType.html). This range also applies to widths supplied by template arguments. Arithmetic retains the declared width. For example, adding one to the maximum `ubitint(65536)` produces zero.

This limit describes the IR type. Compiling operations on very wide values can require substantial memory and time. On AArch64, object emission uses LLVM's DAG path for integers wider than 128 bits to avoid deep recursive instruction selection at `-O0`. This preserves the declared width and debug information. The [managed backends](managed.md) and the machine description language have separate restrictions on run-time integers and register sizes.

## Command line

| Command | Result |
| --- | --- |
| `build/project main.jvav math.jvav` | Run front-end analysis and report diagnostics. |
| `build/project main.jvav -o app` | Build and link a native executable for the host. |
| `build/project --target aarch64_linux main.jvav -o app` | Build and link a Linux ARM64 executable. |
| `build/project --target x86_64_windows main.jvav -o main.exe` | Build a Windows x64 console executable with Jvav startup and LLD. |
| `build/project main.jvav math.cpp -o app` | Build and link a mixed executable for the host. |
| `build/project --target x86_64_windows Calculator.jvav math.cppm -o calculator.exe` | Cross-compile a mixed executable with MinGW-w64. |
| `build/project --emit-llvm main.jvav math.jvav -o app.ll` | Emit one module as textual LLVM IR. |
| `build/project --emit-llvm main.jvav -o -` | Write IR to standard output and diagnostics to standard error. |
| `build/project -c main.jvav math.jvav -o app.o` | Emit a relocatable object file for the host platform. |
| `build/project -g -O0 -c --project . -o app.o` | Emit a project object with source locations, parameters and local variables for debugging. |
| `build/project -c --target x86_64_windows main.jvav -o app.obj` | Emit a Windows x64 COFF object from any supported host. |
| `build/project -c --target aarch64_linux --cpu-feature sve sum.jvav -o sum.o` | Enable SVE for an AArch64 ELF object. |

With `-c` or `--emit-llvm`, omitting `-o` writes to the current directory using the first input file's name with the extension replaced by `.o` or `.ll`. Place filenames that begin with a hyphen after `--`. The driver replaces an existing regular output file only after successful generation. It refuses to overwrite an input file.

Named arguments and defaults use the full function signature. For example, a call to `resize(width: 800)` with a default height of `width * 9 / 16` passes both `800` and `450`. A runtime default can call a function generated in the declaring module. After linking the input modules, the compiler gives these functions internal linkage. A foreign caller must supply every runtime argument. Changing a default does not update existing callers that folded its value. Recompile callers when defaults change.

The `-c` option stops at the object file. Supply an entry point appropriate for the target platform. The backend emits a process entry wrapper only for a [Jvav `main` that can propagate exceptions](#exception-propagation). For example, link a macOS program with `clang app.o -o app`. The object includes the Jvav code it needs. The platform linker still supplies the normal process startup.

Use `-g` with `-c` or `--emit-llvm` to include debug information for the input files. Pair it with `-O0` for source stepping. Optimizations can remove variables or combine several source statements. On macOS, run `dsymutil app -o app.dSYM` after linking while the object file is still available. The [VS Code extension](../src/vscode/README.md#run-and-debug) performs these steps for F5.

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
build/project --emit-spirv vertex --entry vertex --shader-f32 Color.jvav -o color.vert.spv
build/project --emit-spirv fragment --entry fragment --shader-f32 Color.jvav -o color.frag.spv
```

`--entry` selects a parameterless Jvav function returning `void`. It defaults to `main`. Use `pName = "main"` for each emitted Vulkan pipeline stage. Provide different output paths when compiling several stages from one file. The default file name replaces the source extension with `.spv`. Use `-o -` to write binary output to stdout.

Stage interfaces use 32-bit floating-point vectors. By default, runtime `double` expressions use double precision and may require the Vulkan [shaderFloat64 feature](https://docs.vulkan.org/spec/latest/chapters/features.html). With `--shader-f32`, runtime floating-point values use single precision and may round differently. The Jvav front end still folds constants at source precision.

### Compute

Save the following function in `Increment.jvav`. Bind a writable storage buffer at set 0, binding 0. Each workgroup contains one invocation. Dispatch `(N, 1, 1)` groups for a buffer of at least N unsigned 32-bit elements.

```jvav
import std.vulkan

fun main() {
    val i = global_id(0)
    buffer_write(0, i, buffer_read(0, i) + (uint32)1)
}
```

```sh
build/project --emit-spirv compute Increment.jvav -o increment.comp.spv
```

### Supported shader operations

| Stage | Operations in [std.vulkan](../src/stdlib/vulkan/shader.jvav) |
| --- | --- |
| Vertex | `vertex_index()`, `instance_index()`, `vertex_position(x, y, z, w)` |
| Vertex and fragment | `shader_input(location, component)`, `shader_output(location, x, y, z, w)` |
| Fragment | `frag_coord(component)`, `sample_2d(binding, u, v, component)` with a combined image sampler in set 0 |
| Compute | `global_id(axis)`, `buffer_read(binding, index)`, `buffer_write(binding, index, value)` with std430 storage buffers in set 0 |

Locations, components, axes and bindings must be nonnegative `int` constants. Components range from 0 through 3 and axes from 0 through 2. Vertex shaders must write a position on every path. Mamba checks for a position write in the call graph. The application must match interfaces, respect device limits, synchronize accesses and keep buffer indices in range.

The initial subset supports `bool`, `int`, `uint32`, `double`, local variables, scalar arithmetic, conditionals, loops and nonrecursive functions with positional arguments. Place stage writes in void functions. Use `// jvav:target vulkan` on the first line to select shader-only files. File-level runtime initializers, host calls, pointers, managed storage, exceptions and CPU instructions are unavailable. Use `-O0`, `-O1` through `-O3` or `-Os`/`-Oz` to select Shaderc's unoptimized, performance or size modes.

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

Use `mamba main.jvav -o app` for the host. Add `--target` to select the operating system and architecture. A pure Jvav executable needs a global parameterless `main()` returning `int` or `void`. The program returns the integer result or zero for `void`. Executable builds default to `-O2`. With no output path or format, `mamba main.jvav` only checks the source.

| System | x64 | ARM64 | Output |
| --- | --- | --- | --- |
| Windows | `x86_64_windows` | `aarch64_windows` | PE console program |
| Linux | `x86_64_linux` | `aarch64_linux` | ELF executable |
| macOS | `x86_64_darwin` | `aarch64_darwin` | Mach-O executable |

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

Mamba links a Mach-O executable for macOS 11 or newer and requests an ad hoc signature from LLD. A temporary text-based stub describes the supported exports of `/usr/lib/libSystem.B.dylib`. The target supplies the actual library. A program using additional frameworks or symbols needs a separate link with the appropriate SDK.

### Windows executables

The standard library's Windows import libraries are generated for the selected architecture, so the example needs neither a Windows SDK nor MinGW. Set `MAMBA_LLD_LINK` to an absolute executable path to override the embedded COFF driver.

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
build/project -c main.jvav -o main.o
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

A standalone link directive can appear anywhere among the imports. Place all directives before declarations and statements. The compiler combines these requests with static native imports in first-seen order, keeping each exact library name once. Library names follow the filename rules for static native imports below. Header search paths and linker search paths are independent. When invoking a linker that ignores library metadata, pass the library explicitly, for example `cc main.o -lsqlite3 -o app`. Supply frameworks separately at link time.

The driver includes the selected headers in source order in one GNU C17 translation unit, removes repeated paths, and reads Clang's JSON AST and macro definitions. All header imports share the `C` namespace. Names such as `C.getpid` are also available unqualified in an importing source. The driver generates bindings on demand for identifiers present in the program. A cross build needs target headers available to the external driver.

Supported declarations include external prototypes with fixed or variadic arguments, integer types up to 64 bits, `_Bool`, `double`, multi-level pointers, scalar aliases, incomplete structures, ordinary named and typedef structs, and fixed-size scalar array fields. A C `const char *` becomes `view char*`. Simple signed 32-bit integer literals from object macros and representable enumeration constants can be used as constants. The caller is responsible for the C API's preconditions.

C allows a structure tag and a function to share a name. The function keeps its name. For the structure, Mamba uses an available typedef for the value type. For example, with `import C "mach/mach_time.h"`, declare `var info = mach_timebase_info_data_t(0, 0)` and call `mach_timebase_info(&info)`. The pointer typedef `mach_timebase_info_t` still names a pointer. Without a usable value typedef, the structure is named `struct_<tag>` with trailing underscores added as needed to avoid collisions.

### Calls checked at the import boundary

A scalar call such as `getpid()` needs no `unsafe` block. For selected system APIs Mamba also checks the declaration's origin, its C prototype and the arguments at each direct call. These checks work in both the compiler and the editor. A local declaration with the same name, a handwritten `extern` or an indirect call receives no such exemption.

| System API | What Mamba can check |
| --- | --- |
| `mach_timebase_info`, `clock_gettime`, `clock_getres` | The output pointer addresses one live, writable local of the exact type with suitable alignment. |
| `gettimeofday`, `time` | The same output check applies. Pass `nullptr` for the timezone. `time` also accepts `nullptr` instead of an output address. |
| `read`, `write` | A fixed local byte array covers the entire requested range from the given offset. `read` needs writable storage. `write` can also use a narrow C string literal, including its terminator. |
| `puts`, `strlen`, `strcmp` | Each string is a narrow C string literal. |
| `printf` | A literal format matches the count and promoted types of the arguments. Each `%s` argument is a narrow C string literal. |

The checked subset of `printf` includes `%%`, `%c`, `%s`, standard integer and floating-point conversions, numeric widths and precisions, and integer lengths `hh`, `h`, `l`, `ll` and `z`. For example, `%u` takes a `uint32` and `%zu` takes a target-sized unsigned integer. Dynamic formats, `*` widths, `%n`, raw strings of unknown length and other unverified calls still require `unsafe`. System headers and supported prototypes vary by target. Check return values for operating system errors as usual.

### C structures and callbacks

A C forward declaration imports as an incomplete Jvav structure. Pointer depth is preserved even if a later header completes the structure. For example, the C type `sqlite3 *` becomes `sqlite3*` and `sqlite3 **` becomes `sqlite3**`. Pass the address of a writable pointer to an output parameter.

```jvav
import C "sqlite3.h" link "sqlite3"

fun main(): int {
    var db: sqlite3* = nullptr
    unsafe {
        val status = sqlite3_open(c":memory:", &db)
        if (db != nullptr) {
            val closed = sqlite3_close(db)
            if (status == SQLITE_OK) return closed
        }
        return status
    }
}
```

A C function parameter can be a pointer to a nonvariadic function with a prototype, either written directly or named by a typedef. Callback arguments and results must fit the native scalar or pointer ABI. Pass a named function or a closure without captures. For example, with `import C "stdlib.h"`, a writable fixed array `data` and a comparison function `compare`, an unsafe block can call `qsort((void*)&data[0], data.length, sizeof(data[0])) { a, b -> compare(a, b) }`.

Unsupported declarations are omitted and a reference can produce an undeclared-name diagnostic. These include `float`, bit fields, packed or recursive structs, unions, nested function pointers, globals, inline definitions, function-like macros, Objective-C APIs and C++ templates. Headers are parsed as C. The [regression test](../src/mamba/tests/machine/c_headers.py) exercises local and macOS SDK calls.

## C++ header imports and the STL

Import any header that the host C++20 compiler can include with your build flags. This includes standard headers, third-party libraries and project files with or without a conventional header extension. Mamba passes the include directives to external Clang++, indexes names and checks the C++ expressions your Jvav program uses. Unrelated declarations do not need a Jvav representation.

The [sequence example](../examples/stl/main.jvav) prints `value=42,8`.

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
mamba examples/stl/main.jvav -o stl
./stl
```

Omit `-o stl` to check the Jvav source. To build the executable, Mamba generates a C++ adapter and calls external Clang++ to instantiate the templates and link the C++ standard library. This requires the LLVM backend, a host C++20 toolchain and its headers. Set `MAMBA_CLANGXX` to select Clang++. Use a single host build, without `-c`, `--gcc` or a cross target.

Header imports contribute names to `cpp`. If a Jvav library also provides `vector`, qualify the type and constructor as `cpp.vector<int>` and `cpp.vector<int>()`. A Jvav binding holds a shared reference to the C++ object. After `val other = xs`, changes through either name affect the same container. The last reference releases the object, including on early return or exception. A `val` fixes the binding and allows operations such as `push_back`.

### Calls checked by Clang++

The [map example](../examples/cpp-headers/main.jvav) combines several headers. A subscript write can insert a new key. Reads call `at` and return a copy, so a missing key raises `cpp_error.out_of_range` without modifying the map.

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

The bridge copies supported integers, `char`, `bool`, `double` and UTF-8 `string` values. A Jvav `string` maps to an owning `std::string`. Copies preserve embedded zero bytes. Invalid UTF-8 returned by C++ raises `cpp_error.other`. References to supported results yield independent values. Arbitrary C++ objects, iterators and pointers cannot be exchanged as ordinary arguments or results. Non-type template arguments, nested containers, custom operators and C++ macros are outside this interface. For example, `import cpp <filesystem>` works, while assigning the `std::filesystem::path` returned by `current_path()` to a Jvav variable requires a wrapper.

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

The last three rows apply when the C++ translation unit uses only system headers. The integer algorithms require matching `int`, `int64`, `uint32` or `uint64` operands and result. For example, `optional<int>(gcd(84, 42)).value()` is checked. A signed argument that may be the minimum value needs a guard or an explicit `unsafe` block. A known violation of a safety precondition is an error even inside `unsafe`.

Use integral elements such as `int`, `uint32` or `char`, or use `double` or `string`. The bridge excludes `bool` elements and borrowed views. Accessing or popping an element of an empty container raises `cpp_error.out_of_range`. The adapter maps C++ range, allocation and length exceptions to `cpp_error.out_of_range`, `cpp_error.allocation_failed` and `cpp_error.length_error`. Other caught exceptions become `cpp_error.other`.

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
build/project calculator.jvav geometry.cpp -O2 -o app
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
build/project --gcc Calculator.jvav math.cppm -o app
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
cmake --build build --target project
build/project --gcc Calculator.jvav math.cpp -O2 -o app
./app
```

The program prints `Jvav 0025 + 0x2a` and exits with 26 after C++ calls back into Jvav. The [VS Code extension](../src/vscode/README.md#mix-jvav-and-c) uses `--cpp-index` to generate declarations for both language servers on save.

### Cross-compile a mixed program for Windows x64

Install MinGW-w64 on the build machine and configure Mamba with its C++ driver. For the formatting example above, keep the GCC 16 compatibility header configured if the cross-compiler also uses GCC 16.

```sh
brew install mingw-w64
cmake -S . -B build -DMAMBA_MINGW_CXX="$(command -v x86_64-w64-mingw32-g++)"
cmake --build build --target project
build/project --target x86_64_windows Calculator.jvav math.cppm -O2 -o calculator.exe
```

The target selects the Windows Jvav sources, the MinGW headers for Clang, and the MinGW C++ compiler and linker. The linker uses static GCC runtime libraries. Windows system DLLs remain dynamically linked. Use portable code or select target-specific sources for processor instructions.

## Optimization levels

Use the same level with `--emit-llvm` to inspect the optimized IR and with `-c` to generate a native object. The flags also work with `--project`. If you pass several levels, the last one wins.

```sh
build/project -O2 --emit-llvm main.jvav -o main.ll
build/project -O2 -c main.jvav -o main.o
build/project -Oz -c --project . -o small.o
```

| Option | Behavior |
| --- | --- |
| Omitted | Skip LLVM's default IR optimization pipeline and use its default machine code generation level. |
| `-O0` | Skip LLVM's default IR optimization pipeline and select its lowest machine code generation level. |
| `-O1` | Favor short compilation times. |
| `-O2` | Balance execution speed, compilation time and code size. |
| `-O3` | Favor execution speed, allowing more code growth. |
| `-Os` | Favor smaller code while retaining speed optimizations. |
| `-Oz` | Give code size the highest priority. |

Mamba merges the input files and expands explicit [inline calls](#inline-calls) at every level. With optimization enabled, LLVM can also inline ordinary functions across files, including imported standard library functions. LLVM decides separately for each call. The size levels express a preference and do not guarantee a smaller executable.

## Local array layout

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
val out = buffered_output(standard_output(), 131072)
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

Mamba compiles the required [native support](../src/stdlib/detail/) from Jvav and links it into the LLVM module before optimization. Strings, managed arrays, classes, vectors and buffers use the [same heap](#native-allocation). There is no separate Jvav runtime archive. The `extern "C"` declarations for opaque owners describe the calling convention between Jvav translation units.

On Linux and macOS the [page provider](../src/stdlib/memory/pages_posix.jvav) uses direct system calls. The [Windows provider](../src/stdlib/memory/pages_windows.jvav) calls the operating system directly. Link the appropriate platform import libraries when using those APIs.

For a board, configure the compiler with `-DMAMBA_USE_STREAM_PROVIDER=ON`. The [default arena](../src/stdlib/memory/pages_provider.jvav) has 1 MiB of zero-initialized storage. Select its size at compiler configuration time with `-DMAMBA_FREESTANDING_HEAP_BYTES=1048576`. If you import standard streams, provide the [three getters](../src/stdlib/system/stream.h) and flush explicitly. The board owns each channel and its buffers.

Set `MAMBA_FREESTANDING_HEAP_BYTES=0` to omit the arena entirely. Literal strings, views, slicing and comparisons still work. With the default heap, any request for dynamic object storage stops execution, including a nonempty view copy or a concatenation that needs a new string.

For an arena, choose a positive multiple of 4096 bytes. The [freestanding provider](../src/stdlib/memory/pages_provider.jvav) assigns contiguous runs of 4 KiB blocks to the [object allocator](../src/stdlib/memory/resource.jvav). Small objects share a block by size class. Empty blocks return to the pool. A large allocation can fail when free blocks are fragmented. Allocation failure, length overflow and invalid array access stop execution. Freestanding LLVM objects include weak [byte operations](../src/stdlib/detail/bytes.jvav) for compiler-emitted calls to `memcpy`, `memmove`, `memset` and `memcmp`.

The target supplies startup code, zero-initializes static storage and runs any module constructors before invoking Jvav functions. Programs with global references also have module destructors. The target toolchain may require its own arithmetic or other compiler support routines.

## Native allocation

[`allocator<T>`](../src/stdlib/README.md#typed-allocation) and managed objects share one heap. A program can replace the [bundled provider](../src/stdlib/memory/resource.jvav) by passing a source file declaring `namespace std.memory.resource` to the compiler. Define both public methods on `struct heap` with these signatures and supply their bodies.

```jvav
static unsafe noexcept fun allocate(bytes: usize, alignment: usize): void*
static unsafe noexcept fun deallocate(address: void*, bytes: usize, alignment: usize)
```

Alignment is a nonzero power of two in bytes. Return `nullptr` for zero bytes. For a positive size, return a distinct writable region of at least that size with the requested alignment or stop execution. The region must stay at the same address until released. Deallocation receives the original pointer, size and alignment. Accept a null pointer with zero bytes as a no-op.

The provider can run during global initialization and cleanup. Keep its backing storage available throughout that interval. Avoid recursively calling the heap through `allocator<T>`, managed allocations or their cleanup. The default pool and reference counts assume single-threaded use.

The compiler resolves both methods by their qualified Jvav names. The generated ownership code uses the same definitions as explicit allocator calls.

Before linking the native library, the LLVM backend follows each class construction with a complete field list. It checks where the instance escapes and who owns it. A local instance without owned fields can use a stack slot containing only the fields. An empty instance still gets a distinct address. A loop can reuse the slot when no reference survives to the next iteration. LLVM can subsequently eliminate the slot itself.

When every return transfers the same fresh instance, the analysis follows its result through direct callers, including functions that forward the result. Each call site is checked separately. A caller using a stack slot passes its address down to the constructor through private versions of the factories. An exclusive heap allocation stays at the original construction site. The original entry point keeps the shared ABI for unknown callers.

An exclusive heap object needs only its fields. The compiler supplies the allocation size, alignment and owned field count at each final release. This also applies to local instances with owned fields or instances exceeding the 4 KiB stack budget per function. A transfer into a module-private global qualifies only when all assignments supply fresh instances of the same layout, all readers keep the handle private, and the compiler can identify every replacement and final cleanup. A single unverified writer or reader keeps the shared layout for the entire global.

Shared instances keep a header before their fields. In either heap layout, owned handles come first and keep their own reference counts. The compiler evaluates constructor arguments in source order. If an argument throws, cleanup releases the initialized handles in reverse order. The final release returns the complete allocation to the heap.

This analysis also runs at `-O0` and can inline small leaf methods to inspect their uses. Merging handles at a control-flow join or passing one to an unanalyzed call keeps the shared layout. Functions with debug information skip the transformation. Source-level `noalloc` checking remains independent of this optimization.

## Native vectors

[Vectors](../src/stdlib/README.md#vectors-and-iteration) use reference-counted storage. The [vector implementation](../src/stdlib/detail/vector.jvav) stores a copy of the allocator alongside the size, capacity and data pointer. The compiler resolves both allocator methods for the selected type and passes their native addresses to the runtime. Element storage can move during growth. The allocator stays at a stable address until the last reference releases the buffer.

The [collection defaults](../src/stdlib/collections/vector.jvav) implement traversal in Jvav. The compiler specializes each method for its concrete receiver and lowers a range loop to calls to `iterator()`, `has_next()` and `next()`. A vector cursor checks the source version on each visit. Mapping reserves the input size when the receiver satisfies `sized`. Filtering grows the result as matches arrive.

The [LLVM emitter](../src/mamba/src/code_generation/llvm/expressions.cpp) passes a synchronous trailing block with a stack environment containing its entry address and borrowed capture slots. The callback reports exceptions through the native status parameter. Unwinding releases the cursor, retained input and partially constructed output.

## Native streams and value types

The external provider declares `struct stream_state` and `using stream = stream_state*`. Each stream borrows a pointer from the provider. Copying the pointer shares the channel without extending its lifetime. Only the provider implementation needs the storage layout.

A `struct` with fields is a value. Construct it positionally. Each field requires `val`, `var` or `mut var`. A pointer field can refer to the enclosing type or a struct declared later. Embedding a struct in itself by value would require infinite storage and is rejected.

```jvav
struct node {
    val key: int
    var next: node*
}
```

Given a `node*` named `p`, `p.next` and `(*p).next` select the same field. Taking `&p.next` yields a pointer to that slot. A `view node*` permits reading both fields but prevents replacing either. Assigning a struct copies its pointer values without allocating or copying the pointed-to objects. The native backend uses the field offsets and padding of the target layout.

An ordinary Jvav parameter `n: node` borrows a named record by address for the call. A computed argument gets temporary storage. Use `n: mut node` to permit writes to `n.next`. Both the default and `n: view node` prevent those writes. No borrow permits writes to `n.key`. A field declared `mut var` permits writes through either borrow. Explicit foreign declarations keep their platform ABI.

A local `val b = a` borrows the existing slot of a named struct or class. Assigning to `b` is invalid, but its members retain the source's access permissions. A direct field of a named inline struct can also be borrowed. A constructor or function result creates a new local value. A `var` declaration initializes a separate reassignable slot. For a class that slot owns another handle to the same object.

Scalars, pointers, spans and records declared with `copy struct` keep value semantics. To alias storage explicitly, write `val& n = count` or `val& n = p.x`. Assigning through this name updates writable source storage. A temporary or a conversion cannot initialize such a binding.

Struct member functions receive the same address as an implicit first parameter. A `view fun` accepts either borrow and a `mut fun` requires a mutable borrow. With no modifier the compiler infers the access required by the body, including calls to other members. Member functions add no fields to the struct layout.

The [stream API](../src/stdlib/README.md#system-streams-and-integer-formatting) uses buffered input and output without the managed object allocator. Hosted builds line-buffer terminal output and fully buffer redirected output. Normal returns from `main` flush standard output after computing the return value. Check an explicit flush when write errors should affect that value. The optional external provider uses [three stream getters](../src/stdlib/system/stream.h) and retains control of buffering and final delivery.

## Exception propagation

Mamba infers the enumeration values that can escape each function. An empty set keeps the ordinary signature, whether or not the declaration spells `noexcept`. A nonempty set adds a final pointer to a caller-owned `i32`. The callee clears it on entry. A nonzero value on return identifies an exception and invalidates the ordinary return value. The caller dispatches to the first matching handler or propagates the code after releasing temporary references.

Exception codes are local to a compilation. Rebuild callers if a function gains or loses its last escaping exception. Use a checked `noexcept` wrapper at a foreign boundary and translate failures into the host API's own representation.

`try f()` explicitly marks ordinary exception propagation. It adds no handler or runtime overhead. `try!` emits a trap on the failure path. A `T?` value uses the reference-counted array layout with zero or one element. A direct `try? f() ?? fallback` branches to the fallback without allocating an intermediate optional.

A global Jvav `main` may propagate an exception. In that case, Mamba generates a native entry wrapper that supplies the exception slot. A normal return preserves the `int` result. A `void` return or reaching the end of `main(): int` gives status 0. An escaping exception writes its name to standard error in the compiler's selected language and returns status 1. Jvav calls to `main` still propagate to the caller's handlers. An explicitly `noexcept` entry must handle all exceptions itself.

```jvav
enum input_error { missing }

fun read_value(): int { throw input_error.missing }
fun main(): int = try read_value()
```

With `--locale en`, this example reports `uncaught exception 'input_error.missing'`. Run [the native regression suite](../src/mamba/tests/native/verify.py) on macOS or Linux with `python3 src/mamba/tests/native/verify.py build/project` to exercise the entry wrapper and wide integer arithmetic at `-g -O0`.

## Constant-time functions

On x86-64 and AArch64, the LLVM backend marks each `constant_time` definition `noinline` and `optnone`. The front end checks the instantiated body, including calls to other checked functions. Recursive calls are rejected. The bundled byte comparison and zeroing functions are trusted separately. Their addresses and lengths are public.

A conditional with two direct scalar returns can become a masked choice when each result is a name or literal. Both values are read. Boolean-to-integer casts and generated masks use an empty inline assembly barrier with a tied input and output register. The generic multiplier expands one masked shift and addition per operand bit. This avoids relying on the timing of a hardware multiplier and can increase code size substantially.

Integer `/`, `%`, `/=` and `%=` require a compile-time proof that the divisor is nonzero. Both native backends use [restoring division](../src/mamba/include/code_generation/fixed_division.h) with one step per operand bit. Each step compares unsigned magnitudes and subtracts a masked divisor. The quotient uses the combined signs of the operands and the remainder uses the dividend's sign. LLVM uses the same register barrier as masked selection for each comparison bit. A nonzero precondition places an obligation on the caller and leaves the divisor secret.

The compiler marks branches for fixed loop tests and public byte-span bounds checks. An invalid span index still traps. Linked IR is checked before and after any optimization pipeline. A `select`, an unmarked conditional branch, integer multiplication or division, remainder or an unapproved call causes compilation to fail.

The IR checker independently traces the operands of conditional branches, memory addresses, allocation sizes, shift counts and span arguments back to their sources. A `jvav.public` branch marker alone cannot establish that the condition is public. The address of a borrow and the address and length of a `jvav.span` parameter are public. Ordinary data parameters, buffer contents and runtime call results are secret. The tied-register barrier preserves the classification of its input.

For a local stack slot, the checker follows every store, including loop updates. It requires direct accesses and rejects dependencies on a slot whose address escapes. Unknown dependencies fail the check. The analysis can therefore reject a safe program that reuses the same slot for secret and public values.

For object output, an LLVM machine function pass runs immediately before the target assembly printer. It checks instruction families, direct call targets and the IR origin of conditional branches. An unknown opcode or a skipped function check prevents output. The self-hosted AArch64 object backend checks encoded words as it writes them, including branch fixups. Other self-hosted targets cannot emit checked functions.

The LLVM pass sees machine instructions before final pseudo-instruction expansion, assembly and linking. It does not prove register or address dependencies in the final binary or processor latency. An exported IR file receives only the IR checks. Review the deployed code, target and caller before handling secrets.

## Inline calls

Mamba expands direct calls after linking the input files, before it writes IR or an object file. An `inline` function is expanded regardless of size when possible. A recursive call or a declaration without a body can keep its call silently. A `forceinline` function must have a body and every call must expand. A cycle consisting entirely of such functions is an error. Both modifiers preserve exported definitions for host callers.

## Memory orders

Use `atomic_thread_fence(memory_order.release)` to emit a release fence. The argument has type `memory_order` and can also come from a variable or a function call. A fence orders memory accesses. It does not make a load or store atomic.

Mamba emits no fence for `relaxed`. The remaining orders `acquire`, `release`, `acquire_release` and `sequentially_consistent` map to LLVM `acquire`, `release`, `acq_rel` and `seq_cst` fences respectively. A runtime order is evaluated once and dispatched to the corresponding fence. External signatures cannot use `memory_order`.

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
build/project -c main.jvav -o app.o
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

Scalar parameters and results include `bool` (C `_Bool`), `double`, signed and unsigned integers of 8, 16, 32 or 64 bits, native handles, pointers and compatible callbacks. Write `void` or omit the result for a procedure. A pointer parameter or result normally requires an `unsafe` block. The caller must respect the library's ownership, length and alignment requirements.

Linked declarations also support fixed-layout records by value on x86-64 and AArch64. Match the C definition's field order, widths, packing and alignment. The LLVM backend selects register classes, stack arguments, temporary copies and hidden result pointers for the target. Alignments above 16 bytes, spans, top-level fixed arrays and borrowed parameters are excluded. Dynamic imports take records through pointers.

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

A linked variadic function needs at least one fixed parameter. Handwritten variadic declarations require `unsafe` even when the fixed parameters are integers. Use positional arguments without defaults. The trailing arguments accept native pointers, `nullptr`, function pointers, `double`, `bool` and the integer widths above. Narrow integers and Boolean values promote to `int`. The caller must match the resulting types to the callee's expectations. For checked literal formats, [import the system declaration of printf](#calls-checked-at-the-import-boundary). A variadic function cannot serve as a callback.

Managed values are excluded except for an opaque class returned by an explicitly `unsafe` native factory. A declaration such as [`class file_mapping`](../src/stdlib/io/file_device.jvav) has no field list or Jvav constructor. The factory transfers one owned reference or a null handle for an absent resource. An ordinary OS handle or data pointer cannot serve as that reference. The [file implementation](../src/stdlib/detail/file.jvav) attaches the original address, byte count and unmap operation to this reference.

A heap class instance starts with one owner. Local aliases and ordinary class parameters borrow the handle. Storing a handle in a separate owning slot or returning a borrowed parameter acquires a reference. Returning a named local owner transfers it to the caller. Scope exit releases owning slots only. The shared layout reserves a word for additional owners and the last release destroys the object. For [mapped files](../src/stdlib/README.md#memory-mapped-files), the span borrows storage from the owner. A temporary owner lasts through the full expression. Bind the file to a local `val` to keep a span across expressions.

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
| COFF | `"kernel32.dll!ReadFile"` | `/DEFAULTLIB:kernel32.lib` in `.drectve`. Make the SDK import library available to the linker. The LLVM backend uses `dllimport` for `.dll`, `.exe` and `.sys` images and requests the corresponding `.lib`. An explicit `.lib` keeps ordinary symbol references. |
| Mach-O | `"libSystem.dylib!getpid"` | `LC_LINKER_OPTION` with `-lSystem`. Conventional `libNAME.a` and `libNAME.dylib` names both request `-lNAME`. |
| ELF | `"libm.so.6!cos"` | `.deplibs` with the library name for linkers such as LLD. For a linker that ignores this section, pass `cc main.o -l:libm.so.6 -o main`. For a short name such as `"m!cos"`, pass `-lm`. |

On Linux the VS Code build and mixed Jvav/C++ driver also pass the library arguments explicitly. The standalone `-c` command stops at the object file. The final linker chooses the provider using its usual search order. Where both static and shared libraries are available, use linker options to control the choice. A DLL import can depend on a shared library at process startup. There is no explicit runtime loading or optional symbol lookup in this declaration.

### Dynamic native imports

Use `dynamic import?` when an export may be absent. The call checks availability before it evaluates any argument. For a scalar result, use `??` to supply a value on a miss.

```jvav
extern "C" dynamic import? "plugin.dll!score"
fun score(x: int): int

fun points(x: int): int {
    return score?.(x) ?? 10
}
```

`score?.(x)` has type `int?`. A native return of zero is present. The compiler rejects `score(x)` and taking the address of a dynamic import. Optional imports allow the integer widths accepted by the external ABI, `bool`, `double` and `void`. A missing `void` call simply skips the call. An optional block uses `dynamic import? "plugin.dll" { ... }` and makes every member optional.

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

The required form evaluates arguments once. Only a missing library or export selects the fallback. A native error return is passed through. Exceptions from argument evaluation and fallback code propagate normally. A required import without `else` raises `dynamic_import_error` on a miss. Use a patternless `catch` or, for a supported value type, `try?`. A file initializer must handle the error. If it escapes `main`, the native entry wrapper reports it and exits with status 1. Raw-pointer calls retain the usual safety requirements.

The [LLVM backend](../src/mamba/src/code_generation/llvm/dynamic_imports.cpp) shares a library handle per filename and resolves each export on first use. Concurrent callers share the first published result, including a miss. Successful loads stay resident until exit. Supplying the library later does not retry a cached miss. The requested library and symbol do not generate a static link request.

Use literal filenames without paths and exact export names. The hosted backends use the following loaders.

| Target | Lookup and linking |
| --- | --- |
| Windows | The resident `kernel32.dll` uses `GetModuleHandleW`. Other DLLs use [LoadLibraryExW](https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-loadlibraryexw) with `LOAD_LIBRARY_SEARCH_DEFAULT_DIRS`, which requires KB2533623 on Windows 7. Exports use `GetProcAddress`. |
| Linux | [dlopen](https://man7.org/linux/man-pages/man3/dlopen.3.html) and `dlsym` use the system loader. Link standalone objects with `cc main.o -ldl -o main`. The VS Code build and mixed Jvav/C++ driver supply `-ldl`. |
| macOS | `dlopen` and `dlsym` use the platform loader. Supply the export name without a Mach-O underscore prefix. |

The standalone machine-code and managed backends reject dynamic imports.

## From control-flow graphs to a module

C++ callers link against `mamba_llvm` and include [llvm.h](../src/mamba/include/code_generation/llvm.h). [`emit_llvm`](../src/mamba/src/code_generation/llvm/backend.cpp) reads a complete `compilation_context`. Front-end errors stop generation. Warnings allow it to proceed. LLVM verifies the module before the backend writes it.

The backend starts after front-end analysis returns. For a single file, it generates the target module directly. For multiple files, it uses an [LLVM thread pool](../src/mamba/src/code_generation/llvm/module.cpp). Each task owns an `LLVMContext` and a module. Workers deliver bitcode to a thread that reads and links the modules in input order. The number of tasks in flight is bounded by the thread pool's concurrency. Workers can generate later files while the linker merges earlier modules. Verification and output of the final module run serially.

[Function generation](../src/mamba/src/code_generation/llvm/function.cpp) looks up parameters, local variables and file-local globals by symbol ID. It allocates storage for parameters and locals at function entry. Initializers run at their original positions in the control-flow graph. The backend emits only reachable basic blocks. Each file has a separate initializer for its top-level statements. A constructor in the merged module calls these initializers in input order.

[Expression generation](../src/mamba/src/code_generation/llvm/expressions.cpp) uses the operators and conversions selected during binding. Integers use their declared width, with `int` mapping to `i32`. [Character types](lexer.md#character-types-and-literals) use `i8` for `char` and `char8`, `i16` for `char16` and `i32` for `char32`. Boolean and floating-point values use `i1` and `double` respectively. Outside `constant_time` functions, integer division checks for zero before dividing and handles the minimum signed value divided by −1 with wraparound. The front end splits short-circuit conditions into branches. For `&&` and `||` in value expressions, the backend emits branches and merges the results with a `phi` instruction.

## String ownership

The [string implementation](../src/stdlib/detail/text.jvav) stores immutable UTF-8, UTF-16 and UTF-32 strings behind opaque pointers. A null pointer represents the empty string. The object stores the byte length separately and preserves embedded zeros. The [LLVM emitter](../src/mamba/src/code_generation/llvm/text.cpp) places literal objects in read-only static storage. Their zero allocation size tells the runtime to skip reference-count updates.

A [string view](../src/stdlib/README.md#strings-and-views) consists of the first byte address followed by a native-sized byte count. Its ABI occupies two words for every encoding. Slicing adjusts the address and count. Copying or dropping a view, including a view in an array, performs no reference counting. Recompile all callers and callees together when changing from the previous three-word layout.

The [lifetime analysis](../src/mamba/src/code_analysis/binding/view_lifetime.cpp) tracks borrowed storage across assignments, control-flow joins and function returns. A temporary owning value used as a view argument lives until its full expression completes, including exception cleanup. A view cannot extend that lifetime.

- Each owning string slot owns one reference to the underlying storage. Reading retains a reference. Writing releases the old value and takes ownership of the new one.
- Jvav functions take ownership of string arguments and transfer one reference to the caller when returning a string. Discarded expression results are released after evaluation.
- Local string slots are cleaned up on function exit and global slots at module destruction. Allocation and reference counting assume that the generated program runs on a single thread. The allocator stops execution on allocation failure or length overflow.
