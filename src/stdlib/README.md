# Jvav standard library

The standard library ships as Jvav source files. Pass the files you need to Mamba alongside your application. Include the dependencies of each file. Library declarations can appear in any input order.

## Use a library function

Save this function in `MathLib.jvav`. It adds two signed integers and clamps the result if the sum would overflow.

```jvav
fun add(left: int, right: int): int {
    return std_int_saturating_add(left, right)
}
```

From the root of an extracted toolchain, compile the example and the integer library together.

```sh
bin/mamba --emit-jvm MathLib.jvav stdlib/numeric/integer.jvav -o MathLib.class
```

From a source checkout, use `build/project` and `src/stdlib/numeric/integer.jvav` instead. The [managed backend guide](https://github.com/heckerpowered/Jvav/blob/main/docs/managed.md) explains how to call the generated methods from Java or C#.

The original ASCII, integer and decimal functions share the unnamed namespace. The `std_` prefix is a naming convention. The compiler reports duplicate declarations if your program defines a function with the same name as one in a library file. Mamba emits code for every file you pass, even if your application never calls its functions.

### Native programs

These examples assume a source build with LLVM enabled and a `main.jvav` file that defines the native entry point. On macOS, a program that uses only ASCII and integer operations can link directly with Clang.

```sh
build/project -c main.jvav src/stdlib/text/ascii.jvav src/stdlib/numeric/integer.jvav -o app.o
clang app.o -o app
```

For decimal formatting, include `decimal.jvav` and link the string runtime.

```sh
build/project -c main.jvav src/stdlib/text/decimal.jvav -o app.o
clang app.o build/libmamba_runtime.a -o app
```

## Namespaces and dependencies

`namespace` selects the namespace for the entire file. Multiple files can contribute functions and enums to the same namespace. `import` makes the direct members of a namespace available by short name in that file. Imports do not propagate across files or load source files from disk. Pass all the sources explicitly.

For example, save this file as `publish.jvav`.

```jvav
import std.atomic

fun publish_fence() {
    atomic_thread_fence(memory_order.release)
}
```

From the repository root, include both [atomic.jvav](atomic/atomic.jvav) and [intrinsic.jvav](intrinsic/intrinsic.jvav).

```sh
build/project --emit-llvm publish.jvav src/stdlib/atomic/atomic.jvav src/stdlib/intrinsic/intrinsic.jvav -o publish.ll
```

The two files refer to each other's declarations. The first declares the enum and the public wrapper. The second imports the enum and wraps a compiler instruction in an ordinary Jvav function. Neither runs initialization code. Fully qualified references outside directives produce a warning. `memory_order.release` is ordinary member selection.

Both wrappers use `forceinline`. A call expands in the caller even across files. The [instruction catalog](intrinsic/README.md) lists other targets and distinguishes reference entries from callable functions.

### Memory orders and fences

`atomic_thread_fence(order: memory_order)` evaluates its argument once. `relaxed` emits no fence. `acquire` orders earlier reads before later accesses. `release` orders earlier accesses before later writes. `acquire_release` combines both guarantees. `sequentially_consistent` also participates in the total order of sequentially consistent fences. The function is impure. A fence alone does not make shared variables atomic.

The `__fence` instruction takes an enum with five members in the order shown above. Names starting with `__` are reserved. Use `import std.intrinsic` and `thread_fence(order)` for direct access to the library wrapper. Its namespace and function name are ordinary source names. See the [native](../../docs/llvm.md#memory-orders) and [managed](../../docs/managed.md#memory-orders) guides for target mappings.

## Function reference

### [ASCII](text/ascii.jvav)

Pass a character code as an `int`. The classification functions return `false` for values outside the inclusive range 0–127. Case conversion leaves all values outside the relevant letter range unchanged.

| Function | Result |
| --- | --- |
| `std_ascii_is_digit`, `std_ascii_is_hex_digit` | Whether the code represents a decimal or hexadecimal digit, respectively |
| `std_ascii_is_upper`, `std_ascii_is_lower` | Whether the code represents an uppercase or lowercase letter, respectively |
| `std_ascii_is_alpha`, `std_ascii_is_alnum` | Whether the code represents a letter, or a letter or digit, respectively |
| `std_ascii_is_space` | `true` for a space or a code from 9 through 13 |
| `std_ascii_to_upper`, `std_ascii_to_lower` | The corresponding uppercase or lowercase character code |
| `std_ascii_hex_value` | The digit value from 0 through 15, or −1 for an invalid digit |

### [Integers](numeric/integer.jvav)

| Function | Result |
| --- | --- |
| `std_int_min`, `std_int_max` | The smaller or larger of two integers, respectively |
| `std_int_sign` | −1 for a negative value, 0 for zero and 1 for a positive value |
| `std_int_saturating_add`, `std_int_saturating_sub` | The sum or difference clamped to the signed 32-bit range [−2,147,483,648, 2,147,483,647] |

Saturating arithmetic uses the sign of the right operand to choose which bound to check. Short-circuit evaluation ensures that the bound itself can be computed safely. Subtraction checks the difference directly because negating the minimum signed integer would overflow.

### [Decimal formatting](text/decimal.jvav)

`std_decimal_digit_text` returns a one-character string for an integer from 0 through 9 and the empty string for any other input.

`std_int_to_string` returns decimal text with a leading minus sign for negative values. Zero becomes `"0"`. Positive values have no sign, and the result has no leading zeros.

The formatter keeps the remaining value nonpositive so it can handle `-2147483648`, whose positive magnitude does not fit in an `int`. Integer division truncates toward zero, so `quotient * 10 - remaining` always yields a digit from 0 through 9.

## Extending the library

Library functions use the same name lookup, type checking and calling rules as application code. Implement algorithms in Jvav where the language provides the necessary operations. For example, `std_int_to_string` determines the sign and digit order using arithmetic, control flow and string concatenation.

The native [string runtime](https://github.com/heckerpowered/Jvav/blob/main/src/runtime/src/string.c) manages opaque handles, byte storage, reference counts, concatenation and equality. Jvav code cannot access the underlying bytes directly. Algorithms that need byte access will require bounds and lifetime rules for that access. See [string ownership](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#string-ownership) for the current contract.

Native applications and libraries can use [`extern` declarations](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#external-functions) to call functions such as `getchar` and `putchar`. Declare each symbol once per compilation. Formatting, line endings and retry behavior can stay in Jvav code.
