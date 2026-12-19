# LLVM backend

Use the LLVM backend to inspect a program's intermediate representation or compile it to a native object file. To produce an executable, [link the object file](#external-functions) with the libraries your program uses.

## Build requirements

The examples use a [source build](../CONTRIBUTING.md#build-from-source). In an extracted toolchain, use `bin/mamba` for the compiler and look in `lib/` for the runtime.

By default, CMake looks for LLVM using `llvm-config --cmakedir` and its package search paths. Set `LLVM_DIR` to the directory containing `LLVMConfig.cmake` to select a specific installation. If CMake cannot find LLVM or you set `MAMBA_ENABLE_LLVM=OFF`, you can still build the front end and language server. Requests for LLVM IR or native object files then produce an error. The [JVM and .NET backends](managed.md) work independently of LLVM.

## Command line

| Command | Result |
| --- | --- |
| `build/project main.jvav math.jvav` | Run front-end analysis and report diagnostics. |
| `build/project --emit-llvm main.jvav math.jvav -o app.ll` | Emit one module as textual LLVM IR. |
| `build/project --emit-llvm main.jvav -o -` | Write IR to standard output and diagnostics to standard error. |
| `build/project -c main.jvav math.jvav -o app.o` | Emit a relocatable object file for the host platform. |

If you omit `-o`, the driver writes to the current directory using the first input file's name with the extension replaced by `.ll` or `.o`. Place filenames that begin with a hyphen after `--`. The driver replaces an existing regular output file only after successful generation. It refuses to overwrite an input file.

The `-c` option stops at the object file. Supply an entry point appropriate for the host platform. The backend does not generate `main` for you. On macOS, for example, use `clang app.o build/libmamba_runtime.a -o app` to link a program that uses the string runtime from the default build directory.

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

Parameters and return values can use `int` (a signed 32-bit integer), `double` and `bool` (C's `_Bool`). For a function that returns no value, write `void` or omit the return type. Only fixed parameter lists are supported. You cannot pass pointers or Jvav `string` values. The runtime reserves the `jvav_rt_` prefix.

The compiler uses the function name as written in the source to reference an external symbol. It checks calls against the Jvav declaration. Check the parameters, return type and calling convention against the external library and supply the implementation at link time.

## From control-flow graphs to a module

C++ callers link against `mamba_llvm` and include [llvm.h](../src/mamba/include/code_generation/llvm.h). [`emit_llvm`](../src/mamba/src/code_generation/llvm/backend.cpp) reads a complete `compilation_context`. Front-end errors stop generation. Warnings allow it to proceed. LLVM verifies the module before the backend writes it.

The backend starts after front-end analysis returns. For a single file, it generates the target module directly. For multiple files, it uses an [LLVM thread pool](../src/mamba/src/code_generation/llvm/module.cpp). Each task owns an `LLVMContext` and a module. Workers deliver bitcode to a thread that reads and links the modules in input order. The number of tasks in flight is bounded by the thread pool's concurrency. Workers can generate later files while the linker merges earlier modules. Verification and output of the final module run serially.

[Function generation](../src/mamba/src/code_generation/llvm/function.cpp) looks up parameters, local variables and file-local globals by symbol ID. It allocates storage for parameters and locals at function entry. Initializers run at their original positions in the control-flow graph. The backend emits only reachable basic blocks. Each file has a separate initializer for its top-level statements. A constructor in the merged module calls these initializers in input order.

[Expression generation](../src/mamba/src/code_generation/llvm/expressions.cpp) uses the operators and conversions selected during binding. Integers, booleans and floating-point values use `i32`, `i1` and `double` respectively. Integer division uses `sdiv` without runtime checks for division by zero or division of the minimum signed integer by −1. The front end splits short-circuit conditions into branches. For `&&` and `||` in value expressions, the backend emits branches and merges the results with a `phi` instruction.

## String ownership

The [string runtime](../src/runtime/src/string.c) represents immutable byte strings with opaque pointers. A null pointer represents the empty string. Storing the byte length separately lets comparison and concatenation handle embedded zero bytes.

- Each variable slot owns one reference. Reading retains a reference. Writing releases the old value and takes ownership of the new one.
- Jvav functions take ownership of string arguments and transfer one reference to the caller when returning a string. Discarded expression results are released after evaluation.
- Local string slots are cleaned up on function exit and global slots at module destruction. Reference counting assumes that the generated program runs on a single thread. The runtime calls `abort` on allocation failure or length overflow.
- Runtime functions use the `jvav_rt_` prefix. If a user function starts with that prefix, the backend prepends `jvav.` to its linker name. Source-level name lookup stays the same.
