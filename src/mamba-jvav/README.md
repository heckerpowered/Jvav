# Mamba in Jvav

`mamba-jvav` compiles its own Jvav sources, including the command-line driver, lexer,
parser, binder and both the machine and LLVM emitters. The [C++ implementation](../mamba/) remains the seed
compiler and the default for CMake and KDJ. Neither installation replaces the other.

The self-hosted driver defaults to `--progress=compact` on an interactive terminal with at least 44 columns and three rows. It samples elapsed time at stage, file and function boundaries after about 200 ms. Progress percentages are estimates. External assemblers, Clang and the system linker run as separate commands, so the driver reports their invocation and completion without tracking their internal passes. Use `--progress=plain` for stage logs or `--progress=off` to suppress progress. Only standard error receives progress.

## Bootstrap with LLVM

Start in the repository root with a [local toolchain](../../CONTRIBUTING.md#build-from-source)
built with LLVM enabled. Stage 0 is `build/mamba`. It evaluates this project's
[build script](build.jvav) and produces Stage 1. The next stages use the same ordered
list of production sources. The default path uses Clang to turn their LLVM IR into native code.

```sh
build/mamba --project src/mamba-jvav -O0 -o build/mamba-jvav
set -- $(find src/mamba-jvav/src -name '*.jvav' ! -name '*_tests.jvav' | LC_ALL=C sort)
mkdir -p build/mamba-jvav-stages/2 build/mamba-jvav-stages/3
build/mamba-jvav "$@" -o build/mamba-jvav-stages/2/mamba-jvav
build/mamba-jvav-stages/2/mamba-jvav "$@" -o build/mamba-jvav-stages/3/mamba-jvav
build/mamba-jvav-stages/3/mamba-jvav --help
```

The source list above uses the project's space-free relative production paths.
The self-hosted driver accepts explicit source files or a project directory.
When bootstrapping with explicit sources, a previously built `mamba-jvav`
that can compile the current sources can also start the source-file steps.

The [bootstrap regression](tests/src/driver.jvav) builds both later stages in a fresh
directory, compares the LLVM IR emitted by all three compilers byte for byte and runs
programs compiled by Stage 3. On Darwin it also compares both native executables
byte for byte. Keep their basenames identical. The Darwin linker uses the final
filename for its ad-hoc signing identifier. Rebuild Stage 1 after changing the
compiler before running this regression.

## Bootstrap with architecture on Apple silicon

Build an independent C++ seed with both optional backends disabled. No previous
Jvav compiler is required. Use the repository's usual C++ compiler and dependency
settings when configuring CMake. All commands below run from the repository root.

```sh
cmake -S . -B build/no-llvm -G Ninja -DCMAKE_BUILD_TYPE=Release -DMAMBA_ENABLE_LLVM=OFF -DMAMBA_ENABLE_CLANG=OFF
cmake --build build/no-llvm --target mamba
seed="$PWD/build/no-llvm/mamba"
sdk=$(xcrun --show-sdk-path)
set -- $(find src/mamba-jvav/src -name '*.jvav' ! -name '*_tests.jvav' | LC_ALL=C sort)
mkdir -p build/architecture/1 build/architecture/2 build/architecture/3
"$seed" --emit-machine-object aarch64_darwin "$@" -o build/architecture/1/compiler.o
/usr/bin/ld -arch arm64 -syslibroot "$sdk" -platform_version macos 13.0 13.0 -lSystem \
    build/architecture/1/compiler.o -o build/architecture/1/mamba-jvav
build/architecture/1/mamba-jvav --architecture --sysroot "$sdk" "$@" -o build/architecture/2/mamba-jvav
build/architecture/2/mamba-jvav --architecture --sysroot "$sdk" "$@" -o build/architecture/3/mamba-jvav
cmp build/architecture/2/mamba-jvav build/architecture/3/mamba-jvav
```

For Stage 1 the [C++ lowerer](../mamba/src/code_generation/hosted.cpp) walks
bound functions and their control-flow graphs. For subsequent stages the
[Jvav backend](src/code_generation/machine/) walks its own bound trees.
Both generate word operations directly. The language layer supplies the
process entry wrapper, including arguments and the exit status for void functions.

Stage 1 and later use the [Jvav assembler](src/code_generation/machine/assembler.jvav)
in process. It resolves slots, branches and runtime dependencies, encodes
[AArch64 instructions](src/code_generation/machine/aarch64.jvav) and writes
[Mach-O objects](src/code_generation/machine/macho.jvav), including symbols,
relocations and module initialization. The assembler implements the Darwin
arm64 word ABI used by this compiler. The separate [target expander](src/code_generation/declared_target.jvav)
interprets declarations for `--emit-machine TARGET`. The [C++ seed](../mamba/src/code_generation/machine/bootstrap.cpp)
uses the [architecture hooks](../stdlib/intrinsic/aarch64/bootstrap.jvav)
and embeds the same [runtime lines](src/code_generation/machine/runtime.jvav)
at configuration time.

Once Stage 1 exists, `--architecture -c` needs no other compiler, assembler,
SDK or linker. Executables use `/usr/bin/ld` with the specified macOS SDK
and libSystem. Neither operation generates LLVM IR or falls back to Clang.
The optional `--machine-assembler PATH` mode remains available to compare
an explicitly chosen external assembler.

The bootstrap ABI is single-threaded. Slots hold 64-bit words, including
references to aggregates. The first eight fixed arguments use registers,
additional words go on the stack and each frame is limited to 32 KiB.
For [external C calls](src/code_generation/machine/foreign.jvav) on Darwin
arm64, fixed integer and pointer arguments use x0 through x7. Fixed scalar
floating-point arguments use s0 through s7 or d0 through d7 independently.
Stack arguments follow the Darwin layout, including stack-passed variadic
arguments. These rules apply to direct calls and dynamically resolved exports.

## Command line

```sh
build/mamba-jvav src/mamba-jvav/tests/fixtures/recursive.jvav -o build/factorial
build/factorial
echo $?
```

The last command prints `120`.

| Arguments | Result |
| --- | --- |
| `SOURCE...` | Check the files as one program. Warnings go to standard error and allow compilation to continue. |
| `--project DIR [--product NAME]` | Run the project's `build.jvav` and compile the selected product. |
| `--stdlib DIR` | Load standard modules from DIR. The default is `src/stdlib` relative to the working directory. |
| `--module-path DIR` | Add a directory to the search path for application modules. Repeat for more directories, in search order. |
| `--define NAME[=VALUE]` | Define a Boolean, integer or string for conditional compilation. An omitted value means `true`. Each file has its own `#define` and `#undef` scope. |
| `--release` | Set `target.release` to true and `target.debug` to false for conditional compilation. |
| `--emit-wasm SOURCE... -o FILE` | Emit a WebAssembly module with the reachable host imports. |
| `--emit-llvm SOURCE... -o FILE` | Emit one LLVM module without launching a child compiler. |
| `--emit-machine SOURCE... -o FILE` | Emit word assembly for an executable, including its process entry wrapper. |
| `--emit-machine TARGET SOURCE... -o FILE` | Expand a declared target and emit binary instruction words. `--entry NAME` selects the function, defaulting to `main`. |
| `--cpu-feature NAME` | Enable a target feature for instruction selection. Repeat for additional features. |
| `--architecture` | Use the built-in Darwin arm64 assembler. Supply `--sysroot SDK` to link executables. |
| `--assemble-bootstrap FILE` | Assemble word assembly directly to a Mach-O object. Use `-o -` for binary stdout. |
| `--machine-assembler PATH` | Select an external assembler explicitly for native output. |
| `-c SOURCE... -o FILE` | Compile a host object file. |
| `SOURCE... -o FILE` | Link an executable with a parameterless `main` returning `int` or `void`. |
| `--test-manifest JSON SOURCE...` | Write the test list. Adding `-o FILE` builds an indexed test executable. |

For assembly, IR and objects, `-o -` selects standard output. Omitting `-o` uses the first input's stem
and `.masm`, `.bin` (declared targets), `.ll` or `.o` in the current directory. Use `--` before filenames beginning with a hyphen.
The LLVM backend uses `/usr/bin/clang` on macOS and looks for `clang` on PATH elsewhere.
It stages output next to the destination and publishes it by rename after successful generation.
The portable file API exposes no file identity, so the driver also protects independent files
whose contents exactly match an input. Diagnostics use one-based lines and UTF-8 byte columns.

## Declared targets and native instructions

For a short example, save `fun main(): int = 0x12345678` as `entry.jvav` and run

```sh
intrinsic=src/stdlib/intrinsic
build/mamba-jvav --emit-machine stack32 "$intrinsic/stack32/stack32.jvav" "$intrinsic/architecture.jvav" entry.jvav -o build/entry.bin
```

The output is `03 78 56 34 12 ff`. The first and last bytes come from the
`constant` and `ret` instructions in [stack32](../stdlib/intrinsic/stack32/stack32.jvav).
The [Jvav tests](tests/src/declared_target.jvav) change the constant opcode
and compare the bytes with C++ Mamba. They also execute integer addition
on a small model of [tiny8](../stdlib/intrinsic/tiny8/tiny8.jvav) to check
carry propagation across four 8-bit registers or spilled values.

This path handles straight-line integer expressions, locals and assignments.
The stack target uses one slot per operand. The register target uses a
`general` group and splits wider values into equal-width parts, low part first.
The supported multi-part operations are addition, subtraction and bitwise
AND, OR and XOR. General control flow in the input program and arbitrary
register allocation constraints remain outside this target expander.

Instruction encoders and architecture hooks can use bounded `while` and
`for` loops with `break` and `continue`. [Architecture-local records](src/code_analysis/binding/encoding_records.jvav)
hold integer, Boolean and register-group fields. Copying a record snapshots
its fields. Field updates require both a writable local and a writable field.
Register slices share storage with their parent. Extending writes require
a group of low slices.

On Apple silicon, `import std.intrinsic.aarch64` loads the standard instruction
definitions. Both host backends support [local register operands](tests/language/register-operands.jvav),
[value calls](tests/language/native-operand.machine.jvav) and [physical registers
and labels](tests/language/native-labels.jvav). Physical registers require
an unsafe context. An `unsafe naked fun` supplies its own control transfer,
stack management and register preservation. Enabling a CPU feature lets
the compiler encode its instructions. The caller must check CPU support
before executing the code.

## Calling C

`import C "stdio.h"` loads the generated system declarations from the
standard library. Use `C.printf` or an unambiguous unqualified name.
Only headers with a corresponding supported system module are available.
The compiler does not parse arbitrary C, C++ or Objective-C headers.
[Literal C strings](tests/language/c-header-printf.jvav) allow checked calls
to `puts`, `strlen`, `strcmp` and a subset of `printf` conversions. Other
unsafe calls still require an unsafe context.

Both backends support fixed-arity `extern "C" dynamic import` declarations
with POSIX dynamic loading. Declarations for the same library and symbol
share a lookup. A missing required export raises `dynamic_import_error`
unless the declaration supplies an `else` block or [fallback function](tests/language/dynamic-import-reference.jvav).
Required calls evaluate their arguments once, including on the fallback path.
For an [optional import](tests/language/dynamic-import-optional.jvav),
`f?.(args)` skips argument and default evaluation if lookup fails.

```jvav
extern "C" dynamic import? "libSystem.B.dylib!abs"
fun absolute(n: int): int

fun main(): int = absolute?.(-42) ?: 0
```

## LLVM from Jvav

The [LLVM emitter](src/code_generation/llvm/module.jvav) writes textual IR into
`string_buffer` values. Its `out.println` calls append instructions to a module.
The [driver](src/output.jvav) can save that module with `--emit-llvm` or give it
to Clang for object generation. This keeps the compiler executable independent
of a particular installed LLVM shared library.

Jvav can also call the LLVM C API directly through `extern "C"`. The optional
[example](tests/llvm_c_api.jvav) builds `increment(i32)` and a single-threaded
version of [closure retain](src/code_generation/llvm/closures.jvav). It uses
LLVM handles for the blocks, branches, load, addition, store and return.
After `LLVMVerifyModule` succeeds, the program can either print the module
for inspection or use `LLVMTargetMachineEmitToFile` to generate an arm64
Mach-O object directly from the in-memory module.
A separate [Jvav caller](tests/llvm_c_api_use.jvav) checks both branches,
pointer identity and the updated reference count.

Run the example from the repository root on Apple silicon with Homebrew
LLVM installed. These commands use the built-in assembler for both Jvav
programs and the system linker for the executables.

```sh
lib=/opt/homebrew/opt/llvm/lib
sdk=$(xcrun --show-sdk-path)
os=$(sw_vers -productVersion)
version=$(xcrun --show-sdk-version)
link_arm64() {
    /usr/bin/ld -arch arm64 -syslibroot "$sdk" -platform_version macos "$os" "$version" -lSystem "$@"
}

build/mamba-jvav --architecture -c src/mamba-jvav/tests/llvm_c_api.jvav -o build/llvm-api.o
link_arm64 build/llvm-api.o "$lib/libLLVM.dylib" -rpath "$lib" -o build/llvm-api
build/llvm-api build/llvm-generated.o
build/mamba-jvav --architecture -c src/mamba-jvav/tests/llvm_c_api_use.jvav -o build/llvm-caller.o
link_arm64 build/llvm-caller.o build/llvm-generated.o -o build/llvm-api-use
build/llvm-api-use
```

Only the generator links LLVM. Both executables return zero on success.
Run `build/llvm-api` without arguments to inspect the IR. Object generation
uses no intermediate IR file. Omit `--architecture` from both compilation
commands to test the same API calls through the compiler's LLVM backend.

## Language and runtime scope

The [language cases](tests/language/) cover overload selection, templates and
packs, constraints, receiver closures, operators, reference results, virtual
dispatch, constructors and destructors, optional values, payload enums and
typed error handlers. They also exercise compile-time iteration, reflection,
annotations, arrays, spans, Unicode strings, floating-point and wide-integer
arithmetic, atomic operations and calls through the C ABI.

[Integer bit selection](tests/language/bit-selection.jvav) uses `x[i]` for a
Boolean and `x[lo..<end]` or `x[lo..last]` for an unsigned integer. Positions
must be constant and in range. Assignments preserve neighboring bits, including
on [integers wider than a machine word](tests/language/bit-wide-mask.jvav).
A selection cannot be passed as an independent reference.

Several cases make object lifetimes observable. For example,
[optional moves](tests/language/optional-move-construction.jvav) use different
values for the copy and move constructors and record the order of destruction.
[Partial arrays](tests/language/partial-array-break.jvav) check cleanup when a
loop exits during initialization. The [receiver test](tests/language/callback-receiver.jvav)
replaces a global object inside a callback and checks when the old object is destroyed.
[Recursive enum payloads](tests/language/recursive-payload.jvav) exercise deep
copies through `indirect<T>`. The [unwinding test](tests/language/indirect-copy-unwind.jvav)
checks that a throwing copy still destroys the original value exactly once.
[Erased copies](tests/language/erased-derived-copy.jvav) track the concrete
constructor and destructor through a base reference and an `object` parameter.
A [checked conversion](tests/language/checked-reference-conversion.jvav)
returns `null` if the conversion operator throws or copying its reference
result fails. Both errors are handled inside `as?`.

The [module loader](src/modules.jvav) uses the same [ordered module list](../stdlib/detail/modules.tsv)
as the seed. The [bootstrap manifest](../stdlib/detail/bootstrap.tsv)
specifies additional runtime dependencies, target-specific headers and
names required before binding. Containers, text searches, output operations
and project descriptors use their Jvav declarations and bodies.
[Library contracts](../stdlib/detail/README.md) describe storage, frame
operations and other behavior shared with the runtime.

When comparing compilers, use the same standard-library revision throughout.
The C++ compiler embeds its library at build time. The Jvav compiler reads
the library at invocation time. Copy the entire tree, including the tables
and bridge templates under `detail/`, and pass `--stdlib` when running a
stage outside the checkout it was built from.

## Tests

All test programs, fixtures and test drivers are Jvav. Both suites use `std.testing`.
Run the following from the repository root after building Stage 1.

```sh
build/lakers --project src/mamba-jvav test --offline
MAMBA_JVAV="$PWD/build/mamba-jvav" MAMBA_REFERENCE="$PWD/build/mamba" \
    build/lakers --project src/mamba-jvav/tests test --offline
```

The first suite exercises the front end directly. The second runs the compiler in
temporary directories, checks diagnostics and publication, compiles and runs the
[fixtures](tests/fixtures/), bootstraps the compiler, then builds and executes the
front-end tests with the compiler under test. Set `MAMBA_JVAV` to an absolute path
or put `mamba-jvav` on PATH. `MAMBA_REFERENCE` is optional and enables a second
compile-and-run pass over the program fixtures with C++ Mamba at `-O0`.
Set `MAMBA_ARCHITECTURE=1` to run the second suite with the built-in assembler,
including the nested bootstrap and test runners.

The native test entry accepts one zero-based decimal index in manifest order. Exit
status is 0 on success, 1 for an uncaught test error and 2 for an invalid selector.
The manifest carries the `name` and optional `ignore` and `timeout` fields expected by
Lakers. The caller handles skips and time limits.

### Compare language behavior on Apple silicon

From the repository root, pass one or more self-hosted compilers to the
[language driver](tests/language.jvav). It checks each against the C++ compiler
and uses both backends of every self-hosted compiler. Cases ending in
`.machine.jvav` use C++ Mamba's `--emit-machine-object aarch64_darwin` and
the system linker for the reference run.

```sh
build/mamba -O0 src/mamba-jvav/tests/language.jvav src/mamba-jvav/tests/src/driver.jvav -o build/language
MAMBA_REFERENCE=build/mamba build/language build/mamba-jvav build/mamba-jvav-stages/2/mamba-jvav build/mamba-jvav-stages/3/mamba-jvav
```

Positive cases must return 42 and match stdout and stderr. Cases starting
with `uncaught-` must exit with status 1 and report the uncaught exception.
The driver compares the complete diagnostic and stdout with the C++ run.
A sibling `.lib.jvav` file supplies additional declarations and a `.stdin`
file supplies input. Files starting with `reject-` must fail compilation
with status 1, a diagnostic on stderr and no published executable.

### Compare compiler behavior on Apple silicon

After bootstrapping, run the [Jvav comparison driver](tests/compare.jvav) from
the tests directory. Build it alongside the existing driver to reuse the same
multi-file fixtures and temporary workspaces.

```sh
cd src/mamba-jvav/tests
mkdir -p ../../../build/mamba-compare
../../../build/mamba -O0 compare.jvav src/driver.jvav -o ../../../build/mamba-compare/compare
MAMBA_MACHINE_SEED="$PWD/../../../build/no-llvm/mamba" ../../../build/mamba-compare/compare
```

The comparison runs the LLVM and machine backends of C++ Mamba, followed
by two chains of three Jvav stages. The LLVM chain starts with `MAMBA_JVAV`
(default `build/mamba-jvav`). The architecture chain builds its own Stage 1 from
source with `MAMBA_MACHINE_SEED` (default `build/mamba`) and the system
linker. The remaining stages use the built-in assembler. Each chain checks
that its Stage 2 and Stage 3 compilers are byte-identical. After the architecture
chain finishes, all three stages and the C++ reference assembler independently
assemble the same compiler module. Their object files must match byte for byte.

The driver compares each runnable program against the LLVM run by exit status,
stdout, stderr and the contents of `effect.txt`, including whether the file
exists. The fixtures include a 257-line arithmetic trace and a `void` entry
point run with two different argument counts. All stages exercise the
`extern "C"` declarations in [native-io](tests/fixtures/native-io.jvav).

Invalid programs must exit with status 1 during compilation, write a diagnostic
only to stderr and leave no output file. The two C++ backends must agree on the
diagnostics for these programs. The Jvav stages must agree with one another on
compiler output, diagnostics and runtime behavior. For successful builds the
driver also compares the emitted code (word assembly or LLVM IR) and native
executables byte for byte within each chain.

The comparison reports build failures separately from runtime differences.
It exits with status 1 for any blocked case, unexpected result or mismatch.
Run it separately from the ordinary regression suites.
