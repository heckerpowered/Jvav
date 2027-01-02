# Jvav standard library

Mamba and the language server include the Jvav sources for the namespaces below. Import the namespaces you use. The command-line compiler adds their sources and dependencies to the compilation automatically.

The [standard library API proposal](../../docs/draft/discussion.md#standard-library-api-proposal) describes planned additions separately from the available interfaces documented here.

## Platform implementations

The [OS backends](detail/os/) implement standard library operations. The compiler selects sources using their target conditions. Application code uses the public modules below. Explicit OS bindings such as `std.system.posix` and `std.system.windows` remain in [system](system/).

## Reading an error

Catch the full exception with `catch (e)` to keep its numeric cause. Use `e.name` for the qualified member and `e.message` for a human-readable description. A zero `e.code` means no numeric cause was saved. For example, an invalid port has a static explanation even before the first system call. When `e.code` is nonzero, interpret it in `e.domain`. Reading `message` can query the host and allocate a string. Branch on the member and code, since translated text can change. Use `throw e` to forward the cause unchanged.

Import [`std.system.fault`](system/fault.jvav) for `system_fault` on desktop, standalone ELF and UEFI targets. On bare metal, connect the kernel’s [exception dispatcher](intrinsic/README.md#recovering-synchronous-faults) before using protected operations.

For a native fault record on desktop, import [`std.memory.mapping`](memory/fault.jvav). Decode the original record with the function for its platform, even when reading it on a different host. Each function returns `system_fault?` and yields `null` for an unknown code.

| Record | Call | Result |
| --- | --- | --- |
| Windows SEH exception code | `fault_from_seh(0xc0000005)` | `access_violation` |
| Linux x86-64 or AArch64 signal and cause | `fault_from_linux_signal(8, 1)` | `integer_divide_by_zero` |
| Darwin signal and cause | `fault_from_darwin_signal(8, 1)` | `float_divide_by_zero` |

These functions classify data without installing handlers. The `mapped_span` operations can raise only `system_fault.in_page_error` and `system_fault.unavailable`. For a Windows in-page error, the exception cause holds the underlying I/O status. Pass the original exception code to `fault_from_seh`. Keep the raw codes alongside the classification.

To handle a synchronous memory fault during a direct span or pointer access, name `system_fault` in a handler. For example, given a writable `span<byte>` named `bytes` with at least one element, the following writes its first byte.

```jvav
try {
    bytes[0] = 0
} catch (e: system_fault) {
    println(e)
}
```

The handler also covers recoverable synchronous faults in functions called from the `try` body on the same thread. You can match a single cause such as `catch (system_fault.array_bounds_exceeded)`. Runtime integer division by zero, bounds failures and supported native faults leave the ordinary exception set and `noexcept` unchanged. Catch-all handlers do not intercept them. An explicit `throw` still follows ordinary exception rules. `fastfail()` remains fatal.

An invalid pointer can still refer to writable memory. Recovery provides no address validation or rollback. Use foreign calls only when they can be abandoned safely. See [protected memory access](../../docs/llvm.md#protected-memory-access) for platform, signal and cleanup requirements.

For project tests, import [`std.testing`](testing/testing.jvav) and run [`lakers test`](../../docs/kdj.md#run-tests). The assertions throw `assertion_error` in both debug and release builds.

The [standard library test suite](../../test/stdlib/README.md) exercises the public APIs from a separate Lakers project. From the repository root, run `build/lakers --project test/stdlib test` after rebuilding Mamba.

Import [`std.concurrency.async`](concurrency/async.jvav) for [asynchronous tasks](#asynchronous-tasks), timers and cooperative cancellation. See the [native backend guide](../../docs/llvm.md#async-functions-and-coroutines) for scheduling.

Use `await task` to wait for completion. To inspect a task without suspending, check `task.done()` first. Once it returns true, `task.result()` returns the value or rethrows the stored exception. A successful `awaitable<void>` returns normally. Reading a pending result traps. Neither a read nor an await consumes the shared outcome.

For a struct result, each `await` or `result()` on an `awaitable<T>` and each `result()` on a `coroutine<T>` returns a copy. A copy constructor can throw without changing the stored outcome. Both `generator<T>` and `async_generator<T>` support move-only structs. Each `next()` transfers one buffered value to its caller. These four forms require a struct without reference fields.

Import [`std.concurrency.thread`](concurrency/thread.jvav) to [start a native thread](#native-threads) and join it synchronously or asynchronously.

Import [`std.concurrency.coroutine`](concurrency/coroutine.jvav) for manual `coroutine<T>` handles and reusable `generator<T>` sources. See `[stmt.yield]`, `[lib.coroutine]` and `[lib.generator]` in the [draft](../../docs/draft/J0001R1.pdf) for suspension, iteration and cleanup.

## Scope functions

Import [`std.scope`](scope/scope.jvav) to run a block once on a value. Choose the function by how the block refers to the input and what you want to keep.

| Inside the block | Keep the result | Keep the input |
| --- | --- | --- |
| `it` or a named parameter | `x.let { ... }` | `x.also { ... }` |
| `this` or unqualified members | `x.run { ... }` or `with(x) { ... }` | `x.apply { ... }` |

`apply` configures a shared object. It excludes structs because a block receiving a struct by value would change a copy. The two predicate functions return an optional. Use `take_if` to keep a matching value and `take_unless` to reject one.

```jvav
import std.scope

class settings(var port: int)

fun server(port: int?): int {
    val chosen = port?.take_if { it > 0 } ?: 8080
    val config = settings(0).apply { this.port = chosen }
    return with(config) { this.port }
}
```

Here a missing or nonpositive port selects 8080. The safe call skips the predicate for a missing port. If a block throws, the exception propagates.

## Describing a user interface

[`std.ui`](ui/ui.jvav) builds a platform-independent description of a window. Construction has no display side effects. In a native macOS or Windows executable, call `run()` on the description to open the window and process events until it closes.

```jvav
import std.ui

fun main_window(): window_description {
    return window("Jvav", width: 800, height: 600) {
        column(spacing: 12) {
            text("Hello, desktop!")
            row(spacing: 8) {
                button("Greet") { message_box("Hello, Jvav!") }
                button("About") { message_box("A portable window description") }
            }
        }
    }
}

fun main(): int {
    main_window().run()
    return 0
}
```

Window dimensions describe the initial client area in logical units. Each layout block runs once. The window and columns stack children vertically. Rows place them horizontally. Spacing defaults to zero and applies only between children. Nonpositive window dimensions and negative gaps fail before the corresponding block runs.

Run one window at a time on the main thread. The [AppKit host](detail/os/ui/darwin.jvav) uses native stack views, labels, buttons and modal alerts. The [Win32 host](detail/os/ui/windows.jvav) uses static text, push buttons and an owned message box. It sizes controls at creation using the system DPI and requires Windows 10 version 1607 or later. Use [`--subsystem windows`](../../docs/windows-sysroot.md#choose-the-application-subsystem) to launch without a console.

Handlers execute on the UI thread. A handler exception closes the window and propagates to the caller of `run()`. Native setup or event loop failures throw `ui_error.native_failure`. Other targets can still build a description and pass it to a custom host.

A host reads `children.size()` and `children[index]` in order and matches each `control` case. It chooses the native widgets or drawing operations and maps logical units to the display. On activation, the host calls the button's `action.invoke(actions)` with its implementation of `ui_actions`. The handler runs synchronously and may capture application state. The host implements `message_box` and decides which window owns the message and how to display it.

## Strings as data

The Jvav standard library generally avoids interfaces that parse a string at run time to decide how an operation should work. It will not support format strings, even when they could be parsed at compile time. The language allows applications and third-party libraries to implement and use them.

Pass text and typed values in order. For example, [`format("id={}", 42)`](#building-strings) returns `"id={}42"`. Use `format("id=", 42)` for `"id=42"` or `format("id=0x", hex(42))` for `"id=0x2a"`. The same rule applies to [`print` and `println`](#printing-a-sequence-of-values).

The library still parses input data. For example, [`scan(input, hex(ref address))`](#scanning-fields-and-lines) reads hexadecimal digits from the input. The argument `hex(ref address)` selects the conversion. [`json.parse(text)`](#json) reads a JSON document.

## Use a library function

Save this function in `MathLib.jvav`. It returns the greatest common divisor of two signed integers in hexadecimal.

```jvav
import std.math
import std.format

fun common_factor(left: int, right: int): string = hexadecimal(gcd(left, right))
```

From the root of an extracted toolchain, compile the example for the JVM.

```sh
bin/mamba --emit-jvm MathLib.jvav -o MathLib.class
```

From a source checkout, use `build/mamba`. The [managed backend guide](https://github.com/heckerpowered/Jvav/blob/main/docs/managed.md) explains how to call the generated methods from Java or C#.

## Editor documentation

Start each function comment with a short summary of what the caller can do. Name the destination, units or other behavior that distinguishes the overload. The completion list shows this paragraph alone. Use later paragraphs for a small example, the return value, and any failure or retry rules. See [`print` and `println`](io/io.jvav).

The language server uses the diagnostic language for standard library tooltips. English comes from the declaration's `/** ... */` comment. To add a Simplified Chinese translation, put the English text and its translation in the `documentation` object in [zh-CN.json](locales/zh-CN.json). Join wrapped lines with a space and separate paragraphs with `\n\n`. A change to the English text falls back to the original comment until the translation key is updated.

The `instructions` object translates notes and templates from the instruction catalogs. Keep placeholders such as `{opcode}` unchanged. For a worked example, add a target and mnemonic to [usage.json](intrinsic/usage.json). Use Jvav syntax in `example` and translate the English `summary` and `remarks` in `instructions`. Optional `parameters` describe the source operands for signature help. Completion shows the example first and hover keeps the encoding details below it. Rebuild the `lsp` target after editing translations.

## Primitive functions and global lookup

Use `import std.cryptography` for high-level operations such as `aes_ccm.create()`. To work with caller-owned buffers, explicitly import `std.cryptography.primitives.aes_ccm` or use `::std.cryptography.primitives.aes_ccm.aes_ccm_open`. The editor offers primitive functions in the imported namespace and when browsing that path after `::`. It omits them from ordinary auto-import suggestions. Existing calls, signature help and navigation keep their usual meaning.

Library authors can put `[primitive]` before a top-level function or a namespace directive. A namespace annotation covers its top-level functions across files. Child namespaces opt in independently. A name with any ordinary overload remains eligible for auto-import. Use `private` for file-local functions.

For low-level channel operations, import `std.io.device`. The primitives `stream_readable`, `stream_writable`, `stream_line_buffered`, `stream_read`, `stream_write` and `stream_writev` replace the corresponding `jvav_stream_*` names. Direct transfers bypass the standard stream buffers. Use `std.io` for buffered reads and writes.

The bundled library reserves `__` for implementation functions shared across files, such as `__ip_endpoint`. These names can change with the implementation. The editor keeps them out of ordinary completion lists. The remaining `jvav_` function names are ABI symbols shared with the runtime or host.

```jvav
namespace sample

[primitive]
fun twice(x: int): int = x + x

fun compute(twice: int): int = ::twice(twice)
fun divisor(a: int, b: int): int64 = ::std.math.gcd(a, b)
```

In `compute`, the call selects the top-level function and the argument selects the parameter. In `divisor`, the driver loads `std.math` without adding its names to the file's short-name lookup.

## Modules

Import each namespace you use. For example, `std.collections` provides containers and lazy transformations. Add `std.collections.sequence` for `range`, `as_sequence` and named sequence types.

| Task | Import |
| --- | --- |
| Search strings or views, classify ASCII characters, validate UTF-8 | [`std.text`](text/view.jvav), [`std.text.ascii`](text/ascii_operations.jvav), [`std.text.utf8`](text/utf8.jvav) |
| Normalize text or iterate extended grapheme clusters | [`std.text.unicode`](text/unicode/unicode.jvav) |
| Encode text or binary data, store bytes, parse and generate UUIDs | [`std.text.encoding`](text/encoding.jvav), [`std.memory.buffer`](memory/buffer.jvav), [`std.utility.uuid`](utility/uuid.jvav) |
| Convert numbers, manipulate bits, generate simulation data | [`std.math`](math/conversion.jvav), [`std.math.bit`](math/bit.jvav), [`std.math.random`](math/random.jvav) |
| Compute with complex numbers or sample ordered ranges | [`std.math.complex`](math/complex.jvav), [`std.algorithm`](algorithm/ordering.jvav) |
| [Install kernel interrupt entries](intrinsic/README.md#standalone-interrupt-entries) | [`std.system.x86_64.interrupt`](system/x86_64/interrupt.jvav), [`std.system.aarch64.interrupt`](system/aarch64/interrupt.jvav) |
| [Lay out a standalone ELF image](../../docs/kdj.md#custom-elf-layouts) or read a linker symbol address | [`std.build.link`](build/link.jvav), [`std.link`](link/symbols.jvav) |
| Store values or traverse them lazily | [`std.collections`](collections/vector.jvav), [`std.collections.sequence`](collections/sequence.jvav) |
| Allocate and release objects in groups | [`std.memory.allocator`](#linear-allocation) |
| Build text, log records or style terminal output | [`std.io`](#building-strings), [`std.io.logging`](#logging), [`std.io.terminal`](#terminal-output-and-input) |
| Read and write CSV or TSV, including typed records | [`std.serialization.csv`](#csv) |
| Encode, inspect or decode JSON | [`std.serialization.json`](#json) |
| Read host properties and environment variables | [`std.system`](#process-environment) |
| Schedule continuations or dispatch work to a pool | [`std.concurrency.async` and `std.concurrency.thread`](#schedulers-and-thread-pools) |
| Measure intervals, set deadlines, read the system clock or use calendar dates | [`std.time`](#time) |
| Await a task, resume a coroutine or generator, order memory accesses | [`std.concurrency.async`](concurrency/async.jvav), [`std.concurrency.coroutine`](concurrency/coroutine.jvav), [`std.concurrency.atomic`](concurrency/atomic.jvav) |
| Run an isolated in-process IPv4/IPv6 network | [Virtual Ethernet and user-space TCP/UDP](network/README.md#in-process-networks), [network_stack](network/stack.jvav) |
| Send HTTP requests, resolve names or use TCP directly | [`std.network`](network/README.md), [`std.network.dns`](network/dns.jvav), [`std.network.tcp`](network/tcp.jvav) |
| Use IPv6 control messages and extension headers | [Advanced IPv6 sockets](network/README.md#advanced-ipv6-sockets), [`std.network.ip6`](network/ip6/headers.jvav), [`std.network.raw`](network/ip6/extensions.jvav) |
| Exchange datagrams or WebSocket messages | [`std.network.udp`](network/udp/socket.jvav), [`std.network.websocket`](network/websocket/client.jvav) |
| Compose paths, read and write files, traverse directories | [`std.io.filesystem`](#filesystem) |
| Start a program, capture output or wait for exit | [`std.system.process`](#child-processes) |
| List processes or inspect one by PID or name | [`std.system.process`](#inspecting-processes) |
| Compress streams or read and write ZIP entries | [`std.io.compression`](#compression), [`std.io.archive`](#zip-archives) |
| Wait for process signals or load a native library | [`std.system.signal`](#system-signals), [`std.system.dynamic_library`](system/dynamic_library/library.jvav) |
| Work with managed results or caller-provided buffers | [`std.cryptography`](cryptography/README.md), [`std.cryptography.primitives`](cryptography/primitives/README.md) and its algorithm modules |

See [native sysroots](../../docs/native-sysroots.md) for the generated POSIX headers, Android NDK APIs, Apple Mach APIs and UEFI tables.

The [WDK bindings](system/windows/wdk/) use `std.system.windows.wdk.<header>`. Import `wdm` for `DRIVER_OBJECT`, `ntddk` for contiguous memory routines and `ntstatus` for status constants. See the [driver project](../../examples/virtualization-driver/).

For a bounded 16-bit guest in a Windows x64 driver, import [`std.system.windows.virtualization`](system/windows/virtualization/real_mode.jvav) and compile with `--cpu-features vmx,svm` in Lakers. Call `run_real_mode(value)` to verify a single AX round trip on Intel VMX or AMD SVM. The [sequence overload](../../examples/virtualization-driver/vm_roundtrip/src/jvx.jvav) accepts 1–16 `ax_instruction(opcode, result)` entries and an equally sized writable span of 16-bit words. It uses EPT on Intel or nested paging with NX on AMD. The library emits a fixed guest program, checks its exits and copies back its stores only on success. Reusing an opcode with different results in one run is invalid.

Both calls are unsafe, synchronous and return `NTSTATUS`. Serialize them on a dedicated test system at `PASSIVE_LEVEL`. The library pins the calling thread and temporarily masks interrupts during execution. The [hardware restrictions](../../examples/virtualization-driver/README.md#limits) apply even when the processor reports virtualization support.

[`std.system.windows`](system/windows/types.jvav) defines Windows types for x64 and ARM64. Import a [header module](system/windows/headers/) such as `std.system.windows.fileapi` for `fileapi.h`. You can also use [`std.system.windows.kernel32`](system/windows/kernel32.jvav), [`std.system.windows.user32`](system/windows/user32.jvav) or [`std.system.windows.ntdll`](system/windows/ntdll.jvav) for the APIs you use. See the [Windows sysroot guide](../../docs/windows-sysroot.md).

[`std.vulkan`](vulkan/shader.jvav) provides stage inputs, outputs, texture sampling and storage buffers for [Vulkan shaders](../../docs/llvm.md#vulkan-shaders). Compile one entry at a time with `--emit-spirv`.

Use `bitfloat(N, E)` for a binary format with N total bits and E exponent bits. Mamba loads [the arithmetic implementation](math/bitfloat.jvav) automatically. See the [width limits and storage rules](../../docs/llvm.md#binary-floating-point-formats).

```jvav
using half = bitfloat(16)
using sample = bitfloat(37, 9)

fun square<val N: int, val E: int>(x: bitfloat(N, E)): bitfloat(N, E) = x * x
fun measure(x: half): sample = square(x as sample)
```

`typeof(sample).bit_width` is 37 and `typeof(sample).exponent_width` is 9. Normal values have 28 bits of precision. Use `as` to round to the nearest representable value with ties to even and `as?` to require an exact result. Decimal literals start as `double` or, with the `f` suffix, `float`. Converting a literal to a wider format cannot recover digits lost in that first rounding.

The following functions are declared `constexpr`. They can run during translation or at run time.

| Import | Functions | Contract |
| --- | --- | --- |
| [`std.math`](math/integer.jvav) | `min`, `max` | Select the smaller or larger of two numbers. Both return the second argument on a tie or an unordered comparison. |
| `std.math` | `coerce_at_least`, `coerce_at_most`, `coerce_in` | Apply a lower bound, an upper bound or both. The result uses the common numeric type of the value and the bounds. |
| `std.math` | `abs`, `gcd`, `lcm` | Integer results preserve the signedness of the common integer type and have twice its width. The target must support the result width. For example, `abs(int)` returns `int64` and `gcd(ubitint(65), ubitint(65))` returns `ubitint(130)`. `abs(double)` returns `double`. `gcd(0, 0)` is zero. Either zero argument makes the LCM zero. |
| `std.math` | `pow`, `isqrt` | `pow` accepts an integer or `double` base and a nonnegative integer exponent. It returns the base type, with wrapping integer arithmetic. An exponent of zero yields one in that type. `isqrt` accepts an integer, rounds down and returns −1 for negative inputs. |
| `std.math` | `floor_div`, `ceil_div`, `floor_mod` | Use the common integer type. Round the quotient down or up. A nonzero floor remainder has the divisor's sign. Division by zero and overflow follow integer arithmetic. |
| `std.math` | `midpoint`, `is_even`, `is_odd`, `is_square` | The midpoint avoids overflow for finite arguments. Integer midpoints round toward the first argument. The predicates accept integers of any supported width. |
| [`std.math`](math/floating.jvav) | `pi`, `tau`, `e`, `degrees`, `radians`, `lerp`, `is_nan`, `is_infinite`, `is_finite` | `double` constants, angle conversion, linear interpolation and classification. `lerp(a, b, t)` extrapolates when `t` is outside [0, 1]. |
| [`std.math`](math/conversion.jvav) | `sign`, `fits_int`, `saturating_int` | `sign` returns −1, 0 or 1. For an `int64` value, check whether it fits in `int` or clamp it during conversion. |
| `std.math` | `saturating_add`, `saturating_sub`, `saturating_mul` | Clamp the exact result to the signed 32-bit range. |
| [`std.math.bit`](math/bit.jvav) | `popcount`, `count_leading_zeros`, `count_trailing_zeros`, `is_power_of_two` | For an unsigned word of width N, zero has N leading and trailing zeros and is not a power of two. |
| `std.math.bit` | `rotate_left`, `rotate_right`, `reverse_bits`, `byteswap` | Signed rotation distances wrap modulo the word width. Byte reversal requires a whole number of bytes and preserves bit order within each byte. |
| [`std.text.ascii`](text/ascii_operations.jvav) | `is_ascii`, `is_digit`, `is_hex_digit`, `is_alpha`, `is_alnum`, `is_upper`, `is_lower`, `is_space`, `is_blank`, `is_control`, `is_printable`, `is_graphic`, `is_punctuation` | Take an integer character code. All predicates return false outside 0–127. Blank characters are space and tab. Graphic characters are printable characters except space. |
| `std.text.ascii` | `to_lower`, `to_upper`, `hex_value` | Case conversion preserves nonletters. Invalid hexadecimal digits yield −1. |
| [`std.format`](format/integer.jvav) | `format_int`, `binary`, `octal`, `decimal`, `hexadecimal` | Signed `int64` values use lowercase digits, a minus sign for negative values and no prefix. `format_int(value, base)` accepts bases 2–16 and returns `""` otherwise. |
| [`std.format`](format/data.jvav) | `bit_rate`, `byte_rate`, `byte_size`, `binary_size` | Format counts and rates with automatic or fixed units. See [Data sizes and rates](#data-sizes-and-rates). |
| [`std.math.random`](math/random.jvav) | `random_engine`, `pcg32`, `xoshiro256ss`, `xorshift32` | See [Random numbers](#random-numbers) for reproducible draws and distributions. For `xorshift32`, keep the returned word as the next state. Zero starts the same sequence as one. |

### Data sizes and rates

Import `std.format`. Pass bits per second to `bit_rate`, bytes per second to `byte_rate` and bytes to both size functions. Each accepts signed and unsigned integers up to 64 bits wide and returns a string. Negative inputs return an empty string.

```jvav
import std.format

fun link_label(speed: uint64?): string = speed?.bit_rate() ?: "Unknown"
fun fixed_rate(speed: uint64): string = speed.bit_rate(unit: data_unit.mega, precision: 1, trim: false)
```

| Call | Result |
| --- | --- |
| `bit_rate(2500000000)` | `2.5 Gbps` |
| `fixed_rate(2500000000)` | `2500.0 Mbps` |
| `byte_rate(125000000)` | `125 MB/s` |
| `byte_size(1536000)` | `1.536 MB` |
| `binary_size(1536000)` | `1.46 MiB` |
| `byte_rate(1536, unit: data_unit.kibi, decimal_point: ",", separator: "")` | `1,5KiB/s` |

Choose `unit: data_unit.automatic` for steps of 1000 or `data_unit.automatic_binary` for steps of 1024. Only `binary_size` defaults to binary steps. Use `data_unit.base` to keep the input unit, or fix a prefix from `kilo` to `exa` or `kibi` to `exbi`. Changing the prefix preserves the distinction between bits and bytes.

`precision` accepts 0 through 18 decimal places. The default is 3 for `byte_size` and 2 for the other functions. Set `trim: false` to retain trailing zeros. The default decimal point is a period and the default separator is one space.

`data_rounding.nearest` rounds exact halves up. Select `data_rounding.down` to truncate or `data_rounding.up` to round any remainder up. If rounding reaches the next unit, automatic mode promotes the result. For example, `byte_size(999995, precision: 2)` returns `1 MB`. Adding `unit: data_unit.kilo` gives `1000 kB`.

### Mathematics

Use `value.coerce_at_least(1)` to set a floor and `value.coerce_at_most(100)` to set a ceiling. A value inside the bounds passes through unchanged.

| Call | Result range |
| --- | --- |
| `value.coerce_in(0.0..1.0)` | Both endpoints included, also written `value.coerce_in(0.0, 1.0)` |
| `value.coerce_in(255..0)` | From 0 through 255, since closed endpoints can appear in either order |
| `value.coerce_in(0..<256)` | Integers from 0 through 255. An empty interval throws `interval_error.empty`. |

In an argument list, `a..b` calls `a.range_to(b)` and `a..<b` calls `a.range_until(b)`. Each produces one argument. To reuse an interval, store the result of the explicit call, for example `val bounds = low.range_to(high)`.

`std.math` provides `sqrt2`, `ln2`, `ln10` and `epsilon` for `double`. Both `is_normal` and `is_subnormal` exclude zero, infinities and NaNs. On hosted targets, use `complex<double>(3.0, 4.0)` from `std.math.complex`. Its `abs()` is 5 and its squared magnitude `norm()` is 25. Both `arg()` and `polar(radius, angle)` use radians.

```jvav
import std.math

constexpr val pages = ceil_div(513, 256)
constexpr val index = floor_mod(-1, 24)
constexpr val center = midpoint(int.min_value, int.max_value)

fun distance(x: double, y: double): double = hypot(x, y)
fun direction(x: double, y: double): double = degrees(atan2(y, x))
```

The three constants above evaluate to `3`, `23` and `-1`. Reversing the arguments to `midpoint` in this example yields zero.

The [hosted native functions](math/hosted.jvav) use the platform math library at run time. On Linux, include `-lm` when linking manually. The VS Code extension supplies it automatically. Angles are in radians. Domain errors, overflow, signed zeros and NaNs follow the platform library.

| Operation | Functions |
| --- | --- |
| Rounding and remainders | `floor`, `ceil`, `trunc`, `round`, `fmod`, `remainder` |
| Roots and length | `sqrt`, `cbrt`, `hypot` |
| Exponentials and logarithms | `exp`, `exp2`, `expm1`, `log`, `log2`, `log10`, `log1p` |
| Trigonometry | `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2` |
| Hyperbolic functions | `sinh`, `cosh`, `tanh`, `asinh`, `acosh`, `atanh` |
| Floating-point operations | `copysign`, `nextafter`, `fma` |

`round` breaks ties away from zero. `fmod` truncates the quotient, while `remainder` rounds it to the nearest integer with ties to even. `log` uses base `e`. For small arguments, `log1p(x)` and `expm1(x)` avoid the loss of precision in `log(1 + x)` and `exp(x) - 1`.

### Random numbers

Import [`std.math.random`](math/random.jvav) for simulations. Choose `random_engine(seed)` for SplitMix64, `pcg32(seed, stream: 54)` for PCG XSH RR or `xoshiro256ss(seed)` for xoshiro256**. All accept a `uint64` seed including zero. PCG uses the low 63 bits of the stream number, which defaults to 54. Each copy advances independently. To replay a run, preserve the engine type, seed, stream and order of calls. Hosted math functions can round differently across platforms.

```jvav
import std.math.random
import std.algorithm

fun draw(seed: uint64): int {
    var rng = pcg32(seed)
    var cards: int[6] = { 1, 2, 3, 4, 5, 6 }
    shuffle(cards, rng)
    val hand = sample(cards, 3, rng)
    val weights: int[3] = { 1, 2, 1 }
    return weighted_choice(hand, weights, rng)
}
```

The `random_source` concept interface requires `mut fun next_uint64(): uint64` producing uniform words. Its default methods also work on custom engines. Pass the engine as `mut E` with `E: random_source` to advance the caller's state.

| Call | Result |
| --- | --- |
| `rng.next_bool()` | Either Boolean value with equal probability |
| `rng.next_uint32()`, `rng.next_uint64()`, `rng.next_int()`, `rng.next_int64()` | All bit patterns of the result type |
| `rng.below(n)`, `rng.next_int(n)`, `rng.next_int64(n)` | An integer in `[0, n)` for positive `n` |
| `rng.next_float()`, `rng.next_double()` | A value in `[0, 1)` using 24 or 53 random bits |
| `rng.next_int(a, b)`, `rng.next_int64(a, b)`, `rng.next_double(a, b)` | A value in `[a, b)` for finite `a < b` |
| `rng.fill(destination)` | Fills a `byte[]` or `span<byte>`. Seeded engines emit each 64-bit word low byte first and discard the unused tail. |

`uniform(rng)` draws a unit double. Pass two `int`, `int64` or `double` endpoints for a half-open range. `bernoulli(rng, p)` returns true with probability `p`, which defaults to 0.5. Probabilities must be in `[0, 1]`. Invalid bounds and distribution parameters stop execution.

The [hosted distributions](math/distribution.jvav) use the platform math library. Both count distributions return `int64`. The binomial trial count and Poisson mean must be at most 2⁵³ − 1.

| Call | Parameters |
| --- | --- |
| `normal(rng, mean, deviation)` | Defaults to mean zero and standard deviation one. The deviation must be finite and nonnegative. |
| `exponential(rng, rate)` | Finite positive rate, default one. The mean is `1 / rate`. |
| `gamma(rng, shape, scale)` | Finite positive shape and scale. Scale defaults to one. The mean is `shape * scale`. |
| `binomial(rng, trials, probability)` | Nonnegative trial count and probability per independent trial |
| `poisson(rng, mean)` | Finite nonnegative expected count |

On hosted targets, also import [`std.math.random.system`](math/random/system.jvav). Use `var rng = make_random_engine()` for one system seed, or save `random_seed()` to initialize any of the three engines. `var rng = system_random()` requests fresh system bytes for every draw. A failed request throws `random_error.unavailable`. A failed system fill clears the destination. A failed shuffle may have already exchanged some elements. On Windows link `Bcrypt.lib`. For keys and other secrets use [`std.cryptography.random_number_generator`](cryptography/random.jvav).

## Extension functions

Importing a module makes both call forms available. For example, `value.coerce_in(0..255)` and `coerce_in(value, 0..255)` use the same implementation. The receiver is evaluated once. Its static type determines which extensions are available, without implicit widening.

```jvav
import std.math
import std.format
import std.text.ascii
import std.text

constexpr fun byte_hex(value: int): string = value.coerce_in(0..255).hexadecimal()
constexpr fun is_hex_letter(code: char8): bool = code.is_alpha() && code.is_hex_digit()
noalloc fun is_source(path: string_view): bool = path.ends_with(".jvav")
```

| Import | Receiver | Extensions |
| --- | --- | --- |
| `std.math` | Integers, `float` and `double` | `min`, `max`, `coerce_at_least`, `coerce_at_most`, `coerce_in`, `range_to`, `abs`, `pow`, `midpoint` |
| `std.math` | Signed and unsigned integers of any supported width | `range_until`, `gcd`, `lcm`, `isqrt`, `floor_div`, `ceil_div`, `floor_mod`, `is_even`, `is_odd`, `is_square` |
| `std.math` | `double` | `degrees`, `radians`, `lerp`, `is_nan`, `is_finite`, `is_infinite`, `is_normal`, `is_subnormal` and all hosted functions listed above |
| `std.math` | `int` | `sign`, `saturating_add`, `saturating_sub`, `saturating_mul` |
| `std.math` | `int64` | `fits_int`, `saturating_int` |
| `std.math.bit` | Unsigned integers | All bit operations listed above, with `byteswap` restricted to whole bytes |
| `std.math.random` | `uint32` | `xorshift32` returns the next state. Assign it back to advance the sequence. |
| `std.text.ascii` | `int`, `char8`, `char16`, `char32` | All ASCII operations listed above. `to_lower` and `to_upper` preserve the receiver type. |
| `std.text` | Strings and views in all three encodings | `starts_with`, `ends_with`, `find`, `contains`. The argument must use the same encoding. |
| `std.format` | `int`, `int64` | `format_int`, `binary`, `octal`, `decimal`, `hexadecimal` return strings. |
| `std.format` | Integers up to 64 bits wide | `bit_rate`, `byte_rate`, `byte_size`, `binary_size` return strings. |
| `std.format.integer` | `int`, `int64` | `bin`, `oct`, `dec`, `hex` return an `integer_format`. Call `formatted_size()` on it for the byte count. |
| `std.utility` | `cell<T>` | `slot.exchange(value)` replaces the shared value and returns the old one. |
| `std.io` | `stream` from `std.system` | `read_byte`, `write_byte`, `write_int`, `print`, `println`, `flush` use the same locking and error handling as the corresponding stream functions. |
| `std.io` | `tcp_socket` from `std.network.tcp` | [`print` and `println`](#blocking-tcp) send formatted bytes on a connected socket. |

## Template utilities

[`std.meta`](meta/meta.jvav) operates on packs of types and compile-time values. Import [`std.type_traits`](type_traits/type_traits.jvav) for type predicates such as `is_same` and `is_one_of`. Both namespaces can be imported together.

```jvav
import std.meta
import std.type_traits

fun is_empty<T>(value: T): bool {
    if constexpr (is_one_of<T, string, string_view>()) return value.empty()
    else return value == 0
}

constexpr val channel_count = value_product<2, 3, 4>()
constexpr val green = type_index<bool, int, bool, double>()
```

| Namespace | Query | Result |
| --- | --- | --- |
| `std.type_traits` | `is_same<T, U>()` | True for identical types. The partial specialization `is_same<T, T>` handles a match. |
| `std.type_traits` | `is_one_of<T, Types...>()` | Whether the types following `T` include `T`. |
| `std.meta` | `pack_size<Types...>()` | Number of types, counting duplicates. `pack_size()` returns zero. |
| `std.meta` | `type_count<T, Types...>()` | Number of exact matches after `T`. |
| `std.meta` | `type_index<T, Types...>()` | Zero-based index of the first match after `T`, or −1 when absent. The example above gives 1. |
| `std.meta` | `value_sum<Values...>()`, `value_product<Values...>()` | Wrapping `int` folds. With no arguments, `value_sum()` returns zero and `value_product()` returns one. |

**Type traits**

Type transformations in `std.type_traits` are aliases. Use the result wherever the corresponding type can appear. A `using` declaration can also name a type descriptor obtained directly from `typeof`. A call inside `typeof` selects an overload and uses its static result type without executing the function. The declaration may follow the alias. A return or initializer can supply the type even when its declaration uses the alias. For example, `using T = typeof(f())` and `fun f(): T = 42` give `T` the type `int`. A cycle of calls with no independent source of type information is ill-formed.

```jvav
import std.type_traits

distinct page_id = uintptr
using result = typeof(get_value())            // page_id
fun get_value(): page_id = page_id(1)
using word = typeof(page_id).underlying_type  // uintptr
using first<T> = typeof(T).element_type
using item = first<page_id[8]>                // page_id
using bits = make_unsigned<bitint(13)>        // ubitint(13)
using chosen = conditional<true, word, bool>   // uintptr
```

| Alias | Result |
| --- | --- |
| `underlying_type<T>` | Representation of a distinct type, or `int` for an ordinary enum. |
| `element_type<T>` | Element of an array, pointee of a pointer, or payload of an optional. Other inputs are ill-formed. |
| `add_pointer<T>`, `add_optional<T>` | `T*` or `T?`, subject to the usual type restrictions. |
| `remove_pointer<T>`, `remove_optional<T>` | Remove one matching layer. Other inputs pass through unchanged. |
| `make_signed<T>`, `make_unsigned<T>` | Signed or unsigned integer with the same bit width as the input integer or character. For a distinct integer type, first apply `underlying_type`. |
| `conditional<B, T, U>` | `T` when `B` is true, otherwise `U`. Both type arguments must be valid. |
| `common_type<T, U>` | Identical inputs preserve their type. For different inputs, the conditional expression on two unevaluated dereferences must be well-formed. |

Queries in `std.type_traits` are `consteval` functions. A type argument can be a type descriptor. For example, `is_same<field.type, int>()` works inside a `for constexpr` over fields, including fields of an imported record. Looking at a private field's type grants no access to its value.

```jvav
import std.type_traits

distinct port<T> = uint16
struct packet { var flag: uint8 var data: uint32 }

fun inspect() {
    constexpr val id = typeof(port<uint8>)
    constexpr val word = is_same<id.underlying_type, uint16>() // true
    constexpr val integer = is_integer<port<uint8>>()         // false
    constexpr val simple = is_trivially_copyable<packet>()    // true
    constexpr val gaps = has_padding<packet>()                // true
}
```

| Query with argument `T` | Meaning |
| --- | --- |
| `is_void`, `is_character`, `is_integer`, `is_floating_point`, `is_signed`, `is_unsigned` | Category of the declared type after resolving aliases. Characters are unsigned. Floating-point types are signed. |
| `is_pointer`, `is_function`, `is_array`, `is_fixed_array`, `is_optional` | A function signature is distinct from a data pointer. Both fixed and dynamic arrays satisfy `is_array`. |
| `is_scalar`, `is_distinct`, `is_enum`, `is_union`, `is_struct`, `is_class` | Scalars include booleans, numbers, characters, ordinary enums, distinct values, pointers and function types. Both ordinary and data enums satisfy `is_enum`. |
| `is_copy_constructible`, `is_move_constructible` | The operation exists and is not deleted, including through subobjects. The caller still needs access. |
| `is_trivially_copy_constructible`, `is_trivially_move_constructible`, `is_trivially_destructible` | The corresponding operation needs no special lifetime handling. |
| `is_trivially_copyable` | Copy construction and destruction are trivial and no stored field refers to another storage location. |
| `is_standard_layout` | A scalar, a fixed array of standard-layout elements, or a complete struct or union with standard-layout fields, no base, no virtual dispatch and no reference fields. |
| `has_padding` | At least one representation can leave bits unused, including gaps inside nested records and tail padding. |
| `has_unique_object_representations` | Equal stored values are guaranteed to have identical bits. The check is conservative and ignores overloaded equality. Floating-point values can have different representations of zero. |
| `is_trivially_relocatable` | Moving the representation to new storage and ending the old lifetime needs no user move or destruction. The old location must never be destroyed again. |
| `is_zero_initializable` | All-zero storage represents a valid initial value. A default constructor may choose a different value. |
| `is_bit_castable<From, To>` | Every valid `From` can be reinterpreted as `To` without a runtime check. The order is significant. |

An affirmative copy or layout query alone gives no guarantee about atomic access, byte order, pointer validity in another process or compatibility with a foreign ABI.

The variadic [`std.algorithm`](algorithm/algorithm.jvav) reductions are `constexpr` and preserve argument order.

- `min_of` and `max_of` keep the first value in a tie. `sum` and `product` fold from the left. Each takes at least one argument and returns the first argument's type. Use a wider first value when the result needs a wider type.
- `all` and `any` combine boolean arguments. `all()` is true and `any()` is false. Arguments are evaluated before the call, even when the first value determines the result.

[`std.utility`](utility/utility.jvav) provides two native storage types. A `pair<T, U>` holds two immutable fields by value, subject to the usual struct field restrictions. A `cell<T>` owns one mutable field shared by all references to that cell. Creating a cell requires allocation. `exchange` returns the previous value and provides no synchronization.

```jvav
import std.algorithm
import std.utility

fun bounds(a: int, b: int, c: int): pair<int, int> =
    make_pair(min_of(a, b, c), max_of(a, b, c))

val current = make_cell(10)
val alias = current
val previous = exchange(alias, 20)  // previous is 10 and current.value is 20
```

## Range algorithms

Use `is_sorted_until(items)` to locate the first element smaller than its predecessor. A result equal to the size means `is_sorted(items)` is true. On sorted input, `equal_range(items, value)` pairs the lower and upper bounds. Missing keys produce an empty range at the insertion point.

`sample(items, count, seed)` chooses up to `count` distinct positions from a vector and returns their values in source order. Equal values at different positions may both appear. Pass a mutable [random engine](#random-numbers) in place of the seed to sample any indexed range. To enumerate combinations, start with indices 0 through k − 1 and call `next_combination(indices, size)`. It restores the initial indices when it returns false.

Import `std.algorithm` for the [indexed algorithms](algorithm/ordering.jvav) and
[vector operations](algorithm/ranges.jvav). Mutating calls require writable storage.

```jvav
import std.algorithm
import std.collections
import std.collections.sequence

fun example(): int {
    val items = range(0, 8).map { it % 3 }.to_vector()
    sort(items)
    val ones = upper_bound(items, 1) - lower_bound(items, 1)
    discard unique(items)
    return ones as int
}
```

| Operation | Contract |
| --- | --- |
| `sort`, `partial_sort` | In-place ascending sort with a worst-case comparison count of O(n log n). Integer vectors use partitioning with a heap fallback. The partial form uses a bounded heap to sort the smallest `min(count, size)` elements into the prefix. Ties can change order. |
| `stable_sort`, `sort_by` | Stable ascending vector sort with linear scratch space. The key selector runs once per item. |
| `lower_bound`, `upper_bound`, `binary_search` | Require ascending input. Bounds give the positions before and after equivalent items. The search returns a boolean. |
| `reverse`, `rotate`, `shuffle` | Reverse in place, rotate left modulo size or shuffle in place. `shuffle(items, engine)` advances the engine. `shuffle(items, seed)` returns the updated xorshift32 state and requires a length that fits in uint32. |
| `choice(items, engine)`, `weighted_choice(items, weights, engine)` | Copy one value from a nonempty indexed range. Supply one finite nonnegative weight per position and at least one positive weight. Integer weights up to 64 bits use an exact `uint64` total that must fit. Floating weights are scaled by the largest weight before summation. Invalid inputs stop execution. |
| `next_permutation`, `prev_permutation` | Change the range to the adjacent lexicographic permutation. Return false on wraparound, including empty and singleton ranges. |
| `find`, `find_if`, `count_if` | Searches return the first matching index or the range length. The predicate forms take vectors. |
| `fill`, `copy`, `move`, `transform` | Fill an indexed range, append copies to another collection, transfer one vector into another or map a vector to a new vector. Use distinct source and destination objects. |
| `unique`, `remove_if`, `partition` | The first two shorten the vector and return the number removed. `unique` collapses adjacent runs. Partition places matches first and returns their count. |
| `merge`, `set_union`, `set_intersection`, `set_difference`, `set_symmetric_difference` | Merge two ascending vectors into a new vector. For a value occurring m and n times the result contains m+n, max(m,n), min(m,n), max(m−n,0) or abs(m−n) copies respectively. |

Use a vector, deque, writable span or fixed array for in-place indexed operations.
Ordering uses `collection_less`, including its lexicographic comparison for strings.
Keep the ordering consistent and avoid structural edits from callbacks.

## Freestanding use

`std.math`, `std.math.bit`, `std.text.ascii` and `std.math.random` use scalar operations and local state. They require no Jvav allocator or I/O provider. `std.concurrency.atomic` and the portable `std.intrinsic` fence lower to backend operations.

`std.format` uses strings and arrays. Mamba compiles their implementation from Jvav into the native object. See [freestanding programs](../../docs/llvm.md#freestanding-programs) for startup and storage options.

## Typed allocation

Import [`std.memory.allocator`](memory/allocator.jvav) to reserve uninitialized native storage. The argument counts elements. The allocator computes the byte count and alignment from `T`. Choose a nonempty element type with a writable native `T*`. For classes, strings and dynamic arrays, each element stores one owning reference.

```jvav
import std.memory.allocator

fun example(): int {
    val pool = allocator<int>()
    val p = pool.allocate(4)
    p[0] = 42
    val value = p[0]
    pool.deallocate(p, 4)
    return value
}
```

Allocation needs no `unsafe` block. Bind the result directly to a local `val` and keep its address private. For the bundled allocator the compiler checks direct indexing and dereferencing. A safe read requires a known element index initialized on every incoming path. Copies of the pointer do not carry this proof.

Use the same count for release. A constant or an unchanged count variable lets the compiler check the call even though `deallocate` is declared `unsafe`. Releasing through an untracked pointer requires an explicit `unsafe` block. A known count mismatch, duplicate release or access after release is an error.

The compiler infers receiver access for each specialization of `allocate`, `try_allocate` and `deallocate`. The default implementation is stateless, so `val pool` works. Generic containers should keep the allocator in a `var` field so a specialization can update its own state.

Use `construct_at` to initialize a slot and `destroy_at` to end its lifetime. Assignment to a live element releases its previous value. For a writable pointer `p` into manually managed storage, `unsafe move p[i]` transfers ownership out of a live element. The caller must ensure exclusive access and keep the source out of subsequent reads and destruction until it has been reinitialized. Never do this to an element that will be dropped automatically.

Initialize each element before reading it. Dropping the allocator leaves the storage live. Release each nonempty allocation exactly once with its original pointer and count, after all uses and any element cleanup. A container that reserves four slots and initializes one still passes four to `deallocate`.

Use `try_allocate` when the caller can recover from size overflow or storage exhaustion. It is `noexcept` and returns `null` in either case. Check for a non-null pointer before accessing or releasing the allocation. A failed request needs no cleanup.

```jvav
fun try_buffer(): bool {
    val pool = allocator<int>()
    val p = pool.try_allocate(4)
    if (p == null) return false
    p[0] = 42
    pool.deallocate(p, 4)
    return true
}
```

Both operations return `null` for zero elements. `deallocate(null, 0)` does nothing. Size overflow and allocation failure still stop execution for `allocate`. Misaligned storage from a provider stops execution for either operation. The default implementation uses the [Jvav memory pool](memory/resource.jvav). See [native allocation](../../docs/llvm.md#native-allocation) for the optional hook a replacement heap needs to support fallible requests.

Use `throwing_allocator<T>().allocate(n)` to propagate allocation errors through ordinary calls. It returns null for zero, throws `allocation_error.size_overflow` when the element count cannot be converted to bytes, and throws `allocation_error.out_of_memory` when `try_allocate` cannot obtain storage. Release the original pointer and count with `deallocate`.

The default desktop heap can retain one 64 KiB page per small size class and up to sixteen dedicated mappings with a combined limit of 2 MiB. Desktop linear allocators share a separate cache of up to four idle mappings of at most 64 KiB each. They can reuse a block of the same size across threads. Fixed storage bypasses the cache. Dedicated mappings can serve the same size or a slightly smaller request. On 64-bit desktop targets the native class pool can keep up to eight empty pages, at most 2 MiB in total. Import `std.memory.resource` and call `heap.trim()` to return idle pages to the provider. Serialize this call with other heap operations. Live allocations stay valid.

### Linear allocation

Import [`std.memory.allocator`](memory/linear.jvav). A `linear_allocator` adds blocks on demand without moving earlier allocations. A `fixed_linear_allocator(storage)` uses a caller-provided writable byte array or span. Keep the bytes alive and exclusively available until the allocator is destroyed. The limit includes alignment padding and cleanup records.

```jvav
var storage: byte[4096] = {}
var scratch = fixed_linear_allocator(storage)
var checkpoint = scratch.checkpoint()
val slots = scratch.allocate<int>(32)
checkpoint.commit()
```

`allocate<T>(count)` returns uninitialized storage and throws on overflow or exhaustion. `try_allocate<T>` returns null on failure. A zero count returns null. Use `create<T>(args...)` to construct one object and register it for destruction. The compiler exposes `typeof(T).is_trivially_destructible` so values needing no cleanup cost no extra record. A throwing constructor rolls back its reservation.

Close checkpoints in reverse order. Leaving scope without committing destroys the new objects in reverse construction order and invalidates their storage. An outer rollback also undoes inner commits. `reset()` destroys all objects and keeps the blocks. `release()` also returns owned blocks. Both reject active checkpoints. Destruction performs the same cleanup automatically.

## Vectors and iteration

Use `for (ref x in items)` to access each vector or span element by reference, or `for (mut ref x in items)` to update it in place. While the cursor holds vector storage, avoid structural changes. `for (move x in items)` consumes a vector one element at a time. Breaking or throwing leaves the unvisited suffix in the original vector. A queue, stack or priority queue consumes in pop order. A span can be partitioned with `split_at(index)` or traversed in nonoverlapping `chunks(count)`. Both refer to the original storage.


`insert(index, value)` accepts positions through the current size. `remove_at(index)` preserves order and returns the removed element. `swap_remove(index)` fills the gap with the last element in constant time. Both removals require an existing index.

Import [`std.collections`](collections/vector.jvav) for the generic `vector<T, A = default_allocator<T>>` class. An empty vector has zero capacity. Its first insertion allocates element storage. Copies of a vector refer to the same collection.

```jvav
import std.collections

fun example(): int {
    val numbers = vector<int>()
    numbers.push_back(1)
    numbers.push_back(2)
    numbers.push_back(4)

    val scale = 3
    val scaled = numbers.filter { it % 2 == 0 }.map { it * scale }

    var total = 0
    scaled.for_each { x -> total += x }
    return total
}
```

Creating `scaled` stores the predicate and transform. The call to `for_each` starts traversal. It receives 6 and 12 in order, so the function returns 18. Use `it` for the current value or name it before `->`. A `return` exits just that invocation. A final expression can also supply the result.

| Operation | Behavior |
| --- | --- |
| `map { expression }` | Returns a `transforming_sequence`. Each requested result runs the transform. |
| `filter { predicate }` | Returns a `filtering_sequence`. Each search stops at the next match. |
| `map_now { expression }` | Applies the transform immediately and returns a new vector of results. |
| `filter_now { predicate }` | Immediately collects matching elements into a new vector in input order. |
| `for_each { statements }` | Executes once per element now and returns void. An empty block is valid. |

Use `numbers.filter { it > 0 }.map { it * 2 }.to_vector()` to collect a whole chain in one traversal. For a single step, `map_now` and `filter_now` also let the block access local variables by reference, just like `for_each`. This is useful when a callback updates a local counter. Empty inputs skip the body. To stop early, use a terminal operation such as `first()` or `any { ... }` on the [lazy sequence](#lazy-sequences).

For manual traversal, `numbers.iterator()` returns a cursor that keeps the vector alive. Call `has_next()` before `next()`. The latter returns a value and advances the cursor. Reading past the end or using an invalidated cursor stops execution. Copies share a position. Call `iterator()` again to start a separate traversal.

### Making a collection iterable

With `std.collections` in scope, a collection can use the default methods of `concept interface iterable<T>` by providing `iterator()`. The compiler infers the cursor type from its result and the element type from the cursor's `next()`. Both methods and `has_next(): bool` must be instance methods. Each traversal should obtain an independent cursor.

```jvav
import std.collections
import std.memory.allocator

class samples {
    val values: vector<int>

    fun iterator(): vector_iterator<int, allocator<int>> = this.values.iterator()
    fun size(): usize = this.values.size()
}
```

A local `samples` value named `data` now supports `data.map { it * 2 }` and `for (item in data)`. Providing `size(): usize` also lets `map_now` reserve the output capacity in advance. Listing `class samples : iterable<int>, sized` explicitly requests conformance checking at the declaration. For generic collections the check runs on instantiation.

### Lazy sequences

`element_at(index)` stops at the requested zero-based position and returns null on exhaustion. `zip_with_next()` pairs adjacent elements, so a singleton produces no pairs. `running_fold(initial, combine)` yields the initial value before consuming input and then one accumulated result per element.

Start directly on any iterable with `std.collections` in scope. For example,
`numbers.take(2)` and `numbers.sorted_by { it.id }` both defer reading input.
The first transformation keeps a vector alive and records its version. For
other collections the first request of each traversal creates a fresh source
iterator. Keep [underlying storage](#views-of-contiguous-storage) alive until traversal ends.

Import [`std.collections.sequence`](collections/sequence.jvav) for the explicit
`as_sequence()` view or an integer range. `range(first, end)` excludes `end`
and is empty when `first >= end`.

```jvav
import std.collections.sequence

noalloc fun example(): int {
    val threshold = 2
    val factor = 3
    val values = range(0, 30).filter { it > threshold }.map { it * factor }.take(2)
    var total = 0
    for (value in values) total += value
    return total
}
```

The loop reads 0 through 4, transforms only 3 and 4, and returns 21. Given a
vector `v`, `v.map { it * 2 }` and `v.as_sequence().map { it * 2 }` store the
same transformation. Both forms also accept `map() { it * 2 }`, `map({ x -> x * 2 })`
and named functions. A new `map` after `to_vector()` starts another lazy traversal.

Each `iterator()` starts from the beginning. Range and vector cursors copy their
positions by value. A copy of a running cursor can share a class iterator, a window
buffer or a set of seen keys. Use separate `iterator()` calls for independent traversals.
A filter may search ahead during `has_next()`. Repeated
checks reuse the same match. A map calls its transform during `next()`. Once `take(n)`
has yielded `n` items it stops asking the source for more. Use a `for` loop to consume
the values directly. Traversing a sequence again repeats the work.

| Method | Evaluation |
| --- | --- |
| `drop`, `drop_while`, `take_while` | Skip a count or a matching prefix, or stop at the first failed predicate. The failing item is consumed by `take_while`. |
| `map_indexed`, `map_not_null` | Pass a zero-based `usize` before the item, or discard absent results from a transform returning an optional. |
| `zip`, `concat` | Zip two sequences into pairs up to the shorter length, probing the left first. Concatenation visits the second sequence after the first ends. |
| `flatten`, `flat_map` | Visit inner sequences or vectors in order. The latter transforms one outer item at a time. |
| `distinct`, `distinct_by` | Keep the first item per value or key, with a hash set per traversal. |
| `chunked(size)`, `windowed(size, step, partial)` | Return independent vectors. Chunks include a short final group. Windows default to step one and complete groups only. A zero size or step stops execution. |
| `sorted`, `sorted_by`, `reversed` | Buffer the full input on the first probe. Sorting is stable. A following `take(0)` avoids the work. |

Queries and aggregations consume the sequence immediately. `first`, `last`, `find`,
`single`, `reduce` and `average` return optional results. `single` also returns null
for multiple elements. `sum` starts at zero. `fold` takes an explicit seed.
`any`, `all`, `none` and `contains` stop as soon as the answer is known.
`count()` counts all items and `count { ... }` counts matches.
Use `if (table.try_get(key, val value)) { println(value) }` to look up a value and infer its type from the map. A missing key returns false and leaves any existing destination unchanged.

Use `groups.get_or_put(key) { vector<int>() }.push_back(value)` to collect values in a `map`, `hash_map` or `flat_map`. An existing key skips the factory. A missing key is inserted only after the factory returns successfully.

`group_by` keeps each group in input order. `associate_by` keeps the last item per key.
`partition` returns a pair of vectors, matches first. `join_to_string` joins text,
booleans or integers, using a comma and space by default.

```jvav
val first_six = range(0, 100).flat_map { range(0, it) }.take(6)
val total = first_six.fold(0) { acc, n -> acc + n }  // 4
val groups = first_six.group_by { it % 2 }
```

Use `to<C>()` to collect one traversal in a new container. Pass the template name
without its element type. The declaration `fun to<C<class>>(): C<T>` accepts a class
or struct template that can take one type argument. The sequence supplies its current
element type, including any change made by `map`.

```jvav
import std.collections
import std.collections.sequence

fun example(): int {
    val s = range(0, 6).map { it % 3 }
    val all = s.to<vector>()
    val unique = s.to<hash_set>()
    if (all.size() != 6 || unique.size() != 3) return 1
    return 0
}
```

`to<vector>()`, `to<list>()` and `to<deque>()` preserve order and duplicates.
`to<hash_set>()` discards duplicates and has unspecified iteration order.
`to_vector()` remains shorthand for `to<vector>()`. A custom destination must
support `C<T>()` with no arguments. The collector calls the first applicable
operation among `push_back(item)`, `insert(item)` and `push(item)`.

A sequence cursor can implement `view fun exact_remaining(): usize?` to help
`to_vector()` reserve space. Report the number of items left at the current
position, or `null` if the count is unknown. The query must leave the cursor
unchanged and must not probe the input or run callbacks. For example,
`range(0, 100).drop(10).take(20).map { it * 2 }` has 20 results before
traversal. A filter generally has to examine the input to know its count,
so collection proceeds incrementally.

Vector elements are read by value. An element replacement is visible until the item is
read or buffered. Structural edits invalidate the sequence and its cursors. The next
access to the underlying vector stops execution. Reading past a cursor's end also stops
execution.

Each lambda with a statically known capture layout has its own type. Passing one
directly to `map` or `filter` stores its captures inside the cursor. The compiler can
check the body for `noalloc` even when it captures several values. Captures are copied
at creation. Parameters bound to argument storage and class handles cannot be captured.

Use an inferred return type for a function that returns a concrete sequence. Its
cursor type includes the anonymous lambda type. A callback already converted to a
function signature such as `(int) -> int` can represent different bodies at run time.
Sequences store these callbacks in `unary_function`, whose erased storage may allocate
for large captures. Collecting results with `to_vector()` also allocates.

The same signature constraint is available to user-defined generics. Here `F` keeps
the callback's concrete type and the constraint supplies the type of `it`.

```jvav
fun apply<F: (int) -> int>(value: int, f: F): int = f(value)
noalloc fun add(n: int): int = apply(2) { it + n }
```

For named callable structs with `operator ()`, use `filter_by` and `map_by`.

```jvav
import std.collections.sequence

struct Above(val minimum: int) {
    operator ()(item: int): bool = item > this.minimum
}
struct Scale(val factor: int) {
    operator ()(item: int): int = item * this.factor
}
noalloc fun sum(low: int, factor: int): int {
    val values = range(1, 7).filter_by(Above(low)).map_by<int, Scale>(Scale(factor)).take(2)
    var total = 0
    for (value in values) total += value
    return total
}
```

### Other collections

All these types are in `std.collections`. They support `size()`, `empty()`, `clear()`, `for` loops and the same traversal methods as vectors. Empty pops and out-of-range element access stop execution. Insertion and removal invalidate iterators.

| Type | Operations and iteration order |
| --- | --- |
| [`hash_map<K, V>`, `hash_set<T>`](collections/maps.jvav) | Expected constant-time lookup with stable equality and matching hash codes. Iteration order is unspecified. |
| [`map<K, V>`, `set<T>`](collections/tree.jvav) | Red-black tree with subtree sizes. Lookup, insertion, removal and rank use a logarithmic number of tree steps. Growing the backing vector can also move every node. |
| [`flat_map<K, V>`, `flat_set<T>`](collections/maps.jvav) | Sorted array. Binary search takes logarithmic comparisons and rank-based access takes constant time. Insertions and removals can shift a linear number of entries. |
| [`deque<T>`](collections/queues.jvav) | Circular buffer indexed from the front. Use `push_front`, `push_back`, `pop_front` and `pop_back` for amortized constant-time changes at either end. |
| [`queue<T>`, `stack<T>`](collections/queues.jvav) | Use `push` and `pop`. The queue uses a deque and visits the oldest item first. The stack uses a vector and visits the newest first. |
| [`priority_queue<T>`](collections/queues.jvav) | A binary max-heap. `top` and `pop` select the greatest item under `<`. Iteration follows heap storage order. |
| [`list<T>`](collections/list.jvav) | Doubly linked sequence with indexed `insert` and `remove_at`. Finding a position walks from the nearer end. Other insertions and removals preserve the addresses of surviving nodes. |
| [`bit_set(length)`](collections/bit_set.jvav) | Fixed length, initially all clear. Index, `set`, `reset` or `flip` individual bits. `count()` counts set bits. `clear()` preserves length. |

Maps iterate over key/value pairs. `put(key, value)` returns true for a new key and false on replacement. `m[key] = value` also inserts or replaces. Use `get(key)` for an optional result since reading a missing key with `[]` stops execution. Set insertion returns false for a duplicate. Maps and sets support `contains`, `remove` and `reserve`.

The tree and flat collections visit keys in ascending order. `lower_bound(key)` returns the number of keys strictly below the argument, including when the key is absent. `entry_at(i)` on maps and `at(i)` on sets use zero-based sorted positions. Keep the ordering stable while keys are stored. Ordered collections and priority queues compare owning strings lexicographically by code unit and use `<` for other types. Declare comparison operators on the key type so the collection templates can find them across namespaces. A `view` parameter lets an operator compare keys without copying them.

```jvav
struct Key(val id: int) {
    operator <(view a: Key, view b: Key): bool = a.id < b.id
    operator ==(view a: Key, view b: Key): bool = a.id == b.id
    fun hash_code(): usize = default
}
```

### Collection allocators and moves

Pass a pool to the constructor and specify its type after the element types. The [allocation contract](#vector-storage) applies to each pool. The allocation unit depends on the container.

| Container | Type stored by its allocator |
| --- | --- |
| `vector<T>`, `deque<T>`, `queue<T>`, `stack<T>`, `priority_queue<T>` | `T` |
| `list<T>` | `list_node<T>`, one per allocation |
| `map<K, V>`, `set<T>` | `tree_node<K, V>` or `tree_node<T, bool>` |
| `flat_map<K, V>`, `flat_set<T>` | `map_entry<K, V>` or `map_entry<T, bool>` |
| `hash_map<K, V>`, `hash_set<T>` | Same entries as the flat collections, plus a separate `usize` bucket allocator |
| `basic_bit_set<A>(length, pool)` | `uint32`. The default alias remains `bit_set`. |

For example, `list<int, Pool>(pool)` expects storage for `list_node<int>`. Pass both allocators to `hash_map<K, V, Entries, Buckets>(entries, buckets)` or omit the bucket pool to default-construct it.

Use `move` on named inputs to transfer ownership, as in `pending.push(move job)` or `table.put(move key, move value)`. A replacement keeps the original key. Pops and `list.remove_at` transfer the removed element to the caller. Operations that return a copy, including iteration and lookup by value, require copyable results.

### Vector storage

The [class definition](collections/vector.jvav) owns a pointer `data: T*` to contiguous storage for `reserved` elements. Only the first `length` elements are live. A struct is stored inline. A class element stores a reference to its object.

- `size()`, `capacity()` and `empty()` report the number of live elements, the number of reserved slots and whether the vector is empty.
- `reserve(n)` ensures space for at least `n` elements. `push_back(value)` grows the buffer as needed. `pop_back()` removes and returns the last element. `clear()` keeps the reserved space.
- `v[i]` and `v[i] = value` use zero-based indices. An invalid index or popping an empty vector stops execution. Stop using a `ref` to an element before growth, structural edits or replacement through an alias.

Use `items.push_back(defer make_item(x()))` to evaluate `x()` before growth and construct the result in the reserved slot. A named deferred value can be used again. Repeated calls share its cached result or exception. Taking a cached result by value requires a copyable element. If growth fails before demand, the factory stays pending. If construction throws, the size stays unchanged and any completed growth remains in effect. With `items.push_back(make_item(x()))` the whole call runs before entry.

An existing struct follows the usual copy or move rules. Inserting a class reference keeps the same object alive. Reading a reference keeps it valid even if the vector later replaces or removes that element. Non-owning string views cannot be stored.

### Container allocation failures

For native builds, `default_allocator<T>` selects `allocator<T>` by default and `throwing_allocator<T>` when the product sets `allocation_failure = propagate_allocation_failure`. [Configure the product](../../docs/kdj.md) once to keep calls such as `items.push_back(42)` unchanged. The compiler infers the exception set for each specialization.

The same setting governs storage for string builders, encoders, byte buffers and sorting scratch space. A failed `string_buffer.reserve` preserves the previous contents and snapshots. An integer `stable_sort` reserves its scratch space before changing the input. With propagation enabled, callers can catch `allocation_error.out_of_memory` and retry either operation. A request whose byte count cannot be represented raises `allocation_error.size_overflow`.

Choose `vector<int, throwing_allocator<int>>` to always propagate element storage failures or `vector<int, allocator<int>>` to always terminate on those failures. Constructing the vector object itself follows the product's [native allocation policy](../../docs/llvm.md#native-allocation).

```jvav
import std.collections
import std.memory.allocator

fun collect(): bool {
    val items = vector<int, throwing_allocator<int>>()
    try {
        items.reserve(1024)
        items.push_back(42)
    } catch (allocation_error.out_of_memory) {
        return false
    }
    return true
}
```

A failed storage request leaves existing elements, order and iterator positions intact. You can free other resources and retry. An argument already passed by `move` stays consumed. These guarantees apply to individual container operations. They do not undo earlier successful calls, external side effects or the initial allocation of a container class. Container capacity overflow with `throwing_allocator` raises `allocation_error.size_overflow`.

Use the allocation unit of each container. For example, `list<int, throwing_allocator<list_node<int>>>` allocates nodes. In `hash_map<int, int, throwing_allocator<map_entry<int, int>>>`, both entries and buckets use the throwing policy. A separate bucket allocator may be passed explicitly. A rehash builds a temporary index and releases it on failure. A priority queue performs comparisons before rearranging elements.

To supply a stateful allocator, pass its value to `vector<T, A>(pool)`. The struct `A` must implement `allocate(count: usize): T*` and a nonthrowing `deallocate(address: T*, count: usize)`. Existing allocators for managed references can also use `void**` for both addresses. The allocator only manages raw storage. Keep any backing resources alive until the last reference to the vector is released. The vector owns its allocator. It accepts a copy, a temporary or an explicit transfer such as `vector<T, A>(move pool)`. The allocator cannot contain non-owning reference fields. The same instance allocates new buffers and releases old ones with the original capacity. Its destructor runs after the last buffer is released. A custom allocator must return fresh, writable, suitably aligned storage for a positive count, throw or stop execution. Returning null for a positive count violates the container contract.

## Strings and views

The native LLVM backend provides these types directly. They work in freestanding programs. No system stream, C library or Unicode database is needed.

| Owning type | Read-only view | Code unit | Literal |
| --- | --- | --- | --- |
| `string`, `string8` | `string_view`, `string8_view` | `char8` | `"中"`, `u8"中"` |
| `string16` | `string16_view` | `char16` | `u"中"` |
| `string32` | `string32_view` | `char32` | `U"中"` |

```jvav
import std.text

noalloc fun filename(path: string_view): string_view {
    if (starts_with(path, "src/")) return path.slice(4, path.size())
    return path
}
```

An owning string is immutable. A same-encoding string converts implicitly to a view. You can also write `string_view(s)` or `s.code_units()`. Both share the entire string. A view consists of a data pointer and a byte count. Copies and slices share the same storage without reference-count operations. Use `string(part)` to copy a UTF-8 view into an independent string before the source goes away. The wide types have the corresponding constructors. Calling a constructor without arguments produces an empty value.

### View lifetimes

- A literal has static storage. A view into a dynamic string can be used while its source remains alive and unchanged. Reassigning the source invalidates existing views. Rebind a view before using it again.
- A function can return a slice of a view parameter. The result remains valid only while the corresponding argument's storage remains valid. A local owning string and a by-value owning parameter are released on exit, so their dynamic storage cannot back a returned view.
- A temporary can back a call argument until the full expression ends. To keep a view of a concatenation, give the owning result a name first.
- `string_view(buffer)` accepts an immutable fixed array of matching code units and includes every element, even a trailing zero. A local array cannot back a returned view.
- `string_view(pointer, count)` requires `unsafe`. Supply a readable range of `count` code units that stays live and unchanged during all uses. A null pointer is valid only for zero units. The view cannot escape the enclosing block. The same rules apply to wide views. Constructing a view from an array or pointer validates the encoding once and stops execution on invalid input.

### Operations

- With `std.memory` available, `text.as_bytes()` returns a read-only `span<view byte>` of length `text.byte_size()`. The span uses the same storage and lifetime as the text. UTF-16 and UTF-32 expose their native byte order. No transcoding or terminator is added.
- `size()` returns a `usize` code-unit count. `byte_size()` returns the encoded byte count and `empty()` tests for zero length. All three take constant time. For example, `u"😀".size()` is 2 and `u"😀".byte_size()` is 4.
- `s[i]` reads one code unit. Use a `usize` index and establish its range, for example with `i < s.size()` in a loop. An index may point inside a multibyte character. A write through a subscript is invalid.
- `s.slice(first, end)` returns a view of the half-open interval `[first, end)` in code units. Both endpoints must be Unicode scalar boundaries and `first <= end`. Invalid constant slices are diagnosed. An invalid dynamic slice stops execution. For untrusted offsets, check the ordering and call `s.is_boundary(index)` on both endpoints first. It returns false out of range and true at the end.
- `==` and `!=` compare exact code units, including embedded zeros. There is no normalization or implicit transcoding. `+` concatenates two same-encoding strings or views and returns an owning string.
- Import [`std.text`](text/view.jvav) for `starts_with`, `ends_with`, `find` and `contains`. They accept strings and views of the same encoding. `find` returns the first matching code-unit offset, or the input size on failure. An empty pattern matches at zero, including on empty input.

Literals and folded text use static storage. Viewing, slicing, indexing, comparing and searching do not allocate at run time. Dynamic concatenation and converting a view to an owning string can allocate. The freestanding allocator uses its fixed arena for these operations. For programs that never allocate, [set the arena size to zero](../../docs/llvm.md#freestanding-programs). In this mode, a dynamic allocation request stops execution. As with arrays, the native reference counts assume single-threaded use. Managed targets keep their existing UTF-8 source literals and ordinary `string` operations. Wide strings, views and code-unit access currently require LLVM.

### Text transformations and binary encodings

In [`std.text`](text/operations.jvav), `trim_view` returns a view of the input and `trim` copies the result. Both remove ASCII whitespace. `split` keeps empty fields, including the last one. `replace` visits non-overlapping matches from left to right. Both reject an empty separator or search pattern with `text_error.empty_separator`. `join` and `repeat` return owned strings. `index_of` uses the same miss convention as `find`.

```jvav
import std.text
import std.text.encoding

fun encode_fields(line: string_view): string {
    val fields = split(trim_view(line), ",")
    return base64url.encode(join(fields, "|"))
}
```

Use `std.text.ascii` for `is_ascii(text)` and case comparison with `equals_ignore_case`. Non-ASCII bytes compare exactly. In `std.text.utf8`, `code_point_at(text, offset)` takes a byte offset and returns null at the end or inside a scalar. `code_points(text)` retains a snapshot for repeated traversal. `code_point_count` counts combining marks separately. `encode_scalar(dst, value)` returns zero and preserves the destination if the scalar is invalid or space is insufficient.

Import [`std.text.unicode`](text/unicode/unicode.jvav) to normalize UTF-8 or traverse extended grapheme clusters. `normalize(text)` defaults to NFC. Pass `normalization_form.nfd`, `nfkc` or `nfkd` for other forms. Compatibility forms can change distinctions such as full-width versus ordinary letters. `graphemes(text)` takes a snapshot and yields an owned string for each cluster. A combining sequence or a joined emoji can form one cluster even when it contains several scalars. Cluster count does not determine terminal column width.

```jvav
val composed = normalize("é")
for (cluster in graphemes("é👩🏽‍💻")) println(cluster)
```

The [Unicode 17.0 data](text/unicode/LICENSE) is included in the module. The application does not link ICU. To regenerate the tables, run `python3 tools/unicode/generate.py /path/to/libicuuc` with an ICU 78 shared library that exports versioned symbols.

Use `byte[]` for owned binary data. `byte[](length)` creates a zero-filled array, including when `length` is zero. Assignments share the array. A `val` keeps the binding fixed and still permits element writes. A `view byte[]` parameter or a `constexpr val` restricts access to reads.

Import [`std.memory.buffer`](memory/buffer.jvav) for `data.bytes` (read-only), `data.writable`, `data.size()` (the full `usize` length), `data.put(offset, source)` and `copy_of(span)` (an independent array). Keep an owner alive while using a span. The `length` property and direct subscripts use `int`. Use a span for larger native buffers.

```jvav
import std.memory.buffer
import std.cryptography

fun digest(): string {
    val data: byte[] = "hello".to_utf8()
    if (data.length > 0) data[0] = 72
    return sha256.hash_data(data).to_hex()
}
```

Import `std.text.encoding` for `encode_utf8(text)` and `decode_utf8(data)`. The former copies the UTF-8 bytes into a new `byte[]`. Both `decode_utf8(data)` and `data.as_string()` preserve embedded zeros and reject malformed UTF-8 with `encoding_error.invalid_unicode`. For binary data, pass the array directly between APIs, for example `file.write_bytes(destination, compress(file.read_bytes(source)))`.

[`std.text.encoding`](text/encoding.jvav) provides [RFC 4648](https://www.rfc-editor.org/rfc/rfc4648.html) encodings through `hex_encoding`, `base64` and `base64url`. Each has `encode` and `decode`. Standard Base64 requires canonical padding. The URL form omits padding. Both reject whitespace and nonzero unused bits. Use `decode_utf8(bytes)` for untrusted data. Invalid input raises `encoding_error.invalid_unicode`. UTF-16 and UTF-32 conversions default to little endian. Set `big_endian: true` for big endian. A byte order mark is ordinary content.

[`std.utility.uuid`](utility/uuid.jvav) reads the hyphenated 8-4-4-4-12 form with `uuid.parse(text)` and writes lowercase digits with `to_string()`. On hosted targets, `uuid_v4()` uses system randomness for a [version 4 UUID](https://www.rfc-editor.org/rfc/rfc9562.html#section-5.4) and throws `uuid_error.random_failed` on failure.

## Views of contiguous storage

Import `std.memory` for [`span<T>`](memory/span.jvav). A span stores a pointer and an element count. Copying it shares the same storage. It never allocates or frees the elements. Keep the source alive throughout every use, including uses of copies and subspans.

Use `byte` for binary data. It is an unsigned 8-bit integer with values from 0 through 255. Overloads and templates distinguish it from `uint8` and the UTF-8 code unit `char8`. A `span<byte>` permits writes. A `span<view byte>` only permits reads. Both can refer to existing `uint8` storage without copying it, and the reverse conversion works with the same access rules. A read-only span always stays read-only.

```jvav
import std.memory

fun update(): int {
    var numbers: int[4] = { 10, 20, 30, 40 }
    val all = span<int>(numbers)
    val middle = all.subspan(1, 2)
    middle[0] = 21
    val input = span<view int>(numbers)
    return input[1]
}
```

- `span<int>` and `span<mut int>` both allow element writes. `span<view int>` accepts read-only or writable storage and permits only reads. An outer `view` on a parameter such as `s: view span<int>` protects the descriptor and leaves its element permissions unchanged.
- `span<T>(array)` covers a fixed array or a dynamic array of built-in numeric or boolean elements. `span<T>(pointer, count)` covers `count` elements starting at the pointer. The range must be readable and, for mutable elements, writable. A null pointer is valid only for an empty span. The compiler requires proof of the extent or an explicit `unsafe` context where the caller guarantees it.
- `size()` returns the element count, `size_bytes()` returns the byte count and `empty()` tests for zero elements. The fields `data` and `length` expose the starting pointer and element count.
- `s[i]` uses a zero-based `usize` index. `s.subspan(offset, count)` keeps the same element permissions and selects `count` elements starting at `offset`. An empty subspan may start at the end. Out-of-range accesses diagnosed during translation are rejected. Dynamic bounds failures trap.

## Cryptography

Import [`std.cryptography`](cryptography/README.md) for native applications. Pass UTF-8 text or bytes directly. Hashes and HMAC also accept [plain values](cryptography/README.md#hashing-and-key-derivation) such as `sha3_512.hash_data(114514)`. These use native byte order and omit record padding. Digests, signatures, public keys and ciphertext use `byte[]`. Use `secret_bytes` for keys, seeds, shared secrets and authenticated plaintext. The last owner wipes the secret allocation. For caller-supplied buffers, import the specific [primitive module](cryptography/primitives/README.md) you need, such as `std.cryptography.primitives.sha2`.

```jvav
import std.cryptography

fun hash_text(text: string): string = sha256.hash_data(text).to_hex()

fun round_trip(text: string): string {
    val cipher = try aes_gcm.create()
    val packet = try cipher.encrypt(text)
    val plaintext = try cipher.decrypt(packet)
    return try plaintext.to_utf8()
}
```

The example creates a fresh AES-256 key for a single round trip. Keep the key separately to decrypt later. To encrypt for a recipient using only their public key, see [`hybrid_encryption`](cryptography/README.md#public-key-encryption). See [application examples and error handling](cryptography/README.md) for hashing, HMAC, key derivation, authenticated encryption, signatures and key agreement.

- For files and large inputs, see [streams](cryptography/STREAMS.md). For password verifiers and password-based encryption, see [Argon2id](cryptography/passwords.md).
- To load and save keys, see [DER and PEM](cryptography/KEY_FORMATS.md), [JWK](cryptography/jwk.md), [PKCS #12](cryptography/KEYSTORE.md) and [platform storage](cryptography/system_store/README.md).
- For certificates and signing requests, see [X.509](cryptography/x509/README.md).

## Cryptographic primitives

Import [`std.cryptography.primitives`](cryptography/primitives/primitives.jvav) on native targets. Import `std.memory` as well to construct byte spans. Treat lengths and storage addresses as public. The caller supplies live, readable inputs and writable destinations.

| Operation | Contract |
| --- | --- |
| `constant_time_select<T>(condition, when_true, when_false)` | Evaluates both candidates and selects the first for true. Both have the same signed or unsigned 8, 16, 32 or 64-bit integer type. |
| `constant_time_swap<T>(condition, left, right)` | Requires two disjoint writable locations of the same integer type. Writes both locations, exchanging the values for true. |
| `constant_time_equal(left, right)` | Takes two `span<view byte>` values. Unequal lengths return false immediately. Equal lengths read both spans in full. Two empty spans compare equal. |
| `secure_zero(data)` | Writes zero to every byte in a `span<byte>` using volatile stores. Copies in registers, spills, other buffers and saved state may survive. |

Selection and exchange use ordinary Jvav integer operations. The explicit cast `(T)condition` converts a Boolean to zero or one. Negating that value produces an all-zero or all-one mask for the supported widths. The `constant_time` modifier checks the implementation and can also check a caller that combines comparison and selection.

```jvav
import std.cryptography.primitives

constant_time fun smaller(a: uint64, b: uint64): uint64 =
    constant_time_select(a < b, a, b)
```

Checked functions can call one another without recursion. A specialization can select a struct field by field by calling the integer template for each field. The primary template still requires an integer type. Both alternatives of a simple scalar return choice must already be available as names or literals.

A fixed loop can read a byte span at a public index. For example, the following function reads the first 32 bytes. The caller supplies at least 32 readable bytes. A shorter span triggers the usual bounds failure.

```jvav
import std.memory

constant_time fun first_32_are_zero(data: span<view byte>): bool {
    var bits: byte = 0
    for (var i: usize = 0; i < 32; i += 1) {
        bits |= data[i]
    }
    return bits == 0
}
```

Use constant bounds and advance a local counter by one in either direction. The counter cannot be modified or passed by reference or view in the loop body. Indices and shift counts can use constants, these counters and local integers derived from them. For example, inside the loop above, `val offset = i + 1` is public. Reading `data[i]` produces a secret byte even though `i` is public.

The compiler traces local values through initializers, assignments and compound assignments. It considers every write in the function, including writes in later loop iterations. A local used as an index or shift count must stay public throughout the function. Use a separate local if an earlier value was secret or a call received access to its storage. Runtime scalar parameters and call results are treated as secret. Span addresses and lengths are public.

Integer division and remainder, including `/=` and `%=`, require proof that the divisor is nonzero. A constant divisor such as `7` needs no precondition. A runtime divisor can remain secret. The caller must establish the precondition before calling this function.

```jvav
constant_time fun quotient(a: int, d: int): int
    requires d != 0
{
    return a / d
}
```

The compiler rejects short-circuit evaluation, secret indices and shift counts, unrestricted branches, pointer operations and calls to unchecked functions outside the bundled primitives. Code that computes arguments before entering the function or branches on its result needs separate review.

This restriction targets data-dependent control flow and memory access. Actual timing also depends on the generated instructions, processor and execution environment. Review the final machine code and target timing guarantees before relying on these operations for secrets.

### AES and hash functions

Use these native modules with `std.memory`. Destinations are writable `span<byte>` values and inputs are `span<view byte>` values. Sizes below are in bytes.

| Import | Operations | Contract |
| --- | --- | --- |
| [`std.cryptography.primitives.aes`](cryptography/primitives/aes.jvav) | `aes_encrypt_block(dst, key, src)`, `aes_decrypt_block(dst, key, src)` | [FIPS 197](https://csrc.nist.gov/pubs/fips/197/final) single-block operations. Supply exactly 16 input bytes, at least 16 output bytes and a 16, 24 or 32-byte key. Invalid sizes return `false` without writing. For authenticated records use [`std.cryptography.primitives.aes_gcm`](cryptography/primitives/aes_gcm.jvav) or [`std.cryptography.primitives.aes_ccm`](cryptography/primitives/aes_ccm.jvav) according to the negotiated suite. |
| [`std.cryptography.primitives.sha2`](cryptography/primitives/sha2.jvav) | `sha224`, `sha256`, `sha384`, `sha512`, `sha512_224`, `sha512_256` | [FIPS 180-4](https://csrc.nist.gov/pubs/fips/180-4/upd1/final) digests of 28, 32, 48, 64, 28 and 32 bytes respectively. `sha512_prefixed(dst, prefix, data)` hashes the concatenation of the two inputs. |
| [`std.cryptography.primitives.sha3`](cryptography/primitives/sha3.jvav) | `sha3_224`, `sha3_256`, `sha3_384`, `sha3_512`, `shake128`, `shake256` | [FIPS 202](https://csrc.nist.gov/pubs/fips/202/final) digests of 28, 32, 48 and 64 bytes. Both SHAKE functions fill the entire destination. |

Call a hash function with `(dst, data)` for a single message. A fixed-size digest writes only the indicated prefix of `dst` and traps if it is too short. For incremental SHA-2, start with the corresponding `*_init()` function, call `update(data)` for each fragment and use `digest(dst)` to take a snapshot. SHA-224 and SHA-256 require fewer than 2^61 input bytes. The SHA-512 family requires fewer than 2^125.

### HTTPS cryptography

See the [cryptographic primitives](cryptography/primitives/README.md) for key sizes, wire formats and tests. The [TLS 1.3 protocol modules](network/tls/README.md) implement a certificate-authenticated, one-round-trip profile with hybrid key exchange and all five cipher suites in [RFC 9846 Appendix B.4](https://www.rfc-editor.org/rfc/rfc9846.html#appendix-B.4). At the primitive level the caller provides transport, trust anchors, the reference identity and verification time. Hosted applications can use [`std.network`](network/README.md) to manage these steps. These implementations are experimental.

| Import | Operations |
| --- | --- |
| `std.cryptography.primitives.random`, `std.cryptography.primitives.keygen` | OS random bytes and ephemeral X25519, P-256, P-384 and P-521 key pairs on hosted targets |
| `std.cryptography.primitives.hmac`, `std.cryptography.primitives.hkdf`, `std.cryptography.primitives.tls13` | HMAC, HKDF, staged secret derivation, Finished and record nonces |
| `std.cryptography.primitives.aes_gcm`, `std.cryptography.primitives.aes_ccm`, `std.cryptography.primitives.chacha20_poly1305` | Authenticated encryption and decryption with suite-specific tags |
| `std.cryptography.primitives.nist`, `std.cryptography.primitives.rsa` | ECDH, ECDSA verification, RSA-PSS and PKCS#1 v1.5 verification |
| `std.cryptography.primitives.hybrid` | TLS 1.3 hybrid ECDHE and ML-KEM key shares |
| `std.cryptography.primitives.mldsa` | ML-DSA-44, -65 and -87 key generation, signing and verification |
| `std.cryptography.primitives.der`, `std.cryptography.primitives.x509` | DER parsing, server certificate paths, DNS and IP identity checks, public key signature verification |
| `std.network.tls` | TLS 1.3 handshake messages, transcript, traffic keys, protected records, alerts and KeyUpdate |

### Ed25519

Import [`std.cryptography.primitives.ed25519`](cryptography/primitives/ed25519.jvav) for pure [Ed25519](https://www.rfc-editor.org/rfc/rfc8032.html#section-5.1). Use a 32-byte seed from a cryptographically secure random source and keep it private. The signing input is the original message. The context and prehash variants are unsupported.

- `ed25519_public_key(dst, seed)` writes 32 bytes. `ed25519_sign(signature, seed, message)` writes 64. Both return `false` without writing on a wrong seed size or short destination.
- `ed25519_verify(signature, pk, message)` returns a boolean. It requires a canonical 64-byte signature with `S < L` and a canonical 32-byte public key in the prime-order subgroup, excluding the identity.

### ML-KEM

Import [`std.cryptography.primitives.mlkem`](cryptography/primitives/mlkem.jvav) for [FIPS 203](https://csrc.nist.gov/pubs/fips/203/final). Use disjoint buffers of the exact sizes shown. Obtain fresh independent random bytes for each key generation and encapsulation from a cryptographically secure source. Keep the seed, coins, decapsulation key and shared secret private. The caller supplies randomness because `std.math.random.xorshift32` is unsuitable for cryptography.

| Parameter set | Encapsulation key `ek` | Decapsulation key `dk` | Ciphertext `ct` | Shared secret |
| --- | ---: | ---: | ---: | ---: |
| ML-KEM-512 | 800 | 1632 | 768 | 32 |
| ML-KEM-768 | 1184 | 2400 | 1088 | 32 |
| ML-KEM-1024 | 1568 | 3168 | 1568 | 32 |

- `mlkem_keygen(ek, dk, seed)` writes both keys from a 64-byte seed containing `d` followed by `z`.
- `mlkem_encapsulate(ct, secret, ek, coins)` checks the encoded public coefficients and writes both outputs using 32 random bytes as `coins`.
- `mlkem_decapsulate(secret, dk, ct)` checks the embedded key hash. For a ciphertext of the expected length it selects the recovered secret or the implicit rejection value internally. A successful return gives no indication of ciphertext validity.

Size and key check failures return `false` before writing. Callers must check the return value.

The cryptographic implementations are experimental. Only functions marked `constant_time` pass through that checker. No end-to-end timing or memory erasure guarantee is provided. See [native vector tests](cryptography/primitives/README.md#native-vector-tests) for the primitive and application suites.

### X25519

Import [`std.cryptography.primitives.x25519`](cryptography/primitives/x25519.jvav) for [RFC 7748 X25519](https://www.rfc-editor.org/rfc/rfc7748.html#section-5). Import `std.memory` to construct spans. All three functions take a writable `span<byte>` destination followed by read-only `span<view byte>` inputs. Each uses the first 32 bytes of each span. A short span traps and a short destination may have been partially written.

| Operation | Contract |
| --- | --- |
| `x25519_public_key(dst, private_key)` | Derive a public key using the base point with u-coordinate 9. |
| `x25519_shared_secret(dst, private_key, peer_public_key)` | Write the shared secret and check all 32 output bytes. A `false` result means those bytes are all zero. Abort the exchange in that case. The result is marked `nodiscard`. |
| `x25519(dst, scalar, u)` | Compute raw scalar multiplication. This operation permits an all-zero output. |

Supply 32 private key bytes from a cryptographically secure random source. The library clamps the scalar as it reads the bits. It ignores the high bit of the little-endian input coordinate, accepts noncanonical coordinates and writes the canonical result. After successful agreement, use the shared secret and both public keys in the protocol's key derivation step as described in [RFC 7748 §6.1](https://www.rfc-editor.org/rfc/rfc7748.html#section-6.1).

### Field arithmetic for X25519

Import [`std.cryptography.primitives.field25519`](cryptography/primitives/field25519.jvav) for arithmetic modulo `2^255 - 19`. The `field_element` constructor takes five `uint64` limbs, least significant first. Limb `i` has weight `2^(51*i)`. The constructor stores its arguments unchanged. Arithmetic accepts the full range of each limb and returns a canonical value below the modulus.

| Operation | Contract |
| --- | --- |
| `zero()`, `one()` | Return the additive and multiplicative identities. |
| `reduce(x)` | Carry and reduce a manually constructed value. |
| `add(a, b)`, `sub(a, b)`, `mul(a, b)`, `square(x)` | Return the sum, difference, product or square in the field. |
| `invert(x)` | Return the multiplicative inverse of a nonzero value. Zero maps to zero. |
| `from_bytes(src)` | Read the first 32 bytes of a `span<view byte>` as a little-endian X25519 u-coordinate. Ignore bit 255 and reduce noncanonical inputs as specified in [RFC 7748 §5](https://www.rfc-editor.org/rfc/rfc7748.html#section-5). |
| `to_bytes(dst, x)` | Write the canonical little-endian representation to the first 32 bytes of a `span<byte>`. Bit 255 is clear. |

Both span operations require at least 32 bytes. A short span traps and a short destination may have been partially written. Longer spans keep their remaining bytes unchanged. Scalar decoding and key agreement are separate operations.

Import `std.cryptography.primitives` alongside the field module for the [`field_element` specializations](cryptography/primitives/field25519.extension.jvav) of `constant_time_select` and `constant_time_swap`. Both preserve the exact five limbs, including a noncanonical representation. The two writable arguments to the swap must be disjoint.

## Atomic operations

[`std.concurrency.atomic`](concurrency/cell.jvav) stores an `atomic<T>` in place. Use `var` to modify it. Initialize the object before sharing it and keep it alive until all users have finished. Copy and move construction are deleted. Pass an existing object by reference. The native LLVM targets support values that fit in one 1-, 2-, 4- or 8-byte atomic word. The `atomic_value<T>` constraint uses [type traits](type_traits/type_traits.jvav) to require trivial move construction and a unique object representation, including trivial copyability and no padding. Fixed arrays and function types are excluded. This admits ordinary enums, integer-backed distinct types and suitable structs. It excludes floating-point values, non-owning reference fields and values that require lifetime management.

```jvav
import std.concurrency.atomic

distinct page_id = uint64
struct stamp(val page: uint32, val version: uint32)

var current = atomic<page_id>(page_id(1))
var published = atomic<stamp>(stamp(1, 0))
```

`published` stores both fields in one 8-byte word, aligned to 8 bytes even if `stamp` itself needs only 4. The value returned by `load` is a private snapshot. Only integer types support the arithmetic and bitwise `fetch_` operations. A distinct type keeps its nominal identity across every operation.

```jvav
import std.concurrency.atomic

var tickets = atomic<uint64>(0)

noalloc fun next_ticket(): uint64 = tickets.fetch_add(1, memory_order.relaxed)
```

The first ticket is zero. Relaxed ordering provides an atomic counter without publishing other data. The default for every operation is `memory_order.sequentially_consistent`.

| Operation | Result | Permitted orders |
| --- | --- | --- |
| `load()`, `atomic_flag.test()` | Observed value | `relaxed`, `acquire`, `sequentially_consistent` |
| `store(value)`, `atomic_flag.clear()` | None | `relaxed`, `release`, `sequentially_consistent` |
| `exchange(value)`, `atomic_flag.test_and_set()` | Previous value | All five orders |
| `fetch_add`, `fetch_sub`, `fetch_and`, `fetch_or`, `fetch_xor` | Previous integer value | All five orders |
| `compare_exchange(expected, desired)` | Observed value | Any order on success, a load order no stronger than success on failure |

Compare-exchange is strong. It writes `desired` exactly when all bits of the observed value match `expected`. It never calls an overloaded equality operator. With one order, failure uses that order with release semantics removed. For example, `acquire_release` becomes `acquire` and `release` becomes `relaxed`. Pass separate `success` and `failure` arguments for explicit control. Invalid constant orders are diagnosed and invalid dynamic orders trap before the atomic access.

`atomic_flag()` starts clear. Query support at compile time with `is_always_lock_free<T>()`. Every supported cell reports `is_lock_free()` as true. The [LLVM implementation](../../docs/llvm.md#freestanding-atomics) requires no allocation, thread service or atomic runtime.

To access existing storage atomically, call `atomic_ref.from_pointer(&word)` inside `unsafe`. The address must be a nonzero multiple of `sizeof(T)`, even when `alignof(T)` is smaller. A null or misaligned address stops execution. Keep the writable word alive and access it exclusively through atomic operations while any reference is in use. Copies of the reference address the same word. A pointer-valued atomic synchronizes the pointer itself. Its pointee has an independent lifetime and synchronization requirements.

## Shared views

On native desktop targets, [`std.concurrency.shared`](concurrency/shared.jvav) provides `shared_views<T>` for workers that select from a common, fixed collection. Importing it also selects [concurrent class lifetimes](../../docs/llvm.md#concurrent-class-lifetimes) for the module.

```jvav
import std.collections
import std.concurrency.shared

class entry(val number: int)

fun choose(): entry {
    val roots = vector<entry>()
    roots.push_back(entry(10))
    roots.push_back(entry(20))
    val views = shared_views<entry>(roots, 2, 16)
    views.set(0, 3, 1)
    views.publish()
    return views.get(0, 3)
}
```

The constructor takes a nonempty vector, a writer count and a slot count per writer. Each slot initially selects registration zero. Keys are zero-based vector positions, so equal objects can have distinct keys. The table retains the original values independently of the source vector until the table dies. A result returned by `get` can outlive the table. The snapshot shares the referenced objects. Their mutable fields need separate synchronization.

Give each worker exclusive access to one row. Within that row, `set` changes a key, `index` reads it and `swap` exchanges two slots. The published `count(key)` stays unchanged until the next publication. Only read counts outside a merge. The coordinator can call `publish()` after joining all workers. Alternatively, have every worker call `checkpoint()` exactly once per round. This spinning barrier requires all workers to be able to run concurrently and returns the number of merge participants. Keep the table alive until every worker has exited. A coordinator may call `reset(keys)` with a `vector<uint32>` of one key per slot while all writers are stopped. It discards pending edits and immediately publishes the new common row for all writers.

## Compression

[`std.io.compression`](io/compression/codec.jvav) implements [DEFLATE](https://www.rfc-editor.org/rfc/rfc1951.html) in Jvav. Choose `compression_format.zlib` (the default), `gzip` or `raw_deflate`. No system compression library is required. The encoder buffers up to 16 KiB per block. Level `0` stores bytes, levels `1` through `9` increase the match search depth, and `-1` selects level `6`.

[`compress(data)` and `decompress(data)`](io/compression/owned.jvav) return a `byte[]`. The latter limits decoded output to 8 MiB by default. Pass `limit` in bytes to change it. For caller-owned storage, `compress(dst, src, work)` and `decompress(dst, src)` return the number of bytes written and throw `compression_error.limit_exceeded` if the destination is too short. All one-shot decoders require exactly one complete stream or gzip member. They reject trailing bytes, preset dictionaries and invalid checksums.

For a heap-free, nonthrowing decode, use a fresh [`decompressor`](io/compression/inflate.jvav). Its `decode_all` method uses the destination as history.

```jvav
import std.io.compression
import std.memory

noalloc noexcept fun unpack(dst: span<byte>, src: span<view byte>): compression_progress {
    var decoder = decompressor(compression_format.gzip, dst.length)
    return decoder.decode_all(dst, src)
}
```

For streaming, keep one [`compressor`](io/compression/deflate.jvav) or `decompressor` per stream. Supply an explicit decoded byte limit for untrusted input. Streaming defaults to `usize.max_value`. Call `process(dst, src, work, finish)` with disjoint byte ranges. Keep the same workspace intact between calls. Reserve `compression_workspace_size` bytes for encoding (98,336) or `decompression_workspace_size` for decoding (32,768). Neither operation retains pointers into the spans.

- Advance the input by `consumed` bytes and collect `written` output bytes on every call. Set `finish` on the last input chunk and keep it set until completion.
- On `need_input`, supply more input. On `need_output`, supply more output space and resubmit the unconsumed input, even if empty. A short workspace reports `workspace_too_small` without advancing the stream.
- On `finished`, a streaming decoder leaves any following bytes unconsumed. Start a fresh decoder for another gzip member. Discard partial output on error. The [zlib](https://www.rfc-editor.org/rfc/rfc1950.html) and [gzip](https://www.rfc-editor.org/rfc/rfc1952.html) checksums can only be verified at the end.

### Stream adapters

Import `std.io` and `std.io.compression`. Add `std.concurrency.async` for asynchronous devices. The [stream adapters](io/compression/streams.extension.jvav) keep bounded working storage and leave both devices open. Call `finish()` or `await finish_async()` to emit the last block and checksum. Dropping a writer discards any buffered output. Flushing or closing the destination is a separate operation.

When both ends use independent memory buffers, [transmit_to_end](io/compression/transfer.extension.jvav) can decompress whole blocks directly into the available space after the destination’s existing bytes. For overlapping buffers or a short write it uses the buffered path, preserving the input cursor and the unwritten byte count.

Use `gzip_output_stream`, `zlib_output_stream` or `raw_deflate_output_stream` to compress writes. The matching `*_input_stream` functions decompress reads. When the format is chosen at runtime, `compress_to(destination, format)` returns a `compression_output_stream<Output>` and `decompress_from(source, format)` returns a `decompression_input_stream<Input>`. Both default to zlib.

For a single operation, pass a receiver lambda. The adapter finishes the stream after the body succeeds and propagates errors from either step. A failed body can leave an incomplete stream in the destination. The caller retains the destination.

```jvav
gzip_to(destination) { this.write(data) }
compress_to(another_destination) { println(42) }
await gzip_to_async(async_destination) { this.write_async(data) }
```

The asynchronous body returns an `awaitable<void>`. Both `gzip_to_async` and `compress_to_async` await it before finishing. For explicit control over retries, keep the writer and call `finish` yourself.

```jvav
val writer = gzip_output_stream(destination, level: 9)
val result = writer.transmit(source)
if (result.error != 0) throw stream_error.write_failed
writer.finish()
```

`transmit` uses the remaining size of a sized input. Use `transmit_to_end` for an unknown length. The transfer count and write cursor track uncompressed bytes. If the destination accepts a prefix and reports an error, the writer retains the unwritten compressed suffix. Resume from the reported input position. Once finishing starts, retry only `finish`. Repeated successful finishes do not emit more bytes.

```jvav
val reader = gzip_input_stream(source, limit: 16777216)
val decoded = await destination.transmit_to_end_async(reader)
```

One reader decodes one stream or gzip member. The default decoded limit is 8 MiB. Read through EOF to verify the checksum before trusting output. On failure discard partial output and inspect `reader.status` for the codec result. After EOF, `reader.take_remaining()` returns the already buffered bytes of the next message once. Consume them before reading further from the original device. Overlapping operations on one adapter fail. Async operations retain their storage through completion.

## ZIP archives

[`std.io.archive`](io/archive/zip.jvav) reads and writes single-disk [ZIP and ZIP64](https://pkware.cachefly.net/webdocs/casestudies/APPNOTE.TXT) with stored and raw DEFLATE entries. The writer automatically selects ZIP64 for large sizes, offsets or entry counts. Pass `zip64: true` to force it. Names are unique, relative, slash-separated paths. Unmarked names must be ASCII. Traditional ZipCrypto, split archives and other compression methods are unsupported.

On macOS, Linux and Windows, compress a single file or the contents of a directory and extract to a directory as follows.

```jvav
import std.io.archive

fun main(): int {
    zip_archive.compress("src", "project.zip", level: 9, workers: 4)
    zip_archive.extract("project.zip", "output")
    return 0
}
```

Use `add_directory` to keep the source directory name, or pass `prefix: ""` to omit it. Passing `recursive: false` skips subdirectories. File contents are mapped and compressed at save time. Keep mapped files unchanged while the archive or any entry references them. `open_file` also uses a mapping for random access to the central directory.

```jvav
val archive = zip_archive()
archive.comment = "Source distribution"
archive.add_file("README.md", "docs/README.md", comment: "Start here")
archive.add_directory("src")
archive.save("release.zip", level: 6, password: password)
val loaded = zip_archive.open_file("release.zip", password: password)
loaded.extract_to("release")
```

The destination archive must be new. Extraction creates missing directories under a trusted destination and refuses to follow child links or replace existing files. Each file is written to an exclusive temporary sibling and renamed after validation and close. On failure or cancellation, earlier completed files and directories remain. The default limit on the sum of decoded sizes is **64 MiB**. Increase `limit` explicitly in bytes for larger inputs, including ZIP64.

File and directory modification times use whole Unix seconds. The writer stores a UTC DOS timestamp and an extended timestamp where representable. The reader interprets DOS-only dates as UTC. Unix permissions contain only the low nine rwx bits. Extraction applies directory metadata only to newly created directories. Comments are UTF-8, up to 65,535 bytes per entry or archive. Unrelated extra fields are discarded.

### Memory and streams

```jvav
val archive = zip_archive()
archive.add("docs/readme.txt", "Hello".as_bytes(), level: 9)
archive.add("empty", "".as_bytes(), zip_method.stored)
val encoded = archive.encode()
val loaded = zip_archive.open(encoded.bytes)
val content = loaded.find("docs/readme.txt")!!.read()
```

DEFLATE accepts levels 0 through 9. The default `-1` selects level 6. Omit the level for `zip_method.stored`. The level on `add` applies immediately. The level on `save` or `encode` applies to pending mapped files. Previously encoded entries keep their compression.

`open` copies the input and checks the directory and local headers. Inspect `count` and `entry(index)` in directory order or use `find(name)`, which returns null for an absent entry.

Use [`zip_output_stream(destination)`](io/archive/writer.jvav) for forward-only output. The destination stays open. Each entry accepts uncompressed bytes. Only one entry may be open at a time. A receiver block finishes the entry on return. Finish the archive once to write the central directory.

```jvav
val zip = zip_output_stream(destination)
zip.entry("hello.txt") { println("Hello ", 42) }
val data = zip.entry("data.bin", method: zip_method.stored)
val copied = transmit(data, input)
if (copied.error != 0) throw stream_error.read_failed
data.finish()
zip.finish()
```

The manual form returns a `zip_entry_output_stream<Output>`. Copies share its state. Repeating a successful entry `finish()` is harmless. Later writes fail. The optional `size` specifies the exact uncompressed byte count. Omitting it reserves ZIP64 fields. Use `zip.add_stream(name, input)` to consume an input to EOF in one call.

For a scoped archive, `zip_to` finishes both levels. An exception in either receiver propagates immediately to the caller. Later entries are skipped and the central directory is left unwritten. Check the result of a manual transfer for source errors. Discard partial output after an error. Closing or dropping the destination does not finalize the archive.

```jvav
zip_to(destination) {
    entry("hello.txt") { println("Hello World") }
    entry("version.txt", method: zip_method.stored) { print(1) }
}
```

Open a [`zip_entry_input_stream`](io/archive/zip.jvav) to decode incrementally. Each open starts at byte zero and retains the backing storage. Copies share a cursor. `remaining()` counts uncompressed bytes, so `transmit` can copy the unread suffix.

```jvav
val archive = zip_archive.open_file("project.zip")
val input = archive.find("hello.txt")!!.open_stream()
val result = transmit(output, input)
if (result.error != 0) throw stream_error.read_failed
```

Encrypted entries are authenticated before `open_stream` returns. Size and applicable CRC checks complete on the last read, or at open for empty entries. An early stop leaves those checks incomplete. After a read error inspect `input.failure` and discard any provisional output. `entry.write_to(output)` also decodes in blocks. Use `extract_to` for per-file publication after validation.

### Async operations and progress

`compress_async`, `extract_async`, `save_async` and `extract_to_async` run the blocking operation on a worker thread. Keep the archive and its inputs stable until completion. Compression preserves entry order. The default `workers: 1` uses streaming compression. With 2–256 workers, batches of mapped DEFLATE files up to 8 MiB each can compress in parallel. Larger files stream sequentially.

```jvav
val progress = zip_progress()
val task = zip_archive.compress_async("src", "project.zip", workers: 4, progress: progress, token: token)
await task
println(progress.entries, " entries, ", progress.bytes, " bytes")
```

Pass a fresh progress object per operation. Its atomic counters report uncompressed bytes and processed entries, including directories. They do not guarantee publication. Call `progress.cancel()` from any thread, or cancel the async token on its event loop. Cancellation is cooperative and waits for active workers to finish. Synchronous cancellation raises `zip_error.cancelled` and asynchronous cancellation raises `async_error.cancelled`. A cancellation arriving after commit cannot undo a completed operation.

### Passwords

Pass a nonempty string to `encode` to protect all unencrypted files, or supply a password to `add` for an individual file. Re-encoding copies existing encrypted entries unchanged, even when the default password changes.

```jvav
val archive = zip_archive()
archive.add("notes.txt", notes.as_bytes())
archive.add("private.txt", private_notes.as_bytes(), password: separate_password)
val encoded = archive.encode(password: password)
val loaded = zip_archive.open(encoded.bytes, password: password)
val notes_bytes = loaded.find("notes.txt")!!.read()
val private_bytes = loaded.find("private.txt")!!.read(password: separate_password)
```

New encryption uses [WinZip AES](https://www.winzip.com/en/support/aes-encryption/) AE-2 with AES-256 and a fresh salt per file. It requires system randomness and throws `zip_error.random_failed` if unavailable, including on freestanding targets. Passwords use UTF-8 bytes. File names, sizes and directory metadata remain visible and are outside the ciphertext authentication check.

The reader accepts AE-1 and AE-2 with AES-128, AES-192 or AES-256. You can list entries and inspect `entry.encrypted` without a password. `read` uses its explicit password or the default from `open`. A missing password for an encrypted entry raises `zip_error.password_required`. A wrong password or failed authentication raises `zip_error.authentication_failed` before decompression. Retry with a different password on the same entry. Every read checks the decoded size before returning an independent byte array. Plain and AE-1 entries also check CRC-32.

## Native threads

On macOS, Linux and Windows, `thread { ... }` starts a native thread immediately. The last expression of the inline lambda determines the result type. Use `thread<void>` for work with no result.

```jvav
import std.concurrency.async
import std.concurrency.thread
import std.time

async fun main(): awaitable<int> {
    val n = 40
    val worker: thread<int> = thread(name: "compute") { n + 2 }
    val result = await wait_for(worker, seconds(5))
    return result == 42 ? 0 : 1
}
```

- `worker.join()` blocks the caller. `await worker` lets the executor run other tasks and resumes on the executor thread. Either operation returns the same stored result or rethrows the worker's exception on every read. A timeout ends only that wait.
- Copies share a handle. Keep the handle on its creating executor. A pending asynchronous join retains it. Dropping the last handle joins the worker. If an implicit join fails or encounters an unobserved worker exception, the program traps. Join explicitly when you need to recover.
- Use a synchronous inline lambda. Capture supported values by copy. Protect shared mutable data with synchronization. The worker must not operate on the executor's tasks or events. Results follow the native coroutine [frame restrictions](../../docs/llvm.md#async-functions-and-coroutines).
- The optional `name` is best effort. An embedded NUL raises `thread_error.invalid_argument`. The optional `stack_size` is in bytes and defaults to zero for the OS default. Creation failure raises `thread_error.start_failed`. A join or notification registration failure raises `thread_error.wait_failed`.
- Compare `worker.id` with `thread.current.id` while the worker is alive. The platform may reuse the identifier after join. `hardware_concurrency()` reports online logical processors or zero if unavailable. `thread.current.sleep(delay)` blocks the calling OS thread and `thread.current.yield()` offers its time slice to the OS. Use `await delay` and `await yield_now()` for cooperative suspension.
- [`thread.current`](concurrency/current_thread.jvav) always acts on the calling thread. Save `thread.current.id` to remember its identity. Set `thread.current.name = "worker"` inside the worker. Assigning `thread.current.priority` keeps the current scheduling policy. Assign `thread.current.qos = thread_qos.efficiency` to prefer efficiency. Other preferences are `performance` and `automatic`. Darwin exposes the numeric class as `native_qos`. The `this_thread` methods remain available.

## Asynchronous tasks

An `awaitable<T>` can be awaited directly. Other types can provide a member `operator await()` or a free `operator await(value: T)` returning an `awaitable`. The compiler evaluates the operand and calls the adapter once per use. A by-value parameter declared as `awaitable<T>` accepts the same adaptation before template deduction. Passing the handle does not suspend the caller. An exception raised by the adapter occurs immediately. A task failure is observed when reading the result.

```jvav
import std.concurrency.async
import std.time

struct pause(val delay: duration) {
    operator await(): awaitable<void> = sleep(this.delay)
}

async fun main() {
    await when_all(pause(milliseconds(5)), milliseconds(10))
}
```

The same conversion applies to each input of `when_all` and `when_any` and to the task argument of `wait_for` and `wait_until`. Use `await event` for `event.wait()`, `await delay` for `sleep(delay)`, or `await child` for `child.wait_async()`.

Async functions start at the call site. `when_all(a, b)` waits for both tasks, then returns results or raises the first failure in argument order. For the first completion, use `when_any` with one or more tasks. The result is a zero-based `usize` index, even if the selected task failed. Tasks may have different result types.

```jvav
import std.concurrency.async
import std.time

async fun main(): awaitable<int> {
    val source = cancellation_source()
    val slow = sleep(seconds(10), source.token)
    val fast = sleep(milliseconds(5))
    val index = await when_any(slow, fast)
    if (index == 1) source.cancel()
    try { await slow } catch (async_error.cancelled) {}
    return 0
}
```

If several inputs are already complete, the lowest index wins. Otherwise the first completion wins. Repeated handles keep their original indices. Other tasks keep running. Keep their handles if you need to observe the results. Use `await yield_now()` to let queued work run. A zero-length sleep completes inline.

- `wait_for(task, seconds(2))` limits the wait. `wait_until(task, deadline)` takes a monotonic [instant](#time). Expiration raises `async_error.timeout`. Both accept a trailing cancellation token.
- `wait_for(task, token)` stops waiting on cancellation. In each form the underlying task keeps running and its outcome remains available. If multiple inputs are ready at entry, the task takes priority, then the timeout, then cancellation.
- `source.cancel()` signals every copy of `source.token` on the same event loop. Repeated requests are harmless. Check `token.cancelled()`, call `token.throw_if_cancelled()` at a checkpoint or `await token.wait()` for notification.
- `sleep(delay, token)` accepts an integer in milliseconds or a duration. If cancellation wins, it removes its timer and raises `async_error.cancelled`. A token cancelled before the call takes priority over a zero delay.

### Schedulers and thread pools

A [`scheduler`](concurrency/scheduler.jvav) owns a ready queue and timers on the event thread. `submit` invokes its receiver closure immediately. Async calls started there inherit the scheduler. A desktop [`thread_pool`](concurrency/thread_pool.jvav) dispatches synchronous closures to reusable workers. The returned `awaitable<T>` carries the result or exception and works with the usual async combinators.

```jvav
import std.concurrency.async
import std.concurrency.thread

async fun increment(input: awaitable<int>): awaitable<int> {
    val n = await input
    return n + 1
}

fun main(): int {
    val sched = scheduler()
    val pool = thread_pool(2)
    val work = pool.submit { 41 }
    val result = sched.submit { increment(work) }
    return sched.run(result) - 42
}
```

Use `run_one()` for a poll and `wait_one()` to allow blocking. `run(pending)` drives the selected scheduler. Keep other schedulers progressing if their work is needed. From synchronous code, `pending.join()` drives its owner. A blocking join from an active scheduler raises `scheduler_error.blocking_join`. An already completed result can be read repeatedly. Dropping the last scheduler handle transfers pending work to the default loop.

Install `set_clock` and `set_wait` before submitting timers. Both use nanoseconds. An application wait callback replaces the platform wait. The default desktop reactor is shared by the schedulers on the event thread. Worker completions can be collected by any of them, and each waiter resumes on its own scheduler.

Submit to the pool from the event thread. Use `thread_pool()` for the hardware concurrency count (at least one), or pass `workers`, `name` and `stack_size`. Workers take jobs in FIFO order and can finish out of order. Destruction drains the queue and joins the workers. Synchronize access to mutable data shared with a worker.

### Events and freestanding execution

`async_event()` represents one notification. Every call to `event.wait()` returns a handle to the same completion. Call `event.set()` on the executor thread to queue all waiting continuations. Setting it again is harmless. Late waits complete immediately. Create a new event for a new operation.

On bare metal and UEFI, import `std.concurrency.async` and use [`executor`](concurrency/executor.jvav) from a synchronous entry point. Each `run_one()` polls the event provider if present, processes expired timers and runs at most one ready continuation. It returns true if it ran one. The executor needs no clock or OS to drive cooperative tasks.

```jvav
val task = work()
while (!task.done()) {
    if (!executor.run_one()) service_devices()
}
```

In this example, the application supplies `work` and `service_devices`. A driver can record an interrupt and let `service_devices` call `event.set()` on the executor thread. Never manipulate managed references or resume tasks from the interrupt handler.

Install a monotonic nanosecond clock with `executor.set_clock(now)` before using positive delays. To let the executor block, install `executor.set_wait(wait)` and drive it with `executor.wait_one()`. The wait callback receives the maximum delay in nanoseconds. Zero means poll and `uint64.max_value` means there is no timer deadline. It may return early. It must account for already pending events before idling. Avoid reentering the executor from either callback. A missing callback traps only when the operation needs it.

Suspension uses the [configured heap](../../docs/llvm.md#native-allocation) for frames and task state. See the [freestanding example](../../test/stdlib/fixtures/executor.jvav) for a clock and wait provider.

### Bounded work and task groups

`available_parallelism()` estimates a positive worker count. For a CPU-bound vector transform, pass an existing pool to `values.as_parallel(pool).map { it * 2 }.take(4).to_vector()`. The argument in `as_parallel(4)` caps the number of outstanding jobs on the same lazily created process pool used by `as_parallel()`. Off the event thread, nested algorithms execute inline on the calling worker. This also allows a one-worker pool to make progress. Explicit joins on jobs submitted to the same pool can still deadlock. Ordered reduction combines adjacent pairs in a tree. Use `fold(initial)` for a strict left fold.

When collecting a known number of integers, `to_vector()` can group nonthrowing integer transforms into bounded blocks. Each worker gets private inputs. `take(n)` limits the inputs before dispatch. The iterator and throwing transforms still submit individual elements. Built-in integer `sum()` uses a contiguous pass on the caller. Addition wraps at the element width, so this produces the same result as the tree. Floating-point sums retain the tree order.

For overlapping async calls use `await values.as_concurrent(4, prefetch: 2).map_async { fetch(it) }.to_vector()`. The active limit is four and the combined window is six. With no explicit limit, an explicitly supplied scheduler contributes its `default_concurrency`, otherwise the limit is 16. Drive that scheduler with `run`. Call `unordered()` before mapping to relax result order. Early termination drains outstanding work.

`task_group()` creates a scope. `scope.fork { load(token) }` passes the scope's cancellation token to the child. Await `scope.join()` to seal the group and wait for child cleanup. The first failed child requests sibling cancellation. The receiver form `await task_group { fork { load(token) } }` awaits the task returned by the block and drains the whole group before returning its result.

### Asynchronous iteration

An `async_generator<T>` starts on demand. Each traversal gets a fresh frame with copies of the original inputs. An iterator holds at most one yielded value. A repeated check shares the pending completion. Leaving a loop after a yield releases the suspended producer when the last cursor reference is dropped.

```jvav
async fun numbers(n: int): async_generator<int> {
    for (i in 1..n) {
        await yield_now()
        yield i
    }
}

val values = await numbers(10).as_async_sequence().filter { it > 3 }.map { it * 2 }.take(2).to_vector()
```

Use `with_timeout(duration)` to budget each request separately or `with_deadline(instant)` to use one deadline. `with_cancellation(token)` accepts an external signal. A failed wait ends the cursor. A queue releases its pending reservation on cancellation. Other sources can implement `has_next_with(token)` to cooperate. Waiting for cleanup of an uncooperative source can exceed the timeout.

Queue receivers also support `as_async_sequence()`. Their traversals share the queue and consume its elements.

Inside an async function, use `for await` to wait for each element. The loop evaluates the source once and calls `async_iterator()` once. Before each iteration it awaits `has_next_async(): awaitable<bool>`. A false result ends the loop. A true result allows one synchronous call to `next(): T`. Custom sources and cursors can implement `async_iterable<T>` and `async_iterator<T>` from `std.concurrency.async`.

```jvav
val found = for await (item in receiver) {
    if (item > 100) break item
}
```

For an `async_receiver<int>`, the result is `int?`. Natural exhaustion yields an empty optional. A `break` stops before the next check. Exceptions propagate through the loop, including exceptions from the body.

An outer `await` waits for a task returned by the loop. For a receiver of tasks, handle the possibility of an empty stream first.

```jvav
val result = await (for await (task in tasks) { break task } ?: fallback())
```

If the source is known to yield a task, `await for await (task in tasks) { break task }!!` unwraps the result before awaiting it. On an empty stream, `!!` raises a check exception (`empty_optional`) that a bare `catch` or `try?` can handle. With a synchronous collection of tasks, use `await for (task in tasks) { break task }!!` under the same precondition.

### Bounded asynchronous queues

Destructure `async_queue<T>(capacity)` into an `async_sender<T>` and an `async_receiver<T>` on one event loop. Each side serves waiting tasks in call order. Each successful pop removes the oldest buffered value exactly once.

```jvav
import std.concurrency.async
import std.io

async fun produce(sender: async_sender<int>) {
    await sender.push_async(10)
    await sender.push_async(20)  // Wait for the consumer to make room.
}

async fun main() {
    val (sender, receiver) = async_queue<int>(1)
    val producer = produce(move sender)
    for await (item in receiver) println(item)
    await producer
}
```

The example prints 10 and 20 on separate lines. Moving the sender into `produce` transfers the last sending handle. When the producer returns or throws, its handle is released. The loop drains the buffer and ends normally. A direct `pop_async()` on the drained queue raises `async_error.closed`. Await the producer separately to observe any failure.

Each queue cursor competes with direct readers and other cursors in FIFO order. A successful check reserves one value for that cursor. Repeated checks keep the same reservation. Finish each check before starting another on the same cursor. For structure elements, use a binding such as `for await ((x, y) in points)`. For a copyable struct without reference fields, you can also use `val point = await receiver.pop_async()`. Reading that same task again copies the reserved value without removing another item from the queue.

- Each copy keeps its end alive. Pass an endpoint to an async function. The pair is a structure and cannot be an async parameter. Keeping the pair in a local retains both endpoints, even after destructuring that local.
- Releasing the last sender rejects pending and future pushes. Buffered values remain readable while `receiver.closed()` is true. For early shutdown across all sender copies, call `sender.close()` once or repeatedly.
- Releasing the last receiver discards buffered values and wakes blocked writers. Outstanding operations that can no longer transfer a value fail with `async_error.closed`. A pending operation alone does not keep its endpoint alive.

Capacity must be positive. Zero raises `async_error.invalid_capacity`. Both endpoints expose `capacity`, `size()` and `closed()`. Use `sender.full()` and `receiver.empty()` to inspect the buffer. Each pending push retains its value outside the buffer, so await each push to apply backpressure.

Pass a token to `push_async(value, token)` or `pop_async(token)` to cancel the operation itself. Cancellation before transfer raises `async_error.cancelled` and leaves the buffer unchanged. Timing out with `wait_for` alone leaves the operation running.

## Time

Use [`duration`](time/duration.jvav) for a time interval, [`instant`](time/instant.jvav) for a monotonic deadline and [`timestamp`](time/timestamp.jvav) for a point on the Unix timeline.

```jvav
import std.time
import std.io
import std.concurrency.async

async fun main() {
    constexpr val interval = milliseconds(250)
    val start = instant.now()
    await sleep(interval)
    println("Elapsed ", start.elapsed())
    println("UTC ", timestamp.now())
}
```

### Intervals and deadlines

- Construct a signed 64-bit nanosecond interval with `nanoseconds`, `microseconds`, `milliseconds`, `seconds`, `minutes`, `hours` or `days`. Each day is exactly 24 hours. These functions support compile-time evaluation.
- Add, subtract and compare intervals. Multiply or divide by an integer. Division truncates toward zero. Overflow throws `time_error.overflow` and division by zero throws `time_error.division_by_zero`.
- For `val d = seconds(2) + milliseconds(500)`, the [extension properties](../../docs/lexer.md#read-only-extension-properties) give `d.milliseconds == 2500`, `d.seconds == 2` and `d.seconds_f64 == 2.5`. Integer units report whole totals truncated toward zero. Output selects seconds, milliseconds, microseconds or nanoseconds and keeps all significant fractional digits.
- `val deadline = instant.now() + seconds(5)` establishes a deadline independent of wall-clock changes. `deadline.expired()` tests it and `deadline.remaining()` returns zero once it passes. `start.elapsed()` is signed. The clock origin is unspecified.
- `await sleep(seconds(1))` and `await sleep(1000)` request the same delay. Nonpositive delays complete immediately. The timer queue accepts nanoseconds. System resolution and scheduling affect the actual wakeup time.

### Wall time and stopwatches

Subtract two timestamps to obtain a duration. Add or subtract a duration to shift a timestamp. The same operations work on instants. The two clock domains cannot be mixed. A clock read that cannot produce a sample throws `time_error.clock_unavailable`.

`timestamp.from_unix_seconds(s, nanoseconds: n)` requires a nanosecond part in `[0, 1000000000)`. Values outside it throw `time_error.invalid_nanoseconds`. Unix seconds and milliseconds round down. For `timestamp.from_unix_milliseconds(-1)`, `unix_seconds` is -1 and `nanosecond` is 999000000. Printing gives `1969-12-31T23:59:59.999Z`. Years outside 1 through 9999 print as `unix(seconds, nanoseconds)`.

On desktop systems [`stopwatch()`](time/stopwatch.jvav) creates a stopped watch. `stopwatch.start_new()` starts immediately. Read `watch.elapsed` or `watch.is_running` at any time. `stop()` freezes the count, `start()` resumes it, `reset()` stops and clears it, and `restart()` clears it and starts a new interval. Copies share the watch.

Freestanding targets support interval and timestamp arithmetic without a clock or heap. The default provider reports `time_error.clock_unavailable` for clock reads.

### Dates and time zones

[`calendar_date`](time/calendar.jvav) covers Gregorian years 1 through 9999. Combine it with a `clock_time` to form a local `date_time`. An `offset_date_time` pairs that reading with a fixed `utc_offset` in seconds. Use `to_timestamp()` and `offset_date_time.from_timestamp(point, offset)` to convert.

```jvav
val leap_day = calendar_date(2024, 1, 31) + 1.months
val zone = time_zone("example", utc_offset(0))
zone.transition(timestamp.from_unix_seconds(0), utc_offset(3600))
```

Supply transitions in chronological order. The zone name identifies this rule set and does not load a system database. `zone.resolve(local)` reports `calendar_error.skipped_time` for a gap and `calendar_error.repeated_time` for an overlap. A `zoned_date_time(point, zone)` identifies a unique instant.

`1.weeks` advances exactly 604800 seconds. `1.calendar_weeks` keeps the local clock reading seven dates later. The same distinction applies to `days` and `calendar_days`. Month and year arithmetic clamps the day to the last valid day of the destination month.

## System signals

Import [`std.system.signal`](system/signal/signal.jvav) and `std.concurrency.async`. Construct one `signal_listener` per process and keep it alive on the waiting scheduler. On macOS and Linux it intercepts SIGINT and SIGTERM as `system_signal.interrupt` and `system_signal.terminate`. On Windows consoles it handles Ctrl+C and Ctrl+Break as `interrupt` and `control_break`. Forced process termination cannot be awaited.

Pass one `system_signal` or a span to replace the default set. Check `signal_listener.supports(value)` before opting into host-specific signals such as `window_changed`. An empty or unsupported request fails before changing any handlers. Signals can coalesce. Closing the listener restores the previous handlers.

```jvav
val signals = signal_listener()
val running = server.run_async { get("/") { text("ready") } }
discard await signals.wait_async()
signals.close()
await server.stop_async()
await running
```

The native callback only notifies the scheduler. Repeated notifications may coalesce. Use `try_receive()` to poll or `wait_async(token)` for a cancellable wait. A second simultaneous wait raises `signal_error.busy`. Cancellation leaves the subscription installed. Closing or releasing the last listener restores the previous handlers and wakes any outstanding waiter with `signal_error.closed`.

## Inspecting processes

On macOS, Linux and Windows, `std.system.process` uses the same `process` type for a launched child and an observation of an existing process.

```jvav
import std.system.process
import std.io

fun main(): int {
    val current = process.current()
    println(current.id, " ", current.executable_path)
    for (p in process.processes()) {
        println(p.id, " ", p.parent_id, " ", p.name)
    }
    return 0
}
```

`process.find(id)` throws `process_error.not_found` for a missing PID. `process.processes(name)` returns every matching visible process or an empty vector. Use the short `name` reported by the OS. POSIX names may be truncated and match case-sensitively. Windows ignores case and an optional final `.exe`. Lists have no guaranteed order. Processes that disappear or cannot be identified during enumeration may be omitted.

Properties share a snapshot across copies. Call `p.refresh()` to update it. The first property query on a launched child reads its snapshot on demand. `start_time` is a wall-clock timestamp. `total_processor_time` measures cumulative user and kernel CPU time as a duration. `working_set` and `virtual_memory_size` count bytes. `thread_count` counts threads. The executable path is read separately on demand. An inaccessible property can throw `process_error.access_denied` even when the PID and name are visible. Other query failures can raise `query_failed` or `invalid_encoding`.

Lookup gives an independent observer with closed streams. It never consumes a child exit status. Use `has_exited()`, `wait()`, `wait_async()` or their timed wait overloads to observe exit. An observer's completed result has `has_exit_code == false`. Reading `exit_code` or `success` then throws `process_error.exit_code_unavailable`. Keep the object returned by `start` or `spawn` when the exit code matters.

An observer stays bound to the original process. A reused PID counts as exit. `kill()` requires OS permission and a way to address that particular process. On Linux, observation requires procfs and terminating an observed process requires `pidfd_send_signal`. A failed termination can raise `access_denied` or `kill_failed`. Wait separately for completion.

## Child processes

[`std.system.process`](system/process/process.jvav) starts a program on macOS, Linux and Windows. Pass each argument separately. Spaces, empty arguments and shell metacharacters stay in the argument. The library never adds a shell. Windows uses C runtime quoting and rejects batch files. Use an absolute executable path when the choice of program matters.

```jvav
import std.system.process
import std.io

fun main(): int {
    val result = process.output("git", "status", "--short")
    if (result.success) print(result.stdout)
    else print(result.stderr)
    return result.exit_code
}
```

- `process.run(program, args...)` inherits standard streams and waits. `process.run_async(program, args...)` starts immediately and returns an awaitable. Both yield a `process_result`. Launch failures throw. A nonzero exit is a result with `success == false`. POSIX signal termination yields 128 plus the signal number.
- `process.output(program, args...)` connects stdin to the null device and drains stdout and stderr together until EOF. It keeps both streams in memory. Use `stdout_bytes` and `stderr_bytes` for binary data. The `stdout` and `stderr` getters throw `process_error.invalid_encoding` for invalid UTF-8.
- `process.start(program, args...)` returns a running child. With up to three arguments it also accepts named `stdin`, `stdout`, `stderr` and `working_directory` options. Each stream accepts `redirect.inherit` (default), `redirect.pipe` or `redirect.null_device`.

Use a reusable `command` for longer argument lists with options or to override inherited environment variables. Each `arg` appends one argument. Each `env` replaces one value for subsequent launches of this command only. Finish with `run()`, `run_async()`, `output()` or `spawn(...)`.

```jvav
val cmd = command("git").arg("status").arg("--short").working_directory("my project").env("LANG", "C")
val child = cmd.spawn(stdout: redirect.pipe)
val text = read_all(child.stdout)
val status = child.wait()
```

On Windows, the quoted command line can occupy up to 32767 UTF-16 code units including the executable name, escaping, separators and the terminating zero. A longer line raises `process_error.invalid_argument`.

With a manual pipe, `println(child.stdin, value)` writes to the child and `child.stdin.close()` sends EOF. Drain output while the child can still write. Waiting first can deadlock when a pipe fills. Use `output()` for two streams, or read one stream incrementally with `read_some`. Pipe I/O, launch and capture are synchronous.

### Waiting and ownership

The child exposes `id`, `has_exited()` and `exit_code`. Reading the exit code while the child runs throws `process_error.still_running`. Copies share the cached result. Repeated calls to `wait()` or `await child.wait_async()` return it.

Concurrent async waits on the same child share a single exit notification. A timeout withdraws only that wait. When the last waiter times out, the event loop releases the registration. A later wait can register again. A synchronous wait that observes exit also wakes pending async waits. Use the child from the same event loop throughout.

The desktop event loop uses kqueue on macOS, pidfd and epoll on Linux, and a registered process wait with an I/O completion port on Windows. Linux needs an available [`pidfd_open`](https://man7.org/linux/man-pages/man2/pidfd_open.2.html) syscall for pending async waits. If registration fails and the child is still running, the wait raises `process_error.wait_failed`. The caller retains the child and can retry or wait synchronously.

```jvav
import std.system.process
import std.concurrency.async
import std.time

async fun main(): awaitable<int> {
    val child = process.start("git", "--version")
    if (!await child.wait_async(seconds(5))) child.kill()
    return (await child.wait_async()).exit_code
}
```

`wait(timeout)` and `wait_async(timeout)` report whether the child exited. A nonpositive duration polls once. A timeout leaves the process running. `kill()` requests forced termination of this child only. Wait afterwards to observe completion.

Dropping the last handle releases native resources without killing the child. A pending async wait retains the handle. POSIX reaps a still-running child in a detached waiter, falling back to a blocking wait if the thread cannot start. Each pipe closes when its last reference goes away. Linux requires glibc with `posix_spawn_file_actions_addchdir_np`.

## Desktop services

- [`std.system.dynamic_library`](system/dynamic_library/library.jvav) loads a trusted native library with `dynamic_library.open(path)`. Use an absolute path to select a specific file. A retained `library.symbol(name)` keeps the library loaded. Explicit `close()` reports `library_error.in_use` until the last symbol is released. The address returned by unsafe `address()` is valid only during that lifetime. The caller must match the native ABI.
- [`std.network.udp`](network/udp/socket.jvav) binds a numeric IPv4 or IPv6 address with `udp_socket.bind(address, port)`. Port zero requests an ephemeral port. Check `error` before reading the assigned `port`. `send_to` returns a status. `receive_from(dst)` consumes one datagram and reports sender, byte count, truncation and error. A successful zero-byte receive can represent an empty datagram.
- [`std.network.websocket`](network/websocket/client.jvav) provides a blocking [RFC 6455](https://www.rfc-editor.org/rfc/rfc6455.html) client. `websocket.connect(url)` accepts `ws://` and `wss://` using the existing TCP and TLS clients. Serialize calls to `send_text`, `send_binary`, `receive` and `close`. Incoming messages are reassembled up to `limit` bytes (default 8 MiB). Receive handles ping and pong internally and returns text, binary or close events. Local close sends a close frame without waiting for a reply. Extensions and subprotocols are unsupported.

## Native memory and termination

The LLVM backend supports the following modules without a C library or a heap.

- [`std.memory`](memory/bytes.jvav) provides `copy_bytes`, `move_bytes`, `fill_bytes` and `compare_bytes`. Lengths are byte counts. Pointers may be null when the count is zero. Otherwise the caller must provide readable sources and writable destinations for the full count. The compiler allows ordinary calls to `copy_bytes`, `fill_bytes` and `compare_bytes` when it can prove the required permissions and bounds. For `copy_bytes` it must also prove the ranges do not overlap. Read-only ranges in `compare_bytes` may overlap. For overlapping copies, use `move_bytes` in an `unsafe` block.
- [`std.runtime`](runtime/fastfail.jvav) provides `fastfail()`. It emits a target trap and has no normal successor. It performs no cleanup, logging or flushing.

### Bit casts and unaligned storage

[`bit_cast<To>(value)`](memory/representation.jvav) preserves the bits of a value, including floating-point signed zero and NaN payloads. It uses native byte order. A numeric `as` conversion has different semantics.

```jvav
import std.memory

fun read_number(): double {
    var bytes: byte[9] = {}
    val bits = bit_cast<uint64>(3.14)
    unsafe {
        write_unaligned(&bytes[1], bits)
        return bit_cast<double>(read_unaligned<uint64>(&bytes[1]))
    }
}
```

Safe casts require equal nonzero sizes, standard layout, trivial copying and no padding. For different types, the source must expose its stored fields and the destination must accept every possible bit pattern. A struct destination needs a field-wise constructor without an `init` block. For example, `bit_cast<int>(state)` can expose an ordinary enum's ordinal. Going from an arbitrary `int` to that enum could create a nonexistent case. Use `is_bit_castable<From, To>()` from `std.type_traits` to check a generic conversion.

`bit_cast_unchecked<To>(value)` still checks both layouts and the size at compile time. Inside `unsafe`, the caller must establish the validity of the destination representation, including pointer lifetimes and private invariants. An example is decoding a full word previously encoded from a valid `T` in `atomic<T>`.

`read_unaligned<T>` and `write_unaligned` require a readable or writable byte range of at least `sizeof(T)` bytes. The first byte may be at any address. The caller must guarantee a valid stored representation before reading. Both operations access ordinary memory in native byte order. They provide no atomicity, synchronization, volatile device access or endian conversion.

The [draft](../../docs/draft/J0001R1.pdf) covers fixed arrays in `[storage.array]`, parameters bound to argument storage in `[access.param]` and the `__readable`, `__writable` and `__aligned` predicates in `[storage.assume]`.

## Filesystem

Import `std.io.filesystem` on Linux, macOS or Windows with the native LLVM backend. Use [`file`](io/filesystem/file.jvav) and [`directory`](io/filesystem/directory.jvav) with strings, or build a [`path`](io/filesystem/path.jvav) and call its methods. Choose operations by name and filter entries with ordinary Jvav expressions.

```jvav
import std.io
import std.io.filesystem

fun main() {
    val root = path("out") / "reports"
    root.create_directory()
    val folder = root.open_directory()
    folder.write_text("today.txt", "Build")
    folder.append_text("today.txt", " passed")
    for (item in folder.enumerate_files(recursive: true)) {
        if (item.extension == ".txt") println(item, " ", folder.read_text(item.text))
    }
    folder.close()
}
```

### Paths and directory handles

- A path owns its spelling in `text`. Use `path("logs/today.txt").parent / "yesterday.txt"` to derive a sibling. The `parent` property returns a path. Use `parent_text` for its string spelling. Like `name`, `stem` and `extension`, these properties require no filesystem access. For `a.tar.gz` the stem is `a.tar` and the extension is `.gz`. Use `with_name` and `with_extension` to derive new paths.
- The `/` operator and `path.join` replace the base when the child has a root. Only `normalize()` and `relative_to(base)` collapse `.` and `..` lexically. A lexical result can point somewhere different when links are present. Invalid components and unrelated bases throw `path_error.invalid_component`.
- `directory.create` creates missing parents. `directory.open` pins the opened directory across renames. Pass relative names to the handle. Absolute names are rejected. A handle provides no confinement guarantee. Intermediate links or parent components can lead outside the directory. Copies share the handle and closing one closes it for all copies.
- `enumerate()` yields entries with an owned name, location and metadata snapshot. `enumerate_files()` yields paths to regular files. Paths from a handle are relative to it. Paths from `directory.enumerate` include the supplied base. Each iteration opens a fresh cursor, so keep the handle open until iteration begins.
- Traversal is lazy and depth-first in system order. Recursive traversal and recursive removal skip descent through child links. Removal deletes the links themselves. A concurrent rename or deletion can change the result or cause an error. Recursive removal can leave a partially removed tree.
- Use `directory.watch_detailed(name)` for additional change kinds. A `renamed` event carries `previous_location` and `location` relative to the watch root. A new identity at the same path can report `replaced`. Ambiguous moves, including multiple hard links, can appear as removal and creation. The default `watch()` keeps the three basic change kinds. Both compare snapshots and can miss transient changes.
- File metadata distinguishes POSIX FIFOs, sockets, character and block devices, and Windows pipes, junctions and other reparse points when reported by the host.

### Files and failure handling

Use `std.io.filesystem` for new code. The older `std.io.file` import aliases the same `file` class and retains its free functions. Both `file.create(name)` and `path.create()` fail if the name exists. Replace any previous use of `path.create()` for truncation with `path.overwrite()`.

- `read_bytes` returns an owned byte array. `read_text` checks UTF-8 and throws `file_error.invalid_encoding` on malformed data. `write_text` and `write_bytes` create or truncate. `append_text` and `append_bytes` create or append. Whole-file reads and `copy` buffer the contents in memory. A failed write or copy can leave partial output.
- `file.open` and `folder.open_file` return a [private mapping](#memory-mapped-files). `file.create` and `folder.create_file` exclusively create an output stream. Use `file.overwrite` or `file.append` to open a stream for those operations. Check its `close()` result for delayed errors.
- `file.info` reports the entry itself, including a final link. `file.exists` selects regular files and `directory.exists` selects directories. These queries are snapshots. Attempt exclusive creation directly and handle `file_error.already_exists`. Use `remove_if_exists` to tolerate a missing file.
- `copy` and `move` reject existing destinations by default. `file.replace(source, destination)` publishes by a single rename, replacing any previous destination. If the system cannot rename across the requested locations the call fails without falling back to copy and delete.
- File and directory operations throw `file_error`. Supply a nonempty UTF-8 path without embedded zeros. Native path limits apply. On POSIX, enumeration preserves non-UTF-8 names in `entry.component`. Use the component directly with the directory handle, or read its `bytes`. Check `has_text` before reading `entry.name` to avoid `path_error.invalid_encoding`.

## Desktop system facilities

The desktop library selects native macOS, Linux and Windows implementations at compile time. Import only the facilities you use.

| Import | Start with | Lifetime or unit |
| --- | --- | --- |
| [std.memory.virtual](memory/virtual.jvav) | `virtual_memory.reserve(size)` | Commit before use. Offsets and lengths are bytes in whole pages. |
| [std.memory.pool](memory/pool.jvav) | `memory_pool(4096, 32)` | Each block returns to the pool on last release. Serialize access. |
| [std.concurrency.sync](concurrency/condition.jvav) | `semaphore(4).lock()` | Retain the guard while using the permit. |
| [std.concurrency.queue](concurrency/queue.jvav) | `bounded_queue<int>(128)` | Close to wake waiters. Accepted items remain readable. |
| [std.concurrency.thread](concurrency/thread_local.jvav) | `thread_local<int>()` | Bind for a synchronous callback on the current OS thread. |
| [std.io.filesystem](io/filesystem/random.jvav) | `file.open_random(path)` | Use byte offsets. Account for short transfers and sync explicitly. |
| [std.io.filesystem](io/filesystem/random.jvav) | `file.permissions`, `file.owner` | Decimal Unix IDs or Windows SID strings. Import `std.io.filesystem.posix` for mode and native ACL text, or `std.io.filesystem.windows` for the DACL in SDDL. Use `file.acl` and `file.set_acl(text)`. |
| [std.io.temporary](io/filesystem/temporary.jvav) | `temporary_file()` | The OS removes the name on POSIX or deletes on close on Windows. |
| [std.io.storage](io/filesystem/volume.jvav) | `volume.volumes()` | Mounted volumes, with sizes in bytes. |
| [std.system.process](system/process/process.jvav) | `process_group()` | Wait for directly launched children on scope exit. |
| [std.system.hardware](system/hardware/hardware.jvav) | `cpu.supports(.avx2)`, `cpu.features()`, `cpu.statistics()` | List runtime features or compare two samples using `utilization_since`. |
| [std.device](device/device.jvav) | `serial_port.ports()`, `usb_device.devices()`, `camera.cameras()`, `gamepad.controllers()` | Enumeration returns snapshots. Opening a stream requires a native path and permission. |
| [std.system.graphics](system/desktop/graphics.jvav) | `gpu.adapters()` | Read features once with `adapter.capabilities()`. Use `adapter.statistics()` for utilization and memory counters. |
| [std.system.graphics](system/desktop/graphics.jvav) | `screen.wait_vsync()`, `screen.on_refresh(action)` | Call `link.dispatch()` to wait and run the callback once on the calling thread. Requires an accessible output. |
| [MIDI and Bluetooth Classic](device/README.md) | `midi_devices()`, `bluetooth_device.devices()` | Select a MIDI message endpoint or a paired Bluetooth peer. |
| [std.system.desktop](system/desktop/desktop.jvav) | `display.displays()`, `power.status()` | Unknown properties are null. Poll watches at an interval appropriate for the application. |

#### CPU capabilities and topology

`cpu.features()` returns a fresh `vector<cpu_feature>` in declaration order. Each feature appears once. Use `cpu.supports(feature)` for a single query. An unknown or unreported capability yields `false`. The result describes the running host and can differ from the compilation target queried by `target.supports`.

```jvav
import std.collections
import std.io
import std.system.hardware

fun main(): int {
    val caps = cpu.capabilities()
    caps.features().for_each { println(it) }
    if (caps.supports(.crc32c)) println("CRC32C instructions available")
    return 0
}
```

Use `cpu.support(feature)` or `caps.support(feature)` to distinguish a negative result from an unavailable query (`null`). A snapshot stores both which features were queried and which were present. Read a new snapshot after changing execution context. Feature names describe specific instruction groups, state components and host indicators. They can overlap.

`crc32` identifies the Arm CRC extension. `crc32c` covers both Arm CRC and x86 SSE4.2. On x86-64, AVX, AVX-512 and AMX queries account for OS support for the corresponding register state. Queries never request additional permissions. A hardware capability such as VMX alone does not authorize privileged instructions.

For [x86-64 psABI levels](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex), query `x86_64_baseline`, `x86_64_v2`, `x86_64_v3` or `x86_64_v4`. These are cumulative. For example, `caps.supports(.x86_64_v3)` accounts for every v2 requirement and the OS-enabled AVX state. A binary can require other instructions in addition to its level.

The x86-64 implementation reads CPUID and checks [Linux thread permissions](https://man7.org/linux/man-pages/man2/arch_prctl.2.html) before executing CPUID on Linux. AArch64 reports what the host exposes through [Linux HWCAP](https://docs.kernel.org/arch/arm64/elf_hwcaps.html), [Darwin feature keys](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/arm/arm_features.inc) or [Windows processor feature flags](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-isprocessorfeaturepresent).

Use `cpu.packages()` to group physical cores by processor package. Each snapshot entry has an `id` matching its cores' `package_id`, a `cores` vector and the counts `physical_cores` and `logical_cores`. Package IDs can have gaps. An empty result means the host did not provide a complete mapping. In that case, use `cpu.cores()` for the available topology.

```jvav
import std.io
import std.system.hardware

fun main() {
    for (chip in cpu.packages()) {
        println("CPU ", chip.id, " has ", chip.physical_cores, " cores and ", chip.logical_cores, " logical processors")
    }
}
```

Match `cpu.processor_statistics()` samples by `processor` (group and index), since online processors can change between samples. Inspect `cpu.cores()`, `cpu.caches()` and `numa_node.nodes()` for the corresponding processor lists, sharing and placement. A split L1 has separate instruction and data entries. Hosts exposing only aggregate topology leave unknown processor lists empty. `system_memory.statistics()` reports byte counts. `system_memory.pressure()` keeps host pressure levels and Linux stall counters separate.

#### GPU capabilities

Import `std.system.graphics` with `std.system.desktop` and `std.io`. The one-shot operations `adapter.supports(.mesh_shader)` and `adapter.features()` query the driver each time. Keep a snapshot for multiple lookups.

```jvav
for (adapter in gpu.adapters()) {
    try {
        val caps = adapter.capabilities()
        println(caps.name, " ", caps.backend)
        if (caps.supports(.mesh_shader)) println("Mesh shaders")
        for (feature in caps.features()) println(feature)
    } catch (desktop_error.unavailable) {
        println(adapter.name, " has no accessible capability provider")
    }
}
```

- `support(feature)` returns true, false, or null when the query is unavailable or inapplicable. `supports(feature)` treats null as false. `features()` lists positive answers once in declaration order. Directly on an unavailable adapter these methods return null, false and an empty list respectively. `capabilities()` throws `desktop_error.unavailable` so callers can distinguish a missing backend from an empty list.
- The [catalog](system/desktop/gpu_features.jvav) includes common names and native flags. macOS queries Metal by registry ID. Windows queries Direct3D 12 by adapter LUID. Linux matches a Vulkan physical device by DRM identity or PCI address. A snapshot owns its answers after the native objects are released. Driver support alone does not enable an application feature.
- `gpu.vulkan_devices()` enumerates Vulkan independently of displays, including compute devices. The Vulkan loader is optional. A reported extension, its individual feature bits and an equivalent feature promoted to core can have different answers. Use `extensions()`, `extension_version(name)` and `supports_extension(name)` for exact names, including newly published extensions.
- Use `limits()` and `bounds()` to discover the names of unsigned and signed or floating-point values. Read them with `limit(name)` and `bound(name)`. Unsupported or unreported values are null.
- On Vulkan, `queue_families()` keeps the flags, queue count, transfer granularity and optional video, diagnostic and priority properties of each family together. A queue supporting graphics or compute can also transfer data. `vk_queue_video_decode_vp9` describes a queue operation. `vk_video_decode_vp9` describes the device feature bit. A queue operation alone gives no guarantee for a particular profile or resolution.
- Use `memory_types()` to find a single type satisfying all required properties. Its `heap_index` selects an entry in `memory_heaps()`. Sum distinct heap sizes, since multiple types can refer to the same bytes. If the driver exposes `VK_EXT_memory_budget`, each heap includes process budget and usage estimates. Non-Vulkan snapshots have empty Vulkan lists.
- Flags such as `vk_subgroup_stage_compute` and `vk_framebuffer_depth_samples_4x` expose individual bits of the native capability masks. Use `limit("subgroupSupportedStages")` and `limit("framebufferDepthSampleCounts")` for the full masks.
- Format queries are opt-in. Use `adapter.formats()` or keep `adapter.capabilities(include_formats: true)` and call `format_info(name)` with a native name such as `VK_FORMAT_R8G8B8A8_UNORM`. Check the returned format's `support(.sampled)` or `support(.storage)`. Presence in the catalog alone gives no usage guarantee. Vulkan image flags describe optimal tiling, with the raw buffer and linear tiling masks also exposed. Metal reports family guarantees and available device queries. Resource creation can impose more restrictions.

[std.io.async](io/queue.jvav) shares a bounded number of blocking workers across files and byte streams. A submitted request retains its buffer. Do not access aliases while it is pending. The cancellation token is checked before submission. Drain a batch before using any of its results.

```jvav
import std.io.async
import std.io.temporary
import std.concurrency.async

async fun main(): awaitable<int> {
    val file = temporary_file()
    val queue = io_queue()
    val batch = io_batch()
    batch.add(queue.write_at(file, 0, io_buffer(4096)))
    batch.add(queue.write_at(file, 4096, io_buffer(4096)))
    val results = await batch.drain()
    return results[0].bytes == 4096 && results[1].bytes == 4096 ? 0 : 1
}
```

See the [device guide](device/README.md) for per-protocol imports, platform support and [runnable examples](../../examples/devices/). Start with the offline CAN frame example to explore the API without opening a device.

Use `system_device.devices(kind)` for a dynamic device kind. The USB, camera and gamepad selectors also provide `watch()`. Directory and device watches compare snapshots. A change reversed between polls may go unseen. Use `directory.watch(path, recursive: true).wait(timeout_ms: 5000)` to block for changes. A negative timeout waits indefinitely, zero polls once, and timeout returns an empty vector. Native notifications trigger a snapshot comparison. Recursive results can include a modified parent directory alongside the created or removed file. A recursive wait needs one inotify watch per directory on Linux. macOS kqueue can need a descriptor per entry. Windows subscribes to directory changes for the tree.

Keep the result of `power.inhibit_sleep(reason)` alive while idle sleep would interrupt work. Linux requires logind and permission to hold an idle inhibitor. Linux [plain text clipboard access](system/desktop/clipboard.jvav) requires an accessible X11 or XWayland server and libxcb. Missing services report `desktop_error.unavailable`. The process serves UTF-8 text until it loses the selection or exits. On the UI thread, read `clipboard.text` (null if no plain text is available) or assign `clipboard.text = "Hello"`. Assigning null or text containing a NUL raises `desktop_error.invalid_argument`. Windows requires an active window for writes. A Linux DRM connector can report a preferred mode while its active mode is unknown.

### Host capabilities and limits

A device snapshot contains a native identifier and label. Identifiers can be reused after disconnect. The optional path identifies an OS device node. Listing an endpoint does not open it, configure a protocol or start a capture session. Drivers that require a separate setup step may reject ordinary reads and writes.

| Operation | macOS | Linux | Windows |
| --- | --- | --- | --- |
| USB, HID, Bluetooth, storage and GPU inventory | I/O Registry | sysfs | SetupAPI |
| Audio, camera and MIDI inventory | Core Audio, CoreMediaIO, Core MIDI | sound and video classes | SetupAPI and WinMM |
| MIDI message I/O | Core MIDI | Raw MIDI nodes and message decoder | WinMM |
| Paired peers and RFCOMM | IOBluetooth | BlueZ, system bus and RFCOMM socket | Bluetooth APIs and Winsock |
| USB bulk transfers | IOUSBHost | usbfs | WinUSB |
| HID reports | IOHID | hidraw | HID class driver |
| Camera capture | CoreMediaIO | V4L2 read | Media Foundation |
| PCM audio | Audio Queue Services | ALSA | WinMM |
| Disk geometry | IOMedia | Block ioctls | Disk geometry ioctl |
| Controller inventory | HID primary usage | Joystick nodes | WinMM joystick slots |
| CAN, GPIO, I²C and SPI inventory | Unavailable | sysfs | Unavailable |
| Serial streams | Callout devices | TTY devices, optional RS-485 | COM ports |
| Thread scheduling preference | QoS class | Scheduler utilization clamps | Execution speed throttling |
| File permissions | Unix mode, extended ACL | Unix mode, access ACL via libacl | Owner and group SIDs, DACL in SDDL |
| CPU affinity | Unavailable | CPU masks | Processor group and mask |
| Graphics adapter memory | Metal unified memory flag and working set budget | Driver-reported VRAM where exposed | DXGI dedicated and shared bytes |
| Display details | Core Graphics and AppKit | XRandR active mode, refresh rate and DPI when available, otherwise DRM preferred modes | Display settings, DXGI and monitor DPI |
| GPU counters | Metal allocation and working set | DRM driver utilization and VRAM | DXGI local process usage and budget |
| Wait for vertical blank | Core Video display link | Active DRM output via libdrm | DXGI output |

Use `import std.system.graphics` alongside `import std.system.desktop` to read `screen.dpi` or `screen.hdr` on the UI thread. Use `screen.info()` for both in one query. DPI and HDR state can be unknown independently. `hdr` describes the current mode and `hdr_supported` describes capability. `screen.modes()` lists host-reported modes. Unknown refresh rates, active and preferred markers remain null. `power.status()` separates connected power, charging, battery presence and estimated duration. `power.batteries()` returns individual readings where available and a combined reading on Windows. Check for null before using either value. A working set budget can change as system conditions change.

The SPSC, MPSC and MPMC names select the same blocking queue. In particular, they give no lock-free progress guarantee. Use `process_group.wait()` to collect child results and observe wait errors. Drain redirected output concurrently if a child may fill a pipe.

## Memory-mapped files

Import [`std.io.filesystem`](io/filesystem/file.jvav) on Linux, macOS or Windows with the native LLVM backend. Use `file.open(path)` to open a regular file. The call returns a usable `mapped_file` or throws a `file_error`. Empty files open successfully.

`file.open` and `file.map` return a `mapped_file` that owns the mapping. Its `bytes` field is a `span<byte>` that you can index and slice without a separate read buffer. Writes use copy-on-write and disappear when the mapping is released. Use `file.open_write` for a shared writable mapping. The original namespace functions remain available for existing callers.

```jvav
import std.io.filesystem
import std.io

fun show_first_byte(path: string_view): int {
    val input = try file.open(path)
    val bytes = input.bytes
    if (bytes.length != 0 && !println(bytes[0])) return 1
    return 0
}

fun main(): int {
    try {
        return show_first_byte("data.bin")
    } catch (file_error.not_found) {
        return 2
    } catch (reason: file_error) {
        return 3
    }
}
```

The prefix `try` makes propagation explicit. A call without that prefix also propagates exceptions. Use `try { … } catch` to handle them locally. When linking a native executable, catch all file errors before they leave `main`, as shown above. A throwing Jvav function takes an extra exception pointer that the native startup code does not supply.

Use `file.map(path, policy)` to choose when to request file pages. On Linux and macOS, `file.open` hints that the entire mapping may be needed soon. For sparse access to a large file, choose `file_loading.on_demand` to skip that hint.

| Policy | Linux | macOS | Windows |
| --- | --- | --- | --- |
| `file_loading.automatic` (also `file.open`) | [`MADV_WILLNEED`](https://man7.org/linux/man-pages/man2/madvise.2.html) | [`MADV_WILLNEED`](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/madvise.2.html) | On demand |
| `file_loading.on_demand` | On demand | On demand | On demand |
| `file_loading.preload` | [`MAP_POPULATE`](https://man7.org/linux/man-pages/man2/mmap.2.html) and `MADV_WILLNEED` | `MADV_WILLNEED` | [`PrefetchVirtualMemory`](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-prefetchvirtualmemory) when available |

On demand leaves paging to the OS. An access can fault in a page, and the OS may use cached data or read ahead. Preloading is a hint and does not pin pages. A failed hint leaves a successful mapping usable. On Windows, [copy-on-write views](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-mapviewoffile) charge commit for the full view even when pages load on demand.

- Supply a nonempty UTF-8 path without embedded zeros. Native path limits apply. File operations report opening failures through `file_error`. Its members include `invalid_path`, `not_found`, `access_denied`, `not_regular`, `too_large`, `open_failed`, `mapping_failed` and `already_exists`.
- The file owns the mapping through RAII. Copies share ownership. The last reference releases the mapping automatically, including on early return, loop exit and exception propagation. Returning the file transfers a reference to the caller. As with object storage, failure to unmap stops execution.
- `bytes`, its subspans and pointers refer to the mapped storage. Keep a named `val` file alive while using them. To keep the data beyond this scope, return the file or copy the needed bytes. Keep the underlying file stable while mapped. Truncation or a storage error can cause a fault during access after a successful open.

### Writing and appending

Use `file.open_write(name)` to edit an existing file in place or `file.create(name, size)` to create a new file of exactly `size` bytes. Both return a shared writable mapping. The operating system schedules writeback. Call `flush()` when you need to wait for synchronization and handle errors. The last owner releases the mapping automatically.

The `writable_file` owns the mapping and has no cursor. Wrap `mapped.bytes` in `memory_buffer` to write sequentially from byte zero. Keep the mapping alive for as long as any buffer uses it. Call `seek(offset)` on the buffer to create a second view with its own positions.

```jvav
import std.io
import std.io.buffer
import std.io.filesystem

fun write_record(name: string_view) {
    val mapped = file.create(name, 6)
    val header = memory_buffer(mapped.bytes)
    val body = header.seek(1)
    body.append("abc")
    header.print(5)
    body.println("d")
    mapped.flush()
}
```

The result is `5abcd\n`. Filling the header leaves `body.position` at 4. Direct edits through `mapped.bytes` also leave both positions unchanged. Separate views can overwrite the same bytes if their writes overlap. Assigning a buffer to a second variable shares its positions.

When you know the exact number of bytes to append, `file.append(name, size)` extends the file immediately and maps the new range. It creates a missing file. The same operations are available on a `path` from `std.io.filesystem`.

```jvav
import std.io
import std.io.buffer
import std.io.filesystem

fun append_record(log: path) {
    val mapped = log.append(6)
    val out = memory_buffer(mapped.bytes)
    mapped.bytes[0] = 1
    out.advance(1)
    out.append("id=").println(7)
    mapped.flush()
}
```

`bytes` covers the whole range, including bytes already written. `writable` starts at the current `position`. The example fills one byte directly and advances past it. The stream advances automatically for `write`, `append`, `print` and `println`. Copies share the position. An append past the end throws `buffer_error.overflow`. A shorter write leaves the unused part of the reservation in the file. Use one writer and keep the file size stable while mapped. A competing mapped append can fail to open or acquire the lock.

For an unknown length, `file.append(name)` opens an ordinary stream at the file end. The system handles the append position for each write. The file grows only as bytes are written. Check the result of `println` for write failures and `close()` for late errors. To batch consecutive writes, use `val out = buffered_output(stream)` from `std.io.buffer`. Check `out.flush()` before closing the stream. A failed flush retains only the unsent suffix for retry.

```jvav
fun log_count(log: path, count: int): bool {
    val out = log.append()
    val ok = out.append("count=").println(count)
    return out.close() == 0 && ok
}
```

## FAT16 and bootable ISO images

Use [`std.image.fat`](image/fat.jvav) and [`std.image.iso`](image/iso.jvav) to create images in memory. The format writers take byte spans and have no dependency on Lakers. The optional [build adapters](build/images.jvav) open compiler outputs and write the final disc on the host.

```jvav
import std.image
import std.image.fat
import std.image.iso
import std.memory

fun boot_disc(efi: span<byte>): image_buffer {
    val volume = fat16()
    try volume.add("EFI/BOOT/BOOTX64.EFI", efi)
    return try uefi_iso9660(volume.image.bytes)
}
```

`fat16()` creates a zero-filled 8 MiB volume. `add` copies a file and creates any missing parent directories. Relative paths use slashes and 8.3 components consisting of ASCII letters, digits, hyphens or underscores. Names are converted to uppercase. The root holds 512 entries and subdirectories hold 30 each. A failed insertion can leave newly created parent directories behind.

`uefi_iso9660` copies one FAT volume into an ISO with an EFI no-emulation boot catalog. The volume must occupy 1 to 65535 whole 512-byte sectors. Both writers report unsupported sizes, names, collisions or exhausted space through `image_error`. Keep the returned buffer alive while accessing its `bytes`. These modules currently create images only.

## Generic I/O

Import `std.io` for [scanning](io/scan.jvav), [byte transfers](io/transfer.jvav) and formatted output. Device selection happens at compile time. For example, the same scan can read a pair of integers from standard input, a TCP socket or a file cursor.

```jvav
import std.io
import std.system

fun add<Input>(input: Input): bool {
    var a = 0
    var b = 0
    if (!try_scan(input, a, b)) return false
    return println(a + b)
}

fun main(): int {
    if (!add(stdin())) return 1
    if (!flush(stdout())) return 1
    return 0
}
```

| Import | Input | Output |
| --- | --- | --- |
| `std.system` | `stdin()` | `stdout()`, `stderr()` |
| `std.network.tcp` | Connected `tcp_socket` | Connected `tcp_socket` |
| `std.io.filesystem` | `reader(mapping)` or a whole mapping for `transmit` | `try file.create(path)` |
| `std.io.buffer` | `memory_buffer(capacity)`, `memory_buffer(bytes)`, `buffered(input)` | `memory_buffer(capacity)`, `memory_buffer(bytes)`, `buffered_output(channel)` |

### Scanning fields and lines

Omit the device to read standard input. `scan(a, b)`, `scan(stdin(), a, b)` and `stdin().scan(a, b)` read the same fields. Import `std.system` only if you name `stdin()` explicitly.

```jvav
import std.io
import std.format.integer

fun main(): int {
    scan(hex(val address: uint64), var length: int)
    println(address, " ", length)
    while (try_scan(val n: int)) {
        println(n)
    }
    return 0
}
```

[Argument declarations](../../docs/lexer.md#declarations-in-call-arguments) bind names only after a successful read. Specify the type of each new field. Existing writable variables can appear in the same call. Use existing variables with `scan_checked` when the error code matters.

Use `scan(val input: string)` to read a required field. It returns `void` on success and throws `scan_error` at the first failure. Use `try_scan` in an `if` or `while` condition to get a Boolean instead. It returns `false` for any failure, including malformed input. Use `scan_checked` to distinguish failures by their integer status.

String and character literals in `scan`, `try_scan` and `scan_checked` match input bytes. Place them before, between or after fields. A writable `string` or `char8` variable still receives a value. The library uses `is_literal` at instantiation time. An ordinary forwarding template preserves that distinction through each argument pack expansion.

```jvav
scan(val a: int, "+", val b: int)
println("=", a + b)
```

Both `12+34` and `12 + 34` supply the same two integers. For a date, use `scan(val year: int, '-', val month: int, '-', val day: int)`. An immediately following literal can terminate a field at its first byte. The scanner then matches the rest exactly, without backtracking. It skips leading ASCII whitespace before a literal unless the literal begins with whitespace. An empty literal consumes nothing. A mismatched byte is consumed and reports invalid input. EOF while matching reports end of input.

Supply distinct writable variables for the fields. Each successful conversion updates its variable immediately. The failed field and later variables retain their original values. A system stream stays locked throughout a scan. Serialize access to other devices yourself.

- Integers accept optional `+` or `-` and default to decimal. Import `std.format.integer` to select a radix. For example, `scan(input, hex(ref address), length)` reads `2a 16` as 42 and 16. Use `bin`, `oct`, `dec` or `hex` with an explicit writable reference. Digits are case-insensitive and take no prefix. Unsigned destinations reject `-`. Range checks cover signed and unsigned 8, 16, 32 and 64-bit types.
- A `string` reads one UTF-8 token. Embedded zeros are preserved. Invalid UTF-8 reports `-3`. Use `lines(input)` to keep spaces or `scan_token` to bound storage.
- `float`, `double` and `bitfloat(N, E)` accept signed decimal numbers with an optional point and an optional `e` or `E` exponent. For example, `scan(val x: bitfloat(37, 9), val y: bitfloat(128))` accepts `.75 +1.2e3`. The significand needs at least one digit, as does the exponent after its optional sign. Hexadecimal floats are rejected.
- [Decimal input](text/decimal_input.jvav) rounds directly to the destination precision, with ties to even. Overflow reports `-4`. Underflow can produce a subnormal or signed zero. The scanner supports the full exponent range of each `bitfloat` type. It keeps short fields inline and grows the digit buffer for long significands. If a scaled approximation straddles a rounding boundary, it uses the actual exponent to size the exact conversion. A recoverable allocation failure reports `-1` and leaves the field unchanged.
- Software `bitfloat` formats also accept `NaN` and `Infinity` with an optional sign, matching [floating-point output](#floating-point-output). These spellings are case-sensitive. The native types `float` and `double`, including their `bitfloat(32)` and `bitfloat(64)` aliases, continue to reject nonfinite inputs.
- Booleans accept `true`, `false`, `1` or `0`. A `char8` reads one non-whitespace byte.
- Scanning skips leading ASCII whitespace. Without literal separators, scans other than `char8` consume one complete token and its first terminating whitespace byte, including on malformed input or overflow. EOF also terminates a nonempty token. On a live TCP connection send a delimiter or end the write side so the reader can finish the token.
- `scan_token(input, dst)` stores one token in a writable `span<byte>`. `read_line(input, dst)` keeps spaces and empty lines, removes LF or CRLF and accepts a final line without a newline. Neither appends a zero byte. An oversized field fills the destination and consumes the rest of the field.

| Status | Meaning | Exception from `scan` |
| --- | --- | --- |
| 0 | Success | None |
| −1 | I/O failure, invalid device state or unavailable conversion storage | `scan_error.read_failed` |
| −2 | EOF before the next field or a required byte count | `scan_error.end_of_input` |
| −3 | Malformed token | `scan_error.invalid_input` |
| −4 | Numeric overflow | `scan_error.overflow` |
| −5 | Insufficient destination capacity | Only applies to bounded byte reads |

Use [`buffered(input)`](io/buffer.jvav) for repeated scans on a socket. The reader fetches up to 4096 bytes at a time. Keep using that reader for subsequent scans, binary reads and transfers so that unread bytes remain available. It does not close the original input. Direct socket scans request one byte at a time to avoid consuming the next field.

For example, a peer can send `println(client, 42, " ", true)`. The LF terminates the second field while the connection stays open. With `print`, pass the character `'\n'` as the delimiter. The [string literal](../../docs/lexer.md) `"\n"` sends the letter `n`.

```jvav
import std.io
import std.io.buffer
import std.network.tcp

fun echo_records(client: tcp_socket): int {
    val input = buffered(client)
    var id = 0
    var enabled = false
    while (true) {
        val status = scan_checked(input, id, enabled)
        if (status != 0) return status
        if (!println(client, id, " ", enabled)) return -1
    }
}
```

### Explicit output buffering

Use [`buffered_output(channel)`](io/buffer.jvav) for a sequence of writes to a writable system stream, file, socket or other output device. Each writer owns a 128 KiB buffer. An optional second argument sets its capacity in bytes, with a minimum of one byte. The writer accepts `print`, `println` and byte transfers. A full buffer flushes automatically. Newlines stay buffered even on a terminal.

```jvav
import std.io
import std.io.buffer
import std.system

fun main(): int {
    val out = buffered_output(stdout())
    for (var i: int = 0; i < 1000000; i += 1) {
        if (!println(out, i)) return 1
    }
    if (!out.flush()) return 1
}
```

On Darwin and Linux AArch64, `-O3` can use the [library's batch implementation](io/decimal_arm64.jvav) for this loop. The [specialization contract](../../docs/llvm.md#library-defined-loop-specialization) preserves the order of writes and the iteration that reports a failure.

For a system stream, writes that fit in the private buffer take no stream lock. When the buffer fills or you call `out.flush()`, the writer locks the stream, flushes any earlier shared output and sends the private bytes directly to the device. For other devices, the writer calls `write_some` until the buffer is empty or a write fails. Copies share the same pending bytes. Serialize access to the writer and check `out.flush()` before switching writers, closing the device or dropping the last reference. Flushing the underlying stream alone cannot send private bytes.

If `out.flush()` fails, retry it to send the remaining suffix. A failed `print` or `println` may already have sent or buffered part of the record. Repeating the whole call can duplicate that prefix.

### Memory and file streams

`input.tie(output)` flushes only before a device read. A buffered reader shares its existing cache with the adapter. `lines(input)` produces owning UTF-8 strings, strips LF and CRLF and preserves an unterminated last line. `chunks(input, size)` refers to the cursor's reusable byte storage until the next advance. Use `copy_of(chunk)` to retain a block.

`read`, `read_at_least`, `read_exactly` and `write` accept a `byte[]` directly and throw on failure. `write_cursor(bytes)` tracks accepted bytes across retries. Copies share progress. Retry only when the destination protocol permits it. For async operations import `std.concurrency.async` and `std.memory.buffer`. Pass a `byte[]` to `read_async` or `write_async` and keep its contents exclusively available until completion. A write from a non-owning span or cursor copies the requested bytes before returning. Await a cursor write before reusing the cursor.

`memory_buffer(capacity)` creates a `byte_buffer` with the requested initial capacity in bytes. Writes grow the buffer automatically. Use `reserve(n)` to make room for at least `n` bytes in total. The buffer keeps earlier allocations alive until its last owner goes away. Fetch `bytes` again after growth to see subsequent writes. Formatted writes return a success flag.

`memory_buffer(bytes)` wraps a `byte[]` or writable `span<byte>` as a fixed-capacity `byte_buffer_view`. Both positions start at zero. The view retains an array passed directly. For a span, keep its owner alive while using the view or any copy. For example, writes to `memory_buffer(f.bytes)` stay private to the mapping returned by `file.open`.

On a fixed view, `position` equals `size`. Calling `out.seek(offset)` creates a new view of the same storage with `cursor` at zero and `position` at the absolute byte offset. This makes the preceding bytes readable in the new view. The original positions stay unchanged. Seeking to the end is valid. Seeking beyond the end throws `buffer_error.overflow`. After writing directly to `out.writable`, use `out.advance(count)` to include those bytes in the readable prefix.

On a fixed view, `print` and `println` return the number of bytes appended as a `usize`, including LF for `println`. If the whole write cannot fit, they throw `buffer_error.overflow` before writing any part of it. The same capacity rule applies to each `write_some` call. Formatting failure raises `stream_error.write_failed`. Use a typed handler for overflow alone. Use `try?` with `?:` to handle any catchable failure. A successful empty print yields a present zero.

For both kinds of memory buffer, writes append and reads advance a separate cursor. `rewind()` resets only the cursor and `clear()` resets both positions. Copies share state. Keep the buffer alive while using its `bytes` span. Only the prefix of length `size` holds published data.

```jvav
import std.io
import std.io.buffer
import std.memory

fun write_header(bytes: byte[], version: int): bool {
    val output = memory_buffer(bytes)
    try {
        output.println("version=", version)
    } catch (buffer_error.overflow) {
        return false
    }
    return true
}

fun write_line(region: span<byte>, text: string_view): usize {
    val output = memory_buffer(region)
    return (try? println(output, text)) ?: 0
}
```

To wrap part of a [writable mapping](#writing-and-appending) in a separate buffer, pass a subspan of `mapped.bytes`. This buffer has its own positions.

```jvav
import std.io
import std.io.buffer
import std.io.filesystem

fun overwrite_header(path: string_view, version: int): usize {
    val mapped = file.open_write(path)
    val output = memory_buffer(mapped.bytes)
    return output.println("version=", version)
}
```

The mapping covers the file's existing length. Set the size before mapping a new file, for example with `random_file.truncate`. Never truncate a live mapping. Writing fewer bytes leaves the remainder intact.

```jvav
import std.io
import std.io.buffer

fun parse_record(): int {
    val data = memory_buffer(256)
    if (!println(data, 42, " ", true)) return -1
    var id = 0
    var enabled = false
    if (!try_scan(data, id, enabled)) return -1
    if (enabled) return id
    return 0
}
```

Each `reader(mapping)` has an independent position and retains its file. To save data, `file.create(path)` creates a new, unbuffered output file and throws `file_error.already_exists` if the path already exists. Print or transfer bytes to it, then check `close()` for late errors. Copies share the same descriptor. The last owner closes it if needed. Closing does not guarantee durable storage. A failed transfer can leave a partial file.

### Transferring bytes

The destination comes first, as in `fast_io`. `transmit(output, input)` copies the initial `input.remaining()` bytes. Use `transmit_to_end(output, input)` to copy until EOF. `transmit_at_most(output, input, n)` also stops at a byte limit. Passing a mapped file directly sends the whole mapping from byte zero without an intermediate copy. Use a reader for a persistent position. `transmit_exactly(output, input, count)` stops after exactly `count` bytes or reports early EOF. Use it for a length-prefixed message on a connection that stays open.

```jvav
import std.io
import std.io.filesystem
import std.network.tcp

fun save_message(client: tcp_socket, path: string_view, length: uint64): int {
    val out = try file.create(path)
    val result = transmit_exactly(out, client, length)
    val closed = out.close()
    if (result.error != 0) return result.error
    return closed
}
```

The result's `bytes` counts bytes accepted by the destination, including buffered output. Check `error` separately. Positive codes come from the underlying device. Transfers neither flush nor close devices. Flush a buffered system output explicitly. Use distinct input and output storage.

The default loop uses a 16 KiB stack buffer. If a write fails, the input can have advanced by `pending` more bytes than the destination accepted. For recovery on a nonseekable input, use `transmit_buffered(output, input, scratch)` with a nonempty writable byte span disjoint from both devices. The unsent bytes remain in `scratch.subspan(result.offset, result.pending)`. Send that range before continuing. The default loop's scratch storage expires at return.

Both `transmit_buffered(output, input, scratch)` and `await transmit_buffered_async(output, input, scratch)` accept a nonempty `byte[]` and return a `transmit_result`. On a device error, `bytes` counts the accepted prefix and `scratch.bytes.subspan(result.offset, result.pending)` holds the unsent suffix. Keep the array exclusive through completion and drain the suffix before reusing it. The asynchronous transfers without a scratch argument return a byte count and throw on failure.

For individual operations, `read_some` and `read_exact` take a writable `span<byte>`. `write_some` and `write_all` take a `span<view byte>`. Each returns an `io_result` containing `bytes` and `error`. Short transfers are valid. For a nonempty read, zero bytes and zero error mean EOF. Implement `read_some(dst)` or `write_some(src)` on a device class with these signatures to use the generic algorithms. Keep the spans valid only for the call, return at most the requested length and report the accepted prefix even on failure. Scanners require nonthrowing reads.

When declaring an `input_stream` or `output_stream` implementation, match the interface parameter exactly. Use `read_some(dst: span<byte>)` or `write_some(src: span<view byte>)`. Existing `uint8` spans can still be passed as arguments. The conversion applies to values and leaves the declared signatures distinct.

### Writing several byte ranges

Use [`scatter_write_all`](io/scatter.jvav) to write the supplied ranges in order without joining them in a temporary string. Keep the ranges alive and separate from the destination's writable storage for the whole call.

```jvav
import std.io
import std.memory
import std.system

fun write_pair(channel: stream, first: string_view, second: string_view): io_scatter_status {
    val parts: io_scatter[2] = { io_scatter(first.as_bytes()), io_scatter(second.as_bytes()) }
    return scatter_write_all(channel, span<view io_scatter>(parts))
}
```

`scatter_write_some` stops after the first transfer that accepts any caller bytes. `scatter_write_all` continues until completion or failure. Both skip empty ranges. Check `error` even when all bytes were accepted. The zero-based `position` names the first unfinished range and `offset` counts bytes already accepted in it. When `position == parts.length`, no bytes remain. To retry, start at `offset` in that range and then submit the remaining ranges in order.

A system stream holds its lock across all batches. Pending output goes first and does not count toward the returned cursor. An empty request leaves pending output alone. Use `scatter_write_some_nolock` or `scatter_write_all_nolock` while holding the lock yourself. On Linux and macOS, `writev` submits up to 16 ranges at once. Windows and provider streams advance one range at a time. Other output devices use their `write_some` operation.

## System streams and integer formatting

Use [`std.system`](system/streams.jvav) to obtain a stream and [`std.io`](io/io.jvav) for input, output and flushing. [`std.format.integer`](format/print.jvav) supplies formatting objects for native printing.

```jvav
import std.system
import std.io
import std.format.integer

fun print_count(count: int): bool {
    val output = stdout()
    if (!println(output, "count = ", count, " (0x", hex(count), ')')) return false
    return flush(output)
}
```

`stdin()`, `stdout()` and `stderr()` return non-owning `stream` objects. Each channel owns its lock and buffering state. Repeated calls and copies refer to the same channel. The system owns its lifetime. A program cannot manufacture a stream from an integer or close a standard handle through this API.

### Printing a sequence of values

`print(items...)` writes to standard output. Pass a `stream` first to select another destination, as in `println(stderr(), "error ", code)`. Each argument is evaluated once. The compiler expands the parameter pack in order and selects a printer for each static type. There are no implicit separators or format strings. Braces in a string are ordinary text.

`print()` succeeds without writing bytes. `println()` writes one LF. With values, `println` appends LF only if all values succeeded. One lock covers the whole sequence, including the LF and any automatic flushes. On failure the operation releases the lock and returns `false`. Earlier bytes may already have been delivered or buffered. Retrying the whole call can duplicate that prefix.

| Value | Output |
| --- | --- |
| Signed and unsigned integers, including `bitint(N)` and `ubitint(N)` at every width supported by the target | Decimal digits with a leading minus sign for negative values |
| `float`, `double`, `bitfloat(N, E)` on native targets | Shortest round-trip significand, with a choice of plain or scientific notation |
| `bool` | `true` or `false` |
| Enum value or concrete data enum case | The case identifier alone, such as `data` for `cache_kind.data`. Payloads are omitted. |
| `char` or `char8` | One byte, including zero. Use `byte` or `uint8` to print its numeric value. |
| `char16` or `char32` | One Unicode scalar encoded as UTF-8. A lone surrogate or an out-of-range value fails. |
| `string`, `string_view` and their UTF-16 and UTF-32 variants | UTF-8 bytes, preserving embedded zeros. UTF-16 surrogate pairs are decoded together. |
| `integer_format` | Digits in the requested base |

Pass wide integers directly to `print` or `println` to preserve all their digits. For example, `println((ubitint(129))1 << 128)` writes `340282366920938463463374607431768211456` followed by LF. The explicit base manipulators such as `dec` and `hex` take `int64`.

### Floating-point output

On native targets, `print`, `println` and `format` use the [same decimal conversion](io/floating.jvav) for `float`, `double` and `bitfloat(N, E)`. By default they choose the shortest decimal significand that reads back to the original value at its declared precision.

For a nonzero finite value, let `e` be the exponent of the resulting decimal in normalized scientific notation. When `-4 ≤ e < 16`, the output uses plain notation and keeps `.0` on whole numbers such as `1000.0`. Outside that range, scientific notation uses a lowercase `e`, an explicit sign and at least two exponent digits, as in `1e-05` and `1e+16`. Zeros print as `0.0` and `-0.0`. Nonfinite values print as `Infinity`, `-Infinity` and `NaN`.

Use `fixed(x, places)` or `scientific(x, places)` from `std.io` to choose the number of digits after the point. The count must be nonnegative. Both round the original binary value to nearest with ties to even, then pad with zeros. Omit the count in `scientific(x)` to keep the shortest round-trip significand.

```jvav
val x = 1.125 as bitfloat(37, 9)
println(x)                       // 1.125
println(fixed(x, 2))             // 1.12
println(scientific(x, 4))        // 1.1250e+00
```

All supported exponent widths use the same rounding rules. Large fixed-point results and difficult rounding cases can require temporary storage proportional to the actual exponent. If that storage is unavailable, `print` and `println` return `false` and `format` follows its usual printer failure path (`fastfail`). WebAssembly standard output keeps its host-provided `float` and `double` formatting.

### Adding a printer

Implement [`std.io.formattable`](io/io.jvav) for a type that should work with `format`, `print`, `println` and buffers. Declaring the interface on the type lets the compiler check the method signature before any call uses it.

```jvav
import std.io

struct point(val x: int, val y: int) : formattable {
    view fun format_to<Output: output_buffer>(out: Output) {
        out.print('(', x)
        out.print(", ", y, ')')
    }
}

val label = format("position = ", point(10, 20))
```

The two writes share the destination and produce `position = (10, 20)` with the prefix supplied by `format`. Each nested value uses its own printer. Keep `out` inside the method and use its `print` operation. Calling the locking printer on the same stream can deadlock. If a write fails, later writes through this output are ignored. The enclosing operation handles the error. Only `println` adds a final newline.

For a third-party type, put an extension block in your own namespace. This example assumes `geometry.point` has public fields and no `format_to` member.

```jvav
namespace display

import geometry
import std.io

extension point : formattable {
    override view fun format_to<Output: output_buffer>(out: Output) {
        out.print('(', this.x, ", ", this.y, ')')
    }
}
```

Include the extension source in the compilation. The compiler checks that `override` satisfies a listed interface requirement. A block may list multiple structural interfaces or omit the list to group ordinary extensions. For a generic type, `extension box<T> : formattable where T is formattable` limits the implementation to printable elements.

You can also define `view fun point.format_to<Output: output_buffer>(out: Output)` directly in the receiver's namespace for implicit matching. See [paths](io/filesystem/print.extension.jvav), [time values](time/print.extension.jvav) and [terminal text](io/terminal.jvav).

Existing `print_one_nolock` and `print_value_nolock` specializations take priority for their specific destinations. The default enum printer applies when no custom printer matches. For example, a custom printer can display `D` while `cache_kind.data.name` still yields `"data"`.

### Customizing output by argument-dependent lookup

For types without `formattable`, define free functions in the type's namespace. The printer finds them by argument-dependent lookup (ADL). Use `print_to` to compose existing printers.

```jvav
namespace geometry

import std.io

struct point(val x: int, val y: int)

fun print_to<Output: output_buffer>(out: Output, p: view point) {
    out.print("(", p.x, ", ", p.y, ")")
}

struct rect(val min: point, val max: point) : formattable {
    view fun format_to<Output: output_buffer>(out: Output) {
        out.print("[", this.min, ", ", this.max, "]")
    }
}
```

Optimized native builds can reserve space for a whole record when the formatter only calls `out.print` with literals and stored fields. This works recursively across `format_to` and `print_to`. The example needs at most 26 bytes per point and 56 per rectangle. Strings contribute their actual UTF-8 byte length. The printer can also count the exact bytes when a conservative bound exceeds the available space.

Keep each formatter independent of the concrete output type. A getter, another function call, a branch or a field without a known bound keeps the ordinary single-pass path. A size check never runs an arbitrary user callback. Destination-specific specializations, `formattable`, `print_scatter` and the explicit reserve pair take priority over `print_to`.

A type that already has text can return a borrowed UTF-8 view with `print_scatter`. The text must stay valid until the printer consumes it. For custom byte encoding, provide both reserve functions.

```jvav
namespace display

import std.memory

struct status(val ready: bool)
inline fun print_scatter(value: view status): string_view = value.ready ? "ready" : "busy"

struct percentage(val full: bool)
inline fun print_reserve_size(value: view percentage): usize = 4
inline fun print_reserve_define(dst: span<byte>, value: view percentage): usize {
    val text = value.full ? "100%" : "0%"
    val bytes = text.as_bytes()
    for (var i: usize = 0; i < bytes.length; i += 1) dst[i] = bytes[i]
    return bytes.length
}
```

`print_scatter` takes priority over the reserve pair. `print_reserve_size` gives an upper bound in bytes. `print_reserve_define` receives that much temporary space and returns the number of UTF-8 bytes written, excluding any terminator. Do not retain the span or acquire the same stream lock. A thrown exception or a count above the bound fails the print operation. The printer never calls the formatter a second time to handle a full destination buffer. Up to 256 bytes of scratch space fit on the stack. Larger bounds require an allocation.

### Printing without a string

`bin`, `oct`, `dec` and `hex` return an `integer_format` value containing an `int64` and a base. Use `integer_format(value, base)` for other bases from 2 to 16. An invalid base fails before writing that item. Output uses lowercase digits, a leading minus sign for negative values and no prefix.

Buffered output reserves a writable `span<byte>` under the stream lock. If the request fits in an empty buffer but exceeds the remaining space, the writer flushes first and checks the new position before taking the slice. Larger requests use successive slices. The cursor advances only after bytes have been written. A full buffer or a line-buffered newline triggers a flush after that advance.

The integer printer computes the length and uses `format_into` to fill a slice directly in the stream buffer. UTF-8 text that fits copies directly into the buffer. On a fully buffered stream, text that fills or exceeds the remaining space goes to the device together with the pending prefix. A single UTF-8 argument to `println` includes the LF in that decision. Line-buffered output still flushes at each LF. Unbuffered streams write the supplied UTF-8 bytes directly and use bounded stack storage for integer conversion. The built-in printers allocate no intermediate Jvav strings. `write_int` uses the decimal formatter. The existing `std.format` module still returns strings for callers that need them.

### Reading, writing and retrying

- `read_byte(stream)` returns 0 through 255 for a byte, −1 for EOF and −2 for failure. `read(stream, dst, count)` returns a possibly short byte count, zero at EOF or for a zero-byte request, and −1 on failure.
- `write_byte(stream, value)`, `write_int(stream, value)`, `print`, `println` and `flush(stream)` return a success flag. Failure may follow a partial write. Flush explicitly before exit when output matters. The result of `flush` is `nodiscard`. Use `discard flush(stream)` only when losing buffered output is acceptable. A successful flush transfers pending bytes to the device and makes no durability guarantee.
- `write(stream, data, count, accepted)` records the accepted prefix, including bytes still pending in the buffer, through a separate writable `usize*`. On failure resume after that prefix. If the whole input was accepted, retry only the flush. A failed flush keeps only the unsent suffix.
- Bulk reads and writes require proof of the pointer ranges. Supply separate readable or writable storage of at least `count` bytes, disjoint from the stream and the counter. The data pointer can be null for zero bytes. The accepted counter must always be valid.

Each locking operation holds the stream lock while it accesses the stream. The compiler may [retain the lock](../../docs/llvm.md#lock-retention) across adjacent calls, even at `-O0`. Other threads may still write between calls. To guarantee exclusive access for a whole batch, keep the stream in a named local and lock it explicitly. `lock_stream` establishes `__exclusive(channel)` on return, so the compiler can check calls to the `_nolock` functions directly. Bulk transfers still need valid pointer ranges. Release the lock on every exit, including failure. The spin lock is nonrecursive. Read and write callbacks must never reenter the same stream.

```jvav
fun print_pair(channel: stream, x: int, y: int): bool {
    lock_stream(channel)
    val ok = print_nolock(channel, x, ", ") && println_nolock(channel, y)
    unlock_stream(channel)
    return ok
}
```

After `unlock_stream`, the caller no longer holds the stream. Use the same handle or a tracked copy throughout the batch. Two independent calls to a stream getter need not be recognized as the same handle.

### Platform providers

The [hosted channel state](io/device.jvav) lives in Jvav static storage. Standard input has a 4 KiB buffer and standard output has a 128 KiB buffer. Standard error is unbuffered. At startup the native implementation checks whether standard output is a terminal. A terminal uses line buffering, so LF triggers a flush. Files, pipes and other destinations use full buffering. Both modes send pending bytes when the buffer fills.

When native `main` returns normally, the hosted implementation [flushes pending standard output](io/hosted.jvav) without changing the return value. Use an explicit, checked `flush(stdout())` before waiting for a reply on a pipe, displaying a prompt without LF or returning a status that depends on successful delivery. A trap skips cleanup. Applications that supply their own entry point or stream provider manage their own final flush.

- On Linux and macOS for x86-64 and ARM64, [POSIX transfers](detail/os/io/posix.jvav) use descriptors 0, 1 and 2 with `__syscall3`. [Target files](system/posix/) supply the call numbers as `syscall_number`. The descriptor type is `file_descriptor`. Interrupted calls retry on EINTR. The process retains its signal policy, including SIGPIPE. The Darwin implementation depends on the [kernel ABI](https://github.com/apple-oss-distributions/xnu/blob/main/libsyscall/custom/SYS.h).
- On Windows, [the device layer](detail/os/io/windows.jvav) uses [GetStdHandle](https://learn.microsoft.com/en-us/windows/console/getstdhandle) and [GetConsoleMode](https://learn.microsoft.com/en-us/windows/console/getconsolemode) at startup. It transfers bytes through [ReadFile](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-readfile) and [WriteFile](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-writefile).
- Other targets and builds configured with `MAMBA_USE_STREAM_PROVIDER=ON` use the [provider pointer alias](system/provider.jvav) and [device implementation](io/provider.jvav). A freestanding board can implement the three getters in [stream.h](system/stream.h). The provider owns stable stream objects, storage and synchronous callbacks.

The hosted `stream` is an enum. The provider ABI uses a pointer-sized handle. Recompile callers and callees together when switching implementations. Dynamic strings, managed arrays and classes share the Jvav heap.

## Building strings

Use [`format(items...)`](io/strings.jvav) with the same values and literal text as `print`. For known byte counts, including strings and formatted integers, it allocates the result once. Custom printers can fall back to buffered output. Output must be valid UTF-8. A failed buffer write returns false. `format` fails fast on invalid output.

```jvav
val label = format("id=0x", hex(42))
val report = build_string {
    this.println(label)
    this.print("done")
}
```

A `string_buffer` supports `print`, `println`, `reserve(bytes)`, `clear()` and `take()`. Copies share the mutable buffer. Synchronize concurrent access externally. `view()` returns a stable owning string, sharing storage when the buffer is full. `to_string()` copies the text. `take()` resets the buffer and transfers the storage when possible.

## Logging

Import `std.io` and [`std.io.logging`](io/logging.jvav). Use `println(log.info, "ready")` for the default logger. A custom prefix runs once per enabled record. Its receiver provides the name, uppercase level and a timestamp read on first use. Filtering skips the prefix and output. Ordinary arguments are still evaluated before the call.

```jvav
val output = string_buffer()
val network = logger(name: "network", output: output, level: log_level.info) {
    this.print("[", level, "] [", name, "] ")
}
discard println(network.info, "port=", 8080)
```

## Terminal output and input

Import `std.io` and [`std.io.terminal`](io/terminal.jvav) on desktop targets. Use `println("Error".red.bold)` or `println("Ready".rgb(32, 220, 80))`. Standard output and error are checked independently. Redirection and string construction preserve the plain text. Windows styling requires a console with virtual terminal processing enabled.

`terminal.move_cursor(column, row)` uses one-based coordinates. Keep the guards from `terminal.alternate_screen()` and `terminal.hide_cursor()` alive for the scope. Call `close()` explicitly to observe a failed restore. `terminal.read_key(echo: false)` reads one Unicode scalar and restores the input mode on exit. Use `terminal.read_key_event()` for navigation keys, function keys and modifiers. POSIX waits up to `escape_timeout_ms` (35 by default) between escape sequence bytes. Windows reports the console repeat count. The terminal may encode different chords identically.

## CSV

Import [`std.serialization.csv`](serialization/csv.jvav) directly. Projects moving from the former `csv` package can keep calling `parse_csv(text)` after changing the import and removing the package dependency.

```jvav
import std.serialization.csv
import std.io

struct user(val name: string, [csv_field(name: "Age")] val age: int)

fun main() {
    val text = "Age,name\n42,\"Ada, A.\"\n"
    val rows = csv.parse(text)
    println(rows[1][1])
    val users = csv.decode<user>(text)
    println(users[0].age)
    print(csv.encode(users))
}
```

`csv.parse` returns owned UTF-8 strings, keeps the header and permits rows of different widths. Empty input has no rows. A blank line has one empty field. Writers quote a lone empty field as `""` so readers that skip blank lines retain it. A final delimiter adds an empty field. Quoted fields preserve embedded CR and LF. Double the quote to include it in a quoted field.

`csv.decode<T>` matches public record fields to the first row by name, in any column order. Use `[csv_field(name: "…")]` to change a column name. Extra columns are ignored. Each data row must have the header's width. Missing columns may use trailing constructor defaults. Fields can be strings, booleans (`true` or `false`), integers up to 64 bits, finite `float` or `double` values, or their optional forms. Empty fields decode to null for optional fields, including an empty optional string.

Use `csv.reader(input)` for a stream. The reader can read ahead, so keep using the same instance. Iterate it directly for raw rows or call `records<T>()` once to consume the next row as a header. The following example copies one logical record at a time from TSV to CSV.

```jvav
fun convert<Input, Output>(input: Input, output: Output) {
    val reader = csv.reader(input, csv_options(delimiter: '\t'))
    for (row in reader) csv.write_row(output, row)
}
```

`csv.encode(rows)` returns a string. `csv.write(output, rows)` writes a table and `csv.write_row(output, row)` writes one string row. Typed tables include a header in declaration order. Writers terminate every record with CRLF. Use `csv_options(crlf: false)` for LF. Choose distinct ASCII delimiter and quote characters. Set `escape` to prefix quotes and the escape character inside quoted fields. Streams remain open and callers control flushing.

Malformed quoting, duplicate header names during mapping, mismatched widths and invalid values raise `csv_error`. Invalid UTF-8 raises `encoding_error.invalid_unicode`. Stream failures propagate as `stream_error`. Discard the reader after a failure.

## JSON

Import [`std.serialization.json`](serialization/json.jvav). Build a tree once, inspect a subtree or pass the result to a printer.

```jvav
val root = json.object {
    array("users") {
        object { field("name", "Ada") }
    }
}
val name = root.array("users").object(0).get<string>("name")
```

Import `std.serialization.binary` for `binary.encode(value)`, `binary.decode<T>(bytes)`, `binary.write(output, value)` and `binary.read<T>(input)`. Integer fields use their declared width and default to little-endian. Pass `endian: endian.big` for big-endian. Records have no padding or outer length. Floating-point values preserve their bit representation. A `bitfloat(N, E)` takes ⌈N/8⌉ bytes in the selected order. Unused high bits in the most significant byte must be zero, even when that byte comes last. Strings carry a ULEB128 byte count and vectors carry a ULEB128 element count. A fixed array has no prefix. Decode one with `binary.decode_into(bytes, span<uint16>(items))`. A failed decode leaves earlier elements written. Use `binary.encode(varint(n))` and `binary.decode_varint<int>(bytes)` for variable integers. Signed values use ZigZag. `binary.size_of<T>()` gives the compile-time size of fixed records. `binary.size_of(value)` or `binary.encoded_size(value)` counts a specific encoding. `binary.encode_into(storage, value)` writes directly to caller storage.

Use `[binary_field(endian: endian.big)]` on a record to override inherited byte order, and `[binary_field(endian: endian.little)]` on a member to override it again. A nested record can supply its own order. `[binary_field(max_length: 64)]` checks a string's UTF-8 length or a vector's element count on input and output. `[json_field(name: "username", omit_empty: true)]` from `std.serialization` renames a JSON field and omits an empty string on output. Supply a trailing constructor default for omitted input. Each codec ignores the other codec's annotations.

Both decoders accept `limits: decode_limits(...)` from `std.serialization`. Defaults are 16 MiB, 1,048,576 elements and nesting depth 64. Each root has a fresh budget. After a failed stream decode the cursor may be inside a field. End the protocol session.

`json.parse(text)` retains numeric spellings, including fractions and exponents. `json.encode(value)` and `json.decode<T>(text)` support strings, booleans, standard integers up to 64 bits, finite `float` and `double`, nullable values and public records. [Record mapping](serialization/record.jvav) uses constructor parameter order and allows trailing defaults. An explicit null requires a nullable destination. Use dynamic nodes for arrays. Floating-point conversion rounds to the nearest representable value with ties to even. Overflow and attempts to encode infinities or NaNs raise `json_error.overflow`.

Use `root.find_object("options")?.find<int>("retries") ?: 3` for optional fields. `find<T>`, `find_object` and `find_array` return null for a missing key. A wrong type still raises `json_error.wrong_type`. Use `get<T>` for required fields.

Duplicate keys, integer overflow and malformed documents raise errors. For diagnostics, keep a `json_reader(text)` and call its `parse()` or `decode<T>()`. Inspect `position` (a zero-based UTF-8 byte offset) and `path` after a failure.

### Framed binary sessions

Import [`std.serialization.frames`](serialization/frames.jvav) when a protocol uses a ULEB128 payload byte count. Bind the message type and byte order once. Writing ordinary records with `binary.write` leaves out this outer prefix.

```jvav
val reader = frame_reader<request>(input, frame_timeout: seconds(30))
for await (request in reader.messages()) {
    val reply = handle(request)
    await output.write_async(length_prefixed(reply))
}
```

Use `reader.read()` for a single value. The asynchronous result owns the decoded record, available as `(await reader.read_async()).value`. A single read raises `frame_error.end_of_stream` at a clean boundary. Both forms of message iteration stop normally there. An incomplete frame, invalid length, limit violation, decoder failure or expired frame deadline permanently fails the reader. It attempts to close inputs that expose `close()`. The session owner must also stop dispatch and release any other transport handles.

`read_async(timeout: delay, token: token)` can be retried on the same reader. It accounts for a pending device read before reporting an interruption, which may outlast the requested timeout. A second simultaneous read raises `frame_error.busy`. The default 30-second monotonic deadline starts on the first request for each frame and includes time between attempts. It is checked at read boundaries and after decoding.

## Process environment

Import [`std.system`](system/environment.jvav) on desktop targets. `environment.get("MODE")` returns null for a missing variable and an empty string for a present empty value. Synchronize `set` and `remove` with other process-wide environment access. Use `command.env` for child-only changes.

Directory properties and `executable_path` return filesystem paths. `environment.arguments`, `os`, `architecture`, `processor_count` and `process_id` describe the current program and host. `set_exit_code(code)` stores a value for `return environment.exit_code` in `main`. An explicit return value controls the actual exit status.

## Command-line arguments

Use `std.system.command_line` in a hosted LLVM application to read a fresh `vector<string>` of UTF-8 arguments. Index zero is the first argument after the executable name. Empty strings and spaces in an argument are preserved.

```jvav
import std.system.command_line
import std.io

fun main(): int {
    val args = try arguments()
    for (arg in args) println(arg)
    return 0
}
```

Call `arguments()` from `main` or later. [POSIX startup](detail/os/system/arguments_posix.jvav) passes the process arguments to the embedded library. [Windows](detail/os/system/arguments_windows.jvav) uses [CommandLineToArgvW](https://learn.microsoft.com/en-us/windows/win32/api/shellapi/nf-shellapi-commandlinetoargvw) and converts UTF-16 to UTF-8. Invalid text throws `argument_error.invalid_utf8`. An unavailable process argument list throws `argument_error.unavailable`. See the [curl example](../../examples/curl/README.md).

## DNS and TLS

Import [`std.network`](network/README.md) for synchronous and asynchronous HTTP and HTTPS requests, TLS and name resolution on hosted native targets. The default TLS 1.3 profile requires X25519MLKEM768. See [trust configuration and compatibility](network/README.md#reuse-configuration) before choosing a server.

```jvav
import std.network

fun download(host: string_view): string = https(host).get_string()
fun resolve_name(host: string_view): string = try dns.resolve(host)
```

Use `await https(host).get_string_async()` for an asynchronous download or `await url.parse(input).get_async()` for a full response from an absolute URL. Use `http(host)` for plain HTTP, `http_client` for private roots and per-client limits, or `tls_client.connect` for your own application protocol. [Examples and error handling](network/README.md) cover both client and server code.

[`std.network.dns`](network/dns.jvav) encodes an IN A or AAAA query and extracts packed addresses from a matching response. Hosted programs can generate a transaction ID with system entropy and exchange a message over [UDP or TCP](network/dns_hosted.jvav). [`std.network.hostname`](network/hostname.jvav) checks ASCII host names. [`std.network.wire`](network/wire.jvav) provides bounded, network-byte-order cursors and offsets into caller-owned input.

Use [`std.network.tls`](network/tls/README.md) to process TLS records separately from socket I/O. Pass the original service identity to certificate verification even when DNS follows an alias. The [protocol guide](network/tls/README.md#dns) describes buffer lifetimes, state transitions, transport errors and unsupported features.

## Selecting a network interface

Use [network_interface](network/interface.jvav) in `std.network` on macOS, Linux and Windows. `interfaces()` returns snapshots including loopback and inactive interfaces. Look up an exact interface name with `by_name` (the friendly name on Windows), or use `by_index` with a nonzero interface index. Refresh the snapshot after network changes.

```jvav
import std.network
import std.network.udp

val nic = network_interface.by_name(name)
val listener = tcp.listen(ipv4.any(), 0, via: nic)
val client = tcp.connect(remote, 443, local: source, via: nic)
val packets = udp_socket.bind(source, 0, via: nic)
```

TCP destinations accept ports `1..65535`. A listener also accepts zero for system allocation. When the range is unknown, use `try tcp.connect(remote, raw)` or `await (try tcp.connect_async(remote, raw))` to get `network_error.invalid_port` on failure. Validate once with `val port: remote_port = try raw` to reuse the value. A failed range conversion raises `check_failure`.

Pass an `ip_address` as `local` to let the system choose a source port, or an `ip_endpoint` to choose the port too. `tcp.connect_async` accepts the same arguments. `via` applies to every connection attempt following name resolution. DNS still uses the system resolver. A failed binding never retries over the default route. Check `packets.error` before use.

TCP and UDP check the address family and explicit IPv6 zone. The host decides whether the local address can be bound even if the supplied snapshot lacks it. Windows TCP listeners check the current addresses of the selected interface. With `via`, a wildcard requires exactly one address of that family on the selected interface. Specify the local address explicitly if several match.

## Blocking TCP

Import [`std.network.tcp`](network/tcp.jvav) for native, blocking TCP. The API follows the `tcp_connect`, `tcp_listen` and `tcp_accept` naming in `fast_io`. Pass a numeric IPv4 or IPv6 address without brackets, a scope suffix or a port. `tcp_connect` also accepts a `span<view byte>` containing one packed A or AAAA result from `dns_addresses`. Supply the port separately as an `int` in host order. DNS and TLS are separate modules.

Import `std.io` to use [`print` and `println`](io/tcp.extension.jvav) with a connected socket as the first argument. The same calls work with sockets returned by `tcp_accept`. A listener cannot send data.

```jvav
import std.network.tcp
import std.io

fun main(): int {
    val client = tcp_connect("127.0.0.1", 2000)
    if (client.error != 0) return client.error
    val sent = print(client, "Hello ") && println(client, "from Jvav ", 42)
    val closed = client.close()
    if (!sent) return 1
    return closed
}
```

The client sends `Hello from Jvav 42\n`. The [built-in formatting rules](#printing-a-sequence-of-values) apply to all items. `client.print(...)` and `client.println(...)` are equivalent. On an open socket `print(client, "")` succeeds without sending anything, and `println(client)` sends one LF.

Each call uses a 4096-byte stack buffer and sends the remaining bytes before returning success. There is no separate flush. Serialize calls on the same socket. A closed socket, invalid value or send failure returns `false`. A prefix may already have been sent. Use `write_text` or `write_all` when you need a byte count and error code.

The server below accepts one connection on the loopback interface and copies its bytes to standard output. Closing the listener leaves the accepted socket open. TCP delivers a byte stream, so the server keeps reading until EOF. It makes no assumptions about where individual writes end.

```jvav
import std.network.tcp
import std.memory
import std.io
import std.system

fun receive(client: tcp_socket): int {
    var buffer: byte[4096] = {}
    val dst = span<byte>(buffer)
    val output = stdout()
    while (true) {
        val part = client.read_some(dst)
        if (part.error != 0) return part.error
        val count = part.bytes
        if (count == 0) break
        if (count > buffer.length) return -1
        var accepted: usize = 0
        if (!write(output, &buffer[0], count, &accepted)) return -1
    }
    if (!output.flush()) return -1
    return 0
}

fun main(): int {
    val listener = tcp_listen("127.0.0.1", 2000)
    if (listener.error != 0) return listener.error
    val client = tcp_accept(listener)
    val stopped = listener.close()
    if (client.error != 0) return client.error
    val status = receive(client)
    val closed = client.close()
    if (status != 0) return status
    if (stopped != 0) return stopped
    return closed
}
```

Use ports 1–65535 for connections. A listener also accepts port 0 and reports the assigned port in `listener.port`. Use `"::1"` for IPv6 loopback. Wildcard addresses `"0.0.0.0"` and `"::"` listen on all interfaces for their respective address families. An IPv6 listener accepts IPv6 only.

| Operation | Result |
| --- | --- |
| `tcp_connect(address, port)`, `tcp_accept(listener)` | A `tcp_socket`. Check `.error` for the result of acquiring it. |
| `tcp_listen(address, port)` | A `tcp_listener`. Check `.error` before accepting connections. |
| `socket.read_some(dst)` | Fills a prefix of a writable `span<byte>`. With a nonempty buffer, zero bytes and zero error indicate EOF. |
| `socket.write_some(src)` | Sends one prefix of a `span<view byte>`. A successful transfer may be short. |
| `socket.write_all(src)`, `socket.write_text(text)` | Send the entire byte span or string view unless an error occurs. |
| `socket.shutdown_write()` | Ends outgoing data while keeping the read side open. Returns an integer status. |
| `socket.close()`, `listener.close()` | Release the handle and return an integer status. Repeated close after release succeeds. |

Read and write operations return a `tcp_transfer` with `bytes` and `error`. An empty buffer succeeds immediately on an open connection. On a failed write, `bytes` counts the prefix already accepted by the local system. If retrying on the same connection, resume at that offset. A successful send does not confirm receipt by the peer.

Status zero means success. A value of −1 indicates invalid input or a closed handle. Positive values are native OS error codes. The socket and listener `.error` fields record only the initial operation. Check each subsequent result separately.

Copies share the same handle. Use the factory functions to create objects and leave the `handle` field to the library. Serialize access to each object and call `close()` explicitly on every exit path. Dropping the last reference does not close the OS socket. After a close failure, retry only if `is_open()` still returns true.

### Linking TCP programs

Use the hosted LLVM target with the [native socket implementation](network/device.jvav). For example, on Linux or macOS, save either program as `main.jvav` and use a source build with the default output directory.

```sh
build/mamba -c main.jvav -o app.o
clang app.o -o app
```

On Windows, link `Kernel32.lib` and `Ws2_32.lib`. Winsock initialization and cleanup follow socket ownership. The TCP module requires hosted sources and is unavailable with `MAMBA_USE_STREAM_PROVIDER=ON`, JVM or .NET.

## Namespaces and dependencies

`namespace` selects the namespace for the entire file. Multiple files can contribute functions and enums to the same namespace. `import` makes the direct members of a namespace available by short name in that file. Imports do not propagate across files. A function call can use the final component of a directly imported namespace as a qualifier. A receiver, an absolute function path or a matching static member takes priority over this shorthand. The short qualifier must identify a single import.

Top-level `constexpr val` declarations are available through namespace imports. For example, `import std.system.posix` makes `write_number` available as a constant of type `syscall_number`. Expressions that use the value can fold across source files without a call or a global load.

Platform implementations use [conditional compilation](../../docs/lexer.md#conditional-compilation). Put the namespace and imports inside the guard so an inactive file contributes no names or dependencies.

```jvav
#if target.desktop
namespace app.platform

import std.network

fun adapters() = network_interface.interfaces()
#endif
```

`target.desktop` covers Linux, macOS and Windows. `target.mobile` covers Android and iOS. Combine conditions for a narrower implementation, for example `#if target.linux && target.x86_64`, or share an implementation with WebAssembly using `#if target.freestanding || target.wasm`. The compiler and language server select implementations before name resolution. Duplicate declarations within one target still produce errors.

Before analysis, the command-line driver selects bundled sources from imports and explicit global references starting with `::std.`. An explicit input declaring a bundled namespace supplies that entire namespace in place of the embedded copy. This lets you work on the library without rebuilding the compiler after each source edit. Rebuild to refresh the embedded copies. A qualified call without `::` alone does not select a module. Pass project dependencies and experimental machine descriptions explicitly. The C++ `analyze_sources` API continues to use exactly its supplied inputs.

For example, save this file as `publish.jvav`.

```jvav
import std.concurrency.atomic

fun publish_fence() {
    atomic_thread_fence(memory_order.release)
}
```

From the repository root, the compiler selects both [atomic.jvav](concurrency/atomic.jvav) and [intrinsic.jvav](intrinsic/intrinsic.jvav) once.

```sh
build/mamba --emit-llvm publish.jvav -o publish.ll
```

The two files refer to each other's declarations. The first declares the enum and the public wrapper. The second imports the enum and wraps a compiler instruction in an ordinary Jvav function. Neither runs initialization code. Fully qualified references outside directives produce a warning unless prefixed with `::`. `memory_order.release` is ordinary member selection.

Both wrappers use `forceinline`. A call expands in the caller even across files. The [instruction catalog](intrinsic/README.md) lists other targets and distinguishes reference entries from callable functions.

### Memory orders and fences

`atomic_thread_fence(order: memory_order)` evaluates its argument once. `relaxed` emits no fence. `acquire` orders earlier reads before later accesses. `release` orders earlier accesses before later writes. `acquire_release` combines both guarantees. `sequentially_consistent` also participates in the total order of sequentially consistent fences. The function is impure. A fence alone does not make shared variables atomic.

The `__fence` instruction takes an enum with five members in the order shown above. Names starting with `__` are reserved. Use `import std.intrinsic` and `thread_fence(order)` for direct access to the library wrapper. Its namespace and function name are ordinary source names. See the [native](../../docs/llvm.md#memory-orders) and [managed](../../docs/managed.md#memory-orders) guides for target mappings.

## Original functions in the unnamed namespace

To use these functions, pass the corresponding source files explicitly. For example, pass `stdlib/numeric/integer.jvav` alongside a program that uses `std_int_saturating_add`. From a source checkout, use `src/stdlib/numeric/integer.jvav`.

### [ASCII](text/ascii.jvav)

Pass a character code as an `int`. The classification functions return `false` for values outside the inclusive range 0–127. Case conversion leaves all values outside the relevant letter range unchanged.

| Function | Result |
| --- | --- |
| `ascii_is_digit`, `ascii_is_hex_digit` | Whether the code represents a decimal or hexadecimal digit, respectively |
| `ascii_is_upper`, `ascii_is_lower` | Whether the code represents an uppercase or lowercase letter, respectively |
| `ascii_is_alpha`, `ascii_is_alnum` | Whether the code represents a letter, or a letter or digit, respectively |
| `ascii_is_space` | `true` for a space or a code from 9 through 13 |
| `ascii_to_upper`, `ascii_to_lower` | The corresponding uppercase or lowercase character code |
| `ascii_hex_value` | The digit value from 0 through 15, or −1 for an invalid digit |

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

The [native string implementation](detail/text.jvav) manages opaque handles, byte storage, reference counts, concatenation and equality. See [string ownership](../../docs/llvm.md#string-ownership) for the contract.

Keep target-specific operations in a separate namespace so portable modules can be compiled without a host. Register bundled source files in [the library manifest](detail/modules.tsv). The driver follows each file's imports.

For specializations connecting independent modules, use a bundled file ending in `.extension.jvav`. The driver includes it only when its namespace and all its imports are already present after ordinary dependency resolution. For example, importing `std.io` alone does not include the TCP implementation.
