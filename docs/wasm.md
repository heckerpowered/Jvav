# Jvav on WebAssembly

Start with a Jvav function. Use Mamba to write a Wasm module, then call the function from JavaScript. You can also [build Mamba for the browser](#build-the-playground) and compile source without installing a compiler on the visitor's machine.

## Export a function

Save this file as `math.jvav`.

```jvav
pure fun twice(x: int): int = x * 2
```

Compile it with the Mamba CLI from this checkout.

```sh
mamba --emit-wasm math.jvav -o math.wasm
```

The default filename uses the first source file's stem and the `.wasm` extension. Pass `-o -` to send the binary to standard output. A single invocation can take multiple files.

In Node.js, save the following as `math.mjs` next to the module and run `node math.mjs`.

```js
import { readFile } from "node:fs/promises";

const bytes = await readFile(new URL("./math.wasm", import.meta.url));
const { instance } = await WebAssembly.instantiate(bytes);
console.log(instance.exports.twice(21)); // 42
```

In a browser, replace the file read with `await fetch("./math.wasm").then(response => response.arrayBuffer())`. The [Mandelbrot example](../examples/webassembly/) uses the same interface to call Jvav for every pixel in an image.

## Print a line

```jvav
import std.io

fun main() {
    println("Hello, Jvav!")
}
```

With Node.js on your path, run `jvav --wasm hello.jvav`. The runner compiles into a temporary directory and calls the exported `main()` after module initialization. Return an `int` for the process exit code or omit the return value. This mode accepts no script arguments.

To keep the module, run `mamba --emit-wasm hello.jvav`. Place [runtime.mjs](../src/mamba/web/runtime.mjs) next to the generated file. The host adapter supplies the output functions imported by `std.io`.

```js
import { instantiate, runMain } from "./runtime.mjs";

const bytes = await fetch("./hello.wasm").then(response => response.arrayBuffer());
const decoder = new TextDecoder();
let text = "";
const instance = await instantiate(bytes, chunk => {
    text += decoder.decode(chunk, { stream: true });
});
if (instance.exports.main) await runMain(instance);
console.log(text + decoder.decode());
```

Top-level statements run once during instantiation, before the instance is returned. A script containing only `import std.io` and `println("Hello, Jvav!")` needs no subsequent call. The callback receives UTF-8 chunks, which may end midway through a character. Return `false` to signal a failed write. Each instance owns its output and memory.

## Read input and write to streams

In the playground, open **Input** and enter the text to read, including any final newline. Each run reads a fresh copy from the beginning. The next read after the last byte returns EOF. Standard output and standard error share the **Output** tab. The command-line runner connects them to the corresponding process streams.

For an embedded program, pass `{ input, writeError }` as the fourth argument to `instantiate`. Supply a string, a `Uint8Array` or a synchronous function that fills the supplied byte view and returns the number of bytes read. The optional `writeError` callback receives the same kind of chunks as `write`. Use the stream handles from `std.system` inside `main`, after the instance has exported its memory. A buffered writer must be flushed before returning.

## Run asynchronous code

Use `await runMain(instance)` for both ordinary and asynchronous entry points. An asynchronous entry point returns a task to the host adapter. The adapter polls the shared Jvav executor, yields to the host after a batch of ready continuations and uses a JavaScript timer to wake it at the next deadline. Cancellation, queues, task groups, timeouts and generator iteration use the same runtime sources as freestanding programs. Each instance runs one thread.

Use `instant.now()` and `stopwatch` for elapsed time. The host converts `performance.now()` to nanoseconds, with precision determined by the host clock. `timestamp.now()` reads Unix time from `Date.now()` in milliseconds. A delayed timer can wake later than its deadline.

Prefer `await` in browser code. Calling the synchronous `main()` export directly on an asynchronous program, joining a pending task or calling `executor.wait_one()` can require a blocking wait. The default blocking adapter requires a host that permits `Atomics.wait` and shared memory. The asynchronous entry point works without either. An unfinished root task with no ready continuation, timer or custom event provider reports an error.

## Use the standard library

```jvav
import std.io
import std.math

fun length(x: double, y: double): double {
    return sqrt(x * x + y * y)
}

println("length = ", length(3.0, 4.0))
println("cos(π) = ", cos(pi))
```

The first line prints `length = 5`. The second prints `cos(π) = -1`. Mamba emits Wasm instructions for `sqrt`, `ceil`, `floor`, `trunc` and `copysign`. The host adapter provides the remaining external functions in `std.math`, including `cos`. An application that only uses Wasm instructions can instantiate its module with the standard JavaScript API.

The playground connects `print` and `println` to the output panel. The host accepts UTF-8 strings and string views, `char8`, booleans, `byte`, signed and unsigned integers up to 64 bits, and floating-point values. Floating-point output uses the host's number-to-string conversion.

Use `format` or `build_string` for strings, booleans and integers. Import `std.format.integer` for radix selections such as `hex(42)`. UTF-8 string views support indexing, boundary checks and slicing. The shared `std.text` implementation uses byte spans to assemble UTF-8 strings in the instance arena.

Memory streams, scanning, JSON, gzip and unencrypted ZIP archives run entirely inside the instance. These operations use the same Jvav sources as native programs. Password-protected ZIP operations report `zip_error.unsupported`. The browser target cannot provide the constant-time guarantees required by the encryption provider.

Use `std.network` to parse numeric IP addresses or build and encode a URL. These operations do not open sockets or perform DNS lookups. Calendar calculations and UTC offsets work with explicit timestamps.

Importing a namespace makes its declarations available to the compiler. Mamba follows calls from user functions and initializers to select the library implementations to emit. For example, a program can calculate with complex numbers or generate a seeded sequence of random values without linking native stream implementations. Browser programs do not acquire filesystem, network or thread access by importing a library.

For example, `ubitint(7)` can store 0 through 127. The result of adding one to 127 wraps to zero before it reaches the output function.

```jvav
import std.io

fun next(value: ubitint(7)): ubitint(7) {
    return value + 1
}

fun main() {
    println(next(126))
    println(next(127))
}
```

## Working with memory

`std.memory` and `std.memory.allocator` use the same sources as the freestanding target. A pointer addresses bytes in the current WebAssembly instance. The compiler scales pointer arithmetic by the element size and uses the declaration layout for field offsets, including overlapping union fields. A span refers to its backing storage without owning it. Writes through a subspan update the original elements.

The default `vector` allocates contiguous storage through `allocator<T>`. The shared [heap](../src/stdlib/memory/resource.jvav) gets its pages from the [freestanding page provider](../src/stdlib/memory/pages_provider.jvav). The default pool holds 1 MiB. Configure `MAMBA_FREESTANDING_HEAP_BYTES` when building Mamba to change its size. A deallocated block can be reused by the heap. Growing the instance's linear memory does not enlarge this pool.

Fixed arrays, dynamic arrays and spans check their indices. Subspans check both the starting offset and the remaining length. Raw pointers carry no allocation length. Keep unsafe accesses within the live allocation, even when a larger offset would still be inside the module's memory.

## Build a project

Use `lakers build --emit wasm` in the project directory. The output goes to `.lakers/build/wasm/debug/` or `.lakers/build/wasm/release/`. The build script sees `context.wasm`. In a project without dependencies, `mamba --project . --emit-wasm` also works. Runtime build scripts still run on the host and require a native Mamba build with LLVM support.

Select target-specific source with a directive.

```jvav
#if target.wasm
fun platform(): string = "WebAssembly"
#else
fun platform(): string = "Another target"
#endif
```

The compiler clears native OS and architecture flags for Wasm. Use `--release` to select `target.release`. Enclose a WebAssembly implementation in `#if target.wasm` and `#endif`. A shared implementation can use a compound condition such as `#if target.hosted || target.wasm`.

## Build the playground

Use an activated [Emscripten SDK](https://emscripten.org/docs/getting_started/downloads.html) (7.0.5 for this build), CMake, Ninja, Python, Node.js and npm. Install the locked editor dependencies once, then build the playground in a separate build tree.

```sh
source /path/to/emsdk/emsdk_env.sh
npm ci --prefix src/mamba/web --ignore-scripts
emcmake cmake -S . -B build/web -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build build/web --target mamba_web --parallel 2
python3 -m http.server 4173 --bind 127.0.0.1 --directory build/web/playground
```

Open [the local editor](http://127.0.0.1:4173/). Use `?lang=zh` or `?lang=en` to set the initial language. Run an example with Ctrl+Enter or Command+Enter. The same shortcut stops a running job. Select **main.wasm** to inspect exports and imports. **Download** saves the generated program, and **Save source** saves the editable Jvav file.

### Editing Jvav

The page bundles Monaco Editor and JetBrains Mono. Press Ctrl+Space or select **Show suggestions** to complete a name. Hover over an expression to inspect its type. Generic argument packs stay out of the line of code. When typing a call, use the signature help to see the parameters. Select the error or warning count below the editor to move to the next problem. F12 goes to a definition in the current file.

The language worker runs Jvav's incremental analyzer compiled to WebAssembly. It receives edits in UTF-16 positions, selects the `wasm` branches of conditional code and resolves bundled imports with the same target as **Run**. Editing does not execute the program or send source to a language server. The workspace contains one editable document, `main.jvav`. Local SDK headers, project files and VS Code extensions are outside that workspace. If Monaco cannot load, the plain editor remains available.

For a visual example, open [the Mandelbrot set](http://127.0.0.1:4173/?example=mandelbrot). The editor compiles the bundled Jvav source and calls its exported function for every pixel. Change the loop condition and run it again. Links select the original example. Edits remain in the current tab and never appear in the URL.

Publish the contents of `build/web/playground/` as a static directory, including the fonts and licenses. Serve `.mjs` as JavaScript and `.wasm` as `application/wasm`. Keep the compiler glue and its binary together. The language service loads Mamba when the editor opens. The first compile starts a separate worker using the same binary. Each program runs in its own worker, so stopping it leaves the language service running. The page allows 256 KiB of source, 65,536 UTF-16 code units of input, 60 seconds for loading and compiling, 5 seconds for execution and 64 KiB of captured output.

The compiler build uses Emscripten's [modularized ES module output](https://emscripten.org/docs/compiling/Modularized-Output.html), [Wasm exception handling](https://emscripten.org/docs/porting/exceptions.html) and Wasm tail calls for the parser's coroutine transfers. The C++ compiler uses 64-bit type identifiers. The build preserves this layout and lowers memory operations to Wasm32 at link time with `-sMEMORY64=2`. Emscripten 7.0.5 marks this setting deprecated. The compiler's linear memory can grow to 256 MiB. The Jvav program has its own module and does not depend on Emscripten.

### Embed Mamba in a page or worker

Copy `mamba.mjs`, `mamba.wasm` and `compiler.mjs` from the playground into one directory. Use a worker to keep the UI responsive. Calls to `compile` are synchronous after initialization.

```js
import { createCompiler } from "./compiler.mjs";

const mamba = await createCompiler();
const { bytes, diagnostics } = mamba.compile("fun answer(): int = 42", {
    language: "en",
    release: false
});
if (diagnostics) console.log(diagnostics);
if (bytes) {
    const { instance } = await WebAssembly.instantiate(bytes);
    console.log(instance.exports.answer());
}
```

Each successful call returns an independent `Uint8Array`. On a compiler error `bytes` is `null` and `diagnostics` contains the message. The editor compiles one UTF-8 document. A line beginning with `// file: ` introduces another source file in the same module. The first section is `main.jvav`. Additional filenames are diagnostic labels. The browser resolves bundled library imports without reading local paths or evaluating project scripts.

### Optional local compiler service

To copy the editor and the optional server to a single directory, use `cmake --install build/web --component Playground --prefix ./dist`. From there, run `node server.mjs 4174`. Use Node.js 24 or a runtime that supports the compiler's Wasm features.

Run `node build/web/server.mjs 4174` and visit [the local service](http://127.0.0.1:4174/). The editor still defaults to browser compilation. Enable **Compile on local server** to send source to the same origin. The server creates a fresh worker running the same Wasm build of Mamba and returns the compiled bytes. Only the browser instantiates the user's program.

`POST /api/compile` accepts JSON with a `source` string and optional `language` (`"en"` or `"zh"`) and `release` (boolean). A successful response contains base64-encoded `bytes` and a `diagnostics` string. A compilation error returns HTTP 422 with `bytes: null`. The service runs one compilation at a time, rejects a busy request with HTTP 429 and terminates the worker after 30 seconds. It binds only to IPv4 loopback. Keep this development service local. Static hosting needs only the playground directory.

## Calling convention and scope

| Jvav | WebAssembly | JavaScript |
| --- | --- | --- |
| `bool` | `i32` | 0 or 1 |
| Integers through 32 bits | `i32` | Number |
| Integers from 33 through 64 bits | `i64` | BigInt |
| `float`, `double` | `f32`, `f64` | Number |
| `string`, dynamic arrays and optionals | `i32` | Byte offset in the instance's memory |
| `void` | No result | `undefined` |

Public functions use their linkage names with namespace dots replaced by `$`. File-private functions and standard library helpers stay internal. Top-level variables are private to the instance. Host functions declared with `extern "C"` use the `env` import module. Only reachable imports are emitted. The playground supplies the stream, clock, timer and math imports in [runtime.mjs](../src/mamba/web/runtime.mjs). Provide other imports through the third argument to `instantiate` in a custom host.

WebAssembly returns integer bit patterns as signed values. For an unsigned 32-bit result use `result >>> 0`, and for an unsigned 64-bit result use `BigInt.asUintN(64, result)`. Supply arguments within the declared Jvav range. For internal 128-bit calculations, Mamba implements addition, subtraction, multiplication, comparison and bitwise AND, OR and XOR using smaller words. Use scalar arguments and results of at most 64 bits at the JavaScript boundary. Callback dispatch stays inside the module. Native code addresses, inline machine or VM instructions and C/C++ header imports are outside this backend's scope.

The Wasm backend uses 32-bit offsets into linear memory. Offset zero represents a null pointer. The Jvav layout of a pointer in memory follows the compiler's pointer width. The playground compiler uses eight-byte slots for stored pointers and a 64-bit `usize`. Converting a 64-bit integer to an address checks that it fits before narrowing. No host pointer enters the module through this interface.

The module exports linear memory when needed. A string, dynamic array or optional starts with a four-byte little-endian length. Its payload starts eight bytes after the header address. Strings contain UTF-8 bytes without a terminator. UTF-16 and UTF-32 lookup tables use little-endian code units and store a count of units. A UTF-8 view uses the string representation and slicing materializes the selected bytes. Numeric arrays use the element stride and booleans occupy one byte each. An optional has zero or one element. Fixed arrays and structures use payload addresses directly.

Completed continuation frames return to the freestanding heap. Task handles and managed results live until the instance is released. A structure copy gets independent storage. A class value refers to the same object. Local structure destructors support scope guards such as those used during vector growth. Class objects, temporary storage, strings and managed arrays share an instance-lifetime arena. The arena does not perform last-reference class destruction. Repeated allocations can increase memory usage until the instance is released. Use small scalar wrappers for long-lived host interfaces.

Like the other managed targets, functions with a nonempty inferred exception set take an additional status array. For a parameterless public `main()`, Mamba supplies this array inside the module and traps if an exception escapes. Catch exceptions in Jvav to recover or print an application-specific message. A Wasm trap, such as an out-of-bounds access, propagates to the host.
