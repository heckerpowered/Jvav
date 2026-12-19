# Jvav standard library

The standard library ships as Jvav source files. Pass the files you need to Mamba alongside your application. Each file works independently and contains no top-level initialization code, so the library files can appear in any order.

## Use a library function

Save this function in `MathLib.jvav`. It adds two signed integers and clamps the result if the sum would overflow.

```jvav
fun add(left: int, right: int): int {
    return std_int_saturating_add(left, right)
}
```

From the root of an extracted toolchain, compile the example and the integer library together.

```sh
bin/project --emit-jvm MathLib.jvav stdlib/integer.jvav -o MathLib.class
```

From a source checkout, use `build/project` and `src/stdlib/integer.jvav` instead. The [managed backend guide](https://github.com/heckerpowered/Jvav/blob/main/docs/managed.md) explains how to call the generated methods from Java or C#.

All functions share a namespace. The `std_` prefix is a naming convention. The compiler reports duplicate declarations if your program defines a function with the same name as one in a library file. Mamba emits code for every file you pass, even if your application never calls its functions.

### Native programs

These examples assume a source build with LLVM enabled and a `main.jvav` file that defines the native entry point. On macOS, a program that uses only ASCII and integer operations can link directly with Clang.

```sh
build/project -c main.jvav src/stdlib/ascii.jvav src/stdlib/integer.jvav -o app.o
clang app.o -o app
```

For decimal formatting, include `decimal.jvav` and link the string runtime.

```sh
build/project -c main.jvav src/stdlib/decimal.jvav -o app.o
clang app.o build/libmamba_runtime.a -o app
```

## Function reference

### [ASCII](ascii.jvav)

Pass a character code as an `int`. The classification functions return `false` for values outside the inclusive range 0–127. Case conversion leaves all values outside the relevant letter range unchanged.

| Function | Result |
| --- | --- |
| `std_ascii_is_digit`, `std_ascii_is_hex_digit` | Whether the code represents a decimal or hexadecimal digit, respectively |
| `std_ascii_is_upper`, `std_ascii_is_lower` | Whether the code represents an uppercase or lowercase letter, respectively |
| `std_ascii_is_alpha`, `std_ascii_is_alnum` | Whether the code represents a letter, or a letter or digit, respectively |
| `std_ascii_is_space` | `true` for a space or a code from 9 through 13 |
| `std_ascii_to_upper`, `std_ascii_to_lower` | The corresponding uppercase or lowercase character code |
| `std_ascii_hex_value` | The digit value from 0 through 15, or −1 for an invalid digit |

### [Integers](integer.jvav)

| Function | Result |
| --- | --- |
| `std_int_min`, `std_int_max` | The smaller or larger of two integers, respectively |
| `std_int_sign` | −1 for a negative value, 0 for zero and 1 for a positive value |
| `std_int_saturating_add`, `std_int_saturating_sub` | The sum or difference clamped to the signed 32-bit range [−2,147,483,648, 2,147,483,647] |

Saturating arithmetic uses the sign of the right operand to choose which bound to check. Short-circuit evaluation ensures that the bound itself can be computed safely. Subtraction checks the difference directly because negating the minimum signed integer would overflow.

### [Decimal formatting](decimal.jvav)

`std_decimal_digit_text` returns a one-character string for an integer from 0 through 9 and the empty string for any other input.

`std_int_to_string` returns decimal text with a leading minus sign for negative values. Zero becomes `"0"`. Positive values have no sign, and the result has no leading zeros.

The formatter keeps the remaining value nonpositive so it can handle `-2147483648`, whose positive magnitude does not fit in an `int`. Integer division truncates toward zero, so `quotient * 10 - remaining` always yields a digit from 0 through 9.

## Extending the library

Library functions use the same name lookup, type checking and calling rules as application code. Implement algorithms in Jvav where the language provides the necessary operations. For example, `std_int_to_string` determines the sign and digit order using arithmetic, control flow and string concatenation.

The native [string runtime](https://github.com/heckerpowered/Jvav/blob/main/src/runtime/src/string.c) manages opaque handles, byte storage, reference counts, concatenation and equality. Jvav code cannot access the underlying bytes directly. Algorithms that need byte access will require bounds and lifetime rules for that access. See [string ownership](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#string-ownership) for the current contract.

Native applications and libraries can use [`extern` declarations](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#external-functions) to call functions such as `getchar` and `putchar`. Declare each symbol once per compilation. Formatting, line endings and retry behavior can stay in Jvav code.
