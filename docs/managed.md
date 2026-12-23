# JVM and .NET backends

Mamba compiles a set of source files into one JVM class or one .NET assembly containing MSIL (CIL). Both backends write binary files directly. You can build and use the compiler without a JDK, the .NET SDK or LLVM.

## Building a class library

The commands below use a [source build](../CONTRIBUTING.md#build-from-source). In an extracted toolchain, use `bin/mamba` in place of `build/project`.

Save this function in `MathLib.jvav`.

```jvav
fun twice(x: int): int {
    return x * 2
}
```

```sh
build/project --emit-jvm MathLib.jvav -o MathLib.class
build/project --emit-msil MathLib.jvav -o MathLib.dll
```

For Java, place `MathLib.class` at the root of the class path. For C#, reference `MathLib.dll` in your project. In either language, `MathLib.twice(21)` returns 42. See the complete examples in [Java](../src/mamba/tests/managed/Check.java) and [C#](../src/mamba/tests/managed/Program.cs).

## Instruction statements

Import `std.intrinsic.jvm` or `std.intrinsic.msil` to write [instruction statements](../src/stdlib/intrinsic/README.md#instruction-statements) directly in a function. Use `iload(n)` or `ldarg(n)` to load a named integer parameter. JVM slot numbers count a `long` or `double` twice. MSIL numbers arguments and local variables separately. A store to a read-only binding is ill-formed even when the operand is numeric.

Adjacent instructions share an operand stack and labels. Branch targets must be within that sequence. At a join, stack heights and types must agree. Consume every value before continuing with ordinary Jvav statements. A return instruction must match the method result. [Reference-only entries](../src/stdlib/intrinsic/reference_only.tsv) include instructions that require instance metadata or a bootstrap method.

## Naming and calling generated code

The output filename without its extension determines the public type name and the .NET assembly name. For example, `-o Geometry.dll` exposes `Geometry.twice` even if the source file is named `MathLib.jvav`. If you omit `-o`, Mamba replaces the extension of the first source filename and writes the result to the current directory. With `-o -`, Mamba takes the name from the first source filename, writes binary data to standard output and sends diagnostics to standard error.

- The JVM backend places the class in the unnamed package. Java callers should also use the unnamed package. C# callers use the global namespace. Choose type and function names that the host language can reference directly.
- Each emitted function becomes a public static method. A `consteval` function has no method. Specializations omit constant parameters and append a numeric suffix to the name. Names in the unnamed namespace are unchanged. For other functions, dots in the qualified name become `$` in metadata. A C# caller can use an unqualified Jvav wrapper or reflection to reach these methods. The library has no executable entry point. A function named `main` is an ordinary method.
- Each file's top-level variables occupy private static fields. When type initialization first runs, it sets the string fields to the empty string and then executes each file's top-level statements in command-line input order.
- The managed backends report an error if they need to emit a call to a native `extern` function. Jvav currently has no syntax for binding arbitrary Java or .NET methods.

## Exception propagation

Only methods with a nonempty inferred exception set take an additional final `int[]` argument. The caller supplies a one-element array. The callee clears the cell on entry. A nonzero cell on return carries a compilation-local exception code. The caller discards the ordinary result and dispatches to the first matching handler or forwards the code to its caller.

A method inferred to be `noexcept` has the same descriptor as one explicitly marked `noexcept`. Changing between an empty and a nonempty set changes the descriptor. For an entry point called by host code, use an explicit `noexcept` wrapper that handles all Jvav exceptions.

`try!` fails through the VM's throw instruction outside Jvav handler dispatch. `T?` uses a zero- or one-element array. Pass an empty array for `null` and a one-element array for a present value. Each optional layer uses its own array, so `int??` maps to `int[][]`. For example, `new int[][] { new int[0] }` represents a present outer value containing an empty inner value in either host language. An empty `x!!` raises the Jvav empty-optional failure. The right operand of `x ?: fallback` runs only for an empty value.

## Type mapping

| Jvav | JVM | .NET |
| --- | --- | --- |
| `int8`, `uint8` | `byte`, `int` | `System.SByte`, `System.Byte` |
| `int16`, `uint16` | `short`, `char` | `System.Int16`, `System.UInt16` |
| `int32` (`int`), `uint32` | `int` | `System.Int32`, `System.UInt32` |
| `int64`, `uint64` | `long` | `System.Int64`, `System.UInt64` |
| `char` (`char8`) | `int` | `System.Byte` |
| `char16` | `char` | `System.Char` |
| `char32` | `int` | `System.UInt32` |
| `bool` | `boolean` | `System.Boolean` |
| `float` | `float` | `System.Single` |
| `double` | `double` | `System.Double` |
| Enumeration | `int` | `System.Int32` |
| `string` | `java.lang.String` | `System.String` |
| `void` | `void` | `System.Void` |

A scalar `float` parameter occupies one JVM slot. Mixing it with a `double` promotes it to double precision. An explicit floating-to-integer `as` conversion truncates toward zero, clamps values outside the target range and maps NaN to zero. Use `as?` to require an exact conversion. For example, a method returning `x as? float` for an integer parameter `x` returns an empty `float[]` for 16777217.

Other widths use an `int` or `long` on the JVM and the smallest matching signed or unsigned container on .NET. The JVM carries unsigned 32-bit and 64-bit values as their signed bit patterns. Both targets support wider integers during translation only.

String constants must contain valid UTF-8. Mamba preserves embedded null characters and performs no Unicode normalization. Host callers should pass non-null references to valid Unicode strings. Concatenation and equality comparison use the host's standard library. Division and remainder by zero raise the host arithmetic exception. Both targets follow the integer rules in §7 of the [working draft](draft/J0001R1.pdf).

## Memory orders

In Jvav, `memory_order` is a distinct type. Host callers must use one of the following integer encodings for a parameter of this type.

| Member | Host value | JVM fence | .NET fence |
| --- | ---: | --- | --- |
| `relaxed` | 0 | None | None |
| `acquire` | 1 | `acquireFence` | `MemoryBarrier` |
| `release` | 2 | `releaseFence` | `MemoryBarrier` |
| `acquire_release` | 3 | `fullFence` | `MemoryBarrier` |
| `sequentially_consistent` | 4 | `fullFence` | `MemoryBarrier` |

The table shows how Mamba compiles `atomic_thread_fence` with a constant argument. JVM fences use [VarHandle](https://docs.oracle.com/en/java/javase/21/docs/api/java.base/java/lang/invoke/VarHandle.html) and require Java 9 or later. The .NET backend calls [Thread.MemoryBarrier](https://learn.microsoft.com/en-us/dotnet/api/system.threading.thread.memorybarrier). For a runtime argument, both backends skip the fence for `relaxed` and use a full fence otherwise.

## Inline calls

The JVM and .NET backends expand `inline` and `forceinline` calls in the shared instruction stream before serialization. Argument expressions retain their evaluation order. Each expansion has separate local slots and a common continuation for its returns. Public methods remain available to the host. If expansion would exceed a format limit, the compiler can retain ordinary `inline` calls silently. A required expansion that cannot fit produces a diagnostic.

## Code generation

C++ callers link against `mamba_managed` and include [code_generation/managed.h](../src/mamba/include/code_generation/managed.h). The result of `emit_managed` is the complete binary and may contain zero bytes. The command-line driver writes to a temporary file in the destination directory and replaces the destination only after the temporary file closes successfully.

The [shared lowering stage](../src/mamba/src/code_generation/managed/lowering.cpp) turns binding results and reachable basic blocks into typed stack instructions. It initially represents locals and parameters by logical indices. Each branch references a label within its method. File initializers and user functions go through the same process.

- The [JVM backend](../src/mamba/src/code_generation/managed/jvm.cpp) allocates local variable slots and emits the constant pool, method descriptors and `Code` attributes. It uses class file version 49.0, so the JVM infers stack types. Each method can contain up to 65,535 bytes of bytecode. Parameters of a static method can occupy up to 255 slots, with each `double` or `long` taking two. See [JVMS Chapter 4](https://docs.oracle.com/javase/specs/jvms/se21/html/jvms-4.html).
- The [.NET backend](../src/mamba/src/code_generation/managed/assembly.cpp) writes [CIL method bodies](../src/mamba/src/code_generation/managed/cil.cpp), CLI metadata and the metadata heaps into an IL-only PE32 DLL. It uses two-byte table indices and currently supports up to 65,534 methods and 65,534 fields. See [ECMA-335, Partitions II and III](https://ecma-international.org/publications-and-standards/standards/ecma-335/) and the [PE format](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format).

## Verification with the host toolchains

Run these commands from the repository root with Python 3, a JDK and the .NET 8 SDK installed.

```sh
python3 src/mamba/tests/managed/verify.py build/project
python3 src/mamba/tests/managed/instructions.py build/project
python3 src/mamba/tests/managed/instructions_coverage.py build/project
```

The instruction checks run representative methods, decode the generated instructions and verify the diagnostic for each unavailable entry.

The script generates both binaries in a temporary directory. It compiles the Java caller with `javac` and runs it with `-Xverify:all`. The C# compiler references the DLL directly. Calling the generated static methods causes the CLR to compile them. Both callers check cross-file initialization, recursion, short-circuit evaluation, floating-point comparisons, strings, long branches and decimal conversion in the standard library.

If you have ILVerify installed, you can also check every method in the assembly. Substitute the paths to your local tool and .NET runtime directory.

```sh
python3 src/mamba/tests/managed/verify.py build/project \
  --ilverify /path/to/ilverify \
  --references /path/to/shared/Microsoft.NETCore.App/8.0.3
```
