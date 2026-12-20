# LLVM backend

Use the LLVM backend to inspect a program's intermediate representation or compile it to a native object file. To produce an executable, [link the object file](#external-functions) with the libraries your program uses.

## Build requirements

The examples use a [source build](../CONTRIBUTING.md#build-from-source). In an extracted toolchain, use `bin/mamba` for the compiler.

By default, CMake looks for LLVM using `llvm-config --cmakedir` and its package search paths. Set `LLVM_DIR` to the directory containing `LLVMConfig.cmake` to select a specific installation. If CMake cannot find LLVM or you set `MAMBA_ENABLE_LLVM=OFF`, the options `--emit-llvm` and `-c` are unavailable. The front end, language server, [JVM and .NET backends](managed.md) and [Jvav-defined machine targets](../src/stdlib/intrinsic/README.md#native-aarch64-objects) work independently of LLVM.

## Command line

| Command | Result |
| --- | --- |
| `build/project main.jvav math.jvav` | Run front-end analysis and report diagnostics. |
| `build/project --emit-llvm main.jvav math.jvav -o app.ll` | Emit one module as textual LLVM IR. |
| `build/project --emit-llvm main.jvav -o -` | Write IR to standard output and diagnostics to standard error. |
| `build/project -c main.jvav math.jvav -o app.o` | Emit a relocatable object file for the host platform. |
| `build/project -g -O0 -c --project . -o app.o` | Emit a project object with source locations, parameters and local variables for debugging. |
| `build/project -c --target x86_64_windows main.jvav -o app.obj` | Emit a Windows x64 COFF object from any supported host. |
| `build/project -c --target aarch64_linux --cpu-feature sve sum.jvav -o sum.o` | Enable SVE for an AArch64 ELF object. |

If you omit `-o`, the driver writes to the current directory using the first input file's name with the extension replaced by `.ll` or `.o`. Place filenames that begin with a hyphen after `--`. The driver replaces an existing regular output file only after successful generation. It refuses to overwrite an input file.

Named arguments and defaults use the full function signature. For example, a call to `resize(width: 800)` with a default height of `width * 9 / 16` passes both `800` and `450`. A runtime default can call a function generated in the declaring module. After linking the input modules, the compiler gives these functions internal linkage. A foreign caller must supply every runtime argument. Changing a default does not update existing callers that folded its value. Recompile callers when defaults change.

The `-c` option stops at the object file. Supply an entry point appropriate for the target platform. The backend does not generate `main` for you. For example, link a macOS program with `clang app.o -o app`. The object includes the Jvav code it needs. The platform linker still supplies the normal process startup.

Use `-g` with `-c` or `--emit-llvm` to include debug information for the input files. Pair it with `-O0` for source stepping. Optimizations can remove variables or combine several source statements. On macOS, run `dsymutil app -o app.dSYM` after linking while the object file is still available. The [VS Code extension](../src/vscode/README.md#run-and-debug) performs these steps for F5.

Both `-c` and `--emit-llvm` accept `--target`. Choose `aarch64` or `x86_64` to keep the host operating system, or append `_darwin`, `_linux` or `_windows`. LLVM must include the requested target. The selection also determines which platform sources enter the program. Link with a toolchain and libraries for the target. For example, `x86_64-w64-mingw32-clang app.obj -o app.exe` links the Windows object for [hello.jvav](../src/mamba/tests/machine/hello.jvav).

[Instruction statements](../src/stdlib/intrinsic/README.md#instruction-statements) use the selected architecture. Repeat `--cpu-feature` to enable several extensions. The compiler checks the native operands and encodings before publishing either IR or an object. A function made entirely of instructions ending in a control transfer owns the ABI, including any stack adjustment and the return.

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
for (var i: int = 0 : i < limit : i += 1) {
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

Each ordinary class instance uses one allocation for its header and fields. Owned handles come first, followed by plain fields. The compiler evaluates constructor arguments in source order. If an argument throws, cleanup releases the initialized handles in reverse order. The final release returns the complete allocation to the heap.

## Native vectors

[Vectors](../src/stdlib/README.md#vectors-and-iteration) use reference-counted storage. The [vector implementation](../src/stdlib/detail/vector.jvav) stores a copy of the allocator alongside the size, capacity and data pointer. The compiler resolves both allocator methods for the selected type and passes their native addresses to the runtime. Element storage can move during growth. The allocator stays at a stable address until the last reference releases the buffer.

The [collection defaults](../src/stdlib/collections/vector.jvav) implement traversal in Jvav. The compiler specializes each method for its concrete receiver and lowers a range loop to calls to `iterator()`, `has_next()` and `next()`. A vector cursor checks the source version on each visit. Mapping reserves the input size when the receiver satisfies `sized`. Filtering grows the result as matches arrive.

The [LLVM emitter](../src/mamba/src/code_generation/llvm/expressions.cpp) passes a synchronous trailing block with a stack environment containing its entry address and borrowed capture slots. The callback reports exceptions through the native status parameter. Unwinding releases the cursor, retained input and partially constructed output.

## Native streams and value types

In the external provider configuration, `struct stream` declares a distinct handle type represented by a single provider-owned pointer. This declaration is complete. You cannot add fields to it later. You can copy, pass and return the handle or compare it for equality with another handle of the same type. A raw address or integer cannot be substituted. An unsafe cast to `void*` exposes the borrowed address to the provider implementation.

A `struct` with fields is a value. Construct it positionally. Each field requires `val`, `var` or `mut var`. A pointer field can refer to the enclosing type or a struct declared later. Embedding a struct in itself by value would require infinite storage and is rejected.

```jvav
struct node {
    val key: int
    var next: node*
}
```

Given a `node*` named `p`, `p.next` and `(*p).next` select the same field. Taking `&p.next` yields a pointer to that slot. A `const node*` permits reading both fields but prevents replacing either. Assigning a struct copies its pointer values without allocating or copying the pointed-to objects. The native backend uses the field offsets and padding of the target layout.

A Jvav parameter `n: node` receives a copy. Both `n: view node` and `n: mut node` borrow the caller's storage by address for the duration of the call. In the example, only a mutable borrow permits writes to `n.next` and neither borrow permits writes to `n.key`. A field declared `mut var` permits writes through either borrow. Foreign functions can accept pointers to structs. Only Jvav calls support passing a struct by value or borrowing it.

Struct member functions receive the same address as an implicit first parameter. A `view fun` accepts either borrow and a `mut fun` requires a mutable borrow. With no modifier the compiler infers the access required by the body, including calls to other members. Member functions add no fields to the struct layout.

The [stream API](../src/stdlib/README.md#system-streams-and-integer-formatting) uses buffered input and output without the managed object allocator. Hosted builds line-buffer terminal output and fully buffer redirected output. Normal returns from `main` flush standard output after computing the return value. Check an explicit flush when write errors should affect that value. The optional external provider uses [three stream getters](../src/stdlib/system/stream.h) and retains control of buffering and final delivery.

## Exception propagation

Mamba infers the enumeration values that can escape each function. An empty set keeps the ordinary signature, whether or not the declaration spells `noexcept`. A nonempty set adds a final pointer to a caller-owned `i32`. The callee clears it on entry. A nonzero value on return identifies an exception and invalidates the ordinary return value. The caller dispatches to the first matching handler or propagates the code after releasing temporary references.

Exception codes are local to a compilation. Rebuild callers if a function gains or loses its last escaping exception. Use a checked `noexcept` wrapper at a foreign boundary and translate failures into the host API's own representation.

`try f()` explicitly marks ordinary exception propagation. It adds no handler or runtime overhead. `try!` emits a trap on the failure path. A `T?` value uses the reference-counted array layout with zero or one element. A direct `try? f() ?? fallback` branches to the fallback without allocating an intermediate optional.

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

Parameters and return values can use `int` (a signed 32-bit integer), `double` and `bool` (C's `_Bool`). For a function that returns no value, write `void` or omit the return type. Only fixed parameter lists are supported. Object pointers and `void*` cross the native ABI as addresses. Calls with pointer parameters or results require an `unsafe` block. The caller must satisfy the foreign function's lifetime, length and alignment requirements. Fixed arrays by value and borrowed parameters are excluded.

Managed values are excluded except for an opaque class returned by an explicitly `unsafe` native factory. A declaration such as [`class file_mapping`](../src/stdlib/io/file_device.jvav) has no field list or Jvav constructor. The factory transfers one owned reference or a null handle for an absent resource. An ordinary OS handle or data pointer cannot serve as that reference. The [file implementation](../src/stdlib/detail/file.jvav) attaches the original address, byte count and unmap operation to this reference.

Native class locals release their references on scope exit. A returned class carries a reference to the caller. For [mapped files](../src/stdlib/README.md#memory-mapped-files), the span borrows storage from the owner. A temporary owner lasts through the full expression. Bind the file to a local `val` to keep a span across expressions.

The compiler uses the function name as written in the source to reference an external symbol. It checks calls against the Jvav declaration. Check the parameters, return type and calling convention against the external library and supply the implementation at link time.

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
