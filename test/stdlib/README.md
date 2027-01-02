# Standard library tests

This Lakers project exercises the standard library embedded in Mamba. Its sources live under [src](src) and use the public imports available to any Jvav project. Rebuild the compiler after editing [the library](../../src/stdlib) so the tests see your changes.

## Run from the repository root

Use an [LLVM-enabled build](../../CONTRIBUTING.md#build-from-source). Lakers finds the compiler beside it. If you set `JVAV_COMPILER`, make sure it points to the compiler you just built.

```sh
cmake --build build --target mamba lakers
build/lakers --project test/stdlib test --list
build/lakers --project test/stdlib test
build/lakers --project test/stdlib test --release
```

To select a module or a single behavior, pass a case-sensitive substring of the name printed by `--list`.

```sh
build/lakers --project test/stdlib test stdlib_tests.io.
build/lakers --project test/stdlib test stdlib_tests.csv.
build/lakers --project test/stdlib test closing_releases_captures
```

## Scope functions

Compile and run [the scope fixture](fixtures/scope.jvav) with either compiler to check receiver binding, single evaluation, optional chains and exception propagation.

```sh
build/mamba test/stdlib/fixtures/scope.jvav -o build/test-scope
build/test-scope
```

## Device protocols

Run `python3 test/stdlib/devices.py build/mamba` for offline CAN, SLCAN and controller reports, invalid arguments and compilation of the [device examples](../../examples/devices/). The suite never opens a physical device.

## Stream, archive, Unicode and signal integration

Run `python3 test/stdlib/codecs.py build/mamba` to exchange compressed data and ZIP archives with Python and compare the four normalization forms against its Unicode database. On macOS or Linux, `python3 test/stdlib/signals.py build/mamba` exercises cancellation, repeated subscriptions and signal delivery in a separate child process. Both drivers use temporary directories and compile at `-O0` and `-O2`.

Run `python3 test/stdlib/zip_interop.py build/mamba` with an AES-capable `bsdtar` on PATH, or append one or more absolute paths to different `bsdtar` binaries. The driver checks that reversed stream operations fail at compile time. It exchanges stored and DEFLATE archives in both directions at `-O0` and `-O2`, including encrypted entry streams and receiver blocks. It also checks plain ZIP with Python and optionally runs `unzip` and a sibling `bsdunzip`. The fixture passes test-only passwords on the command line.

On macOS or Linux run `python3 test/stdlib/zip_files.py build/mamba` with an AES-capable `bsdtar` to check filesystem metadata, partial writes, cancellation, parallel compression, encrypted ZIP64 and extraction boundaries. Optional trailing arguments select specific `bsdtar` binaries. Append `--large` on a filesystem supporting sparse files to also verify 65,536 entries, a local header beyond 4 GiB and a 4 GiB + 17 byte DEFLATE round trip.

## Child process integration

On macOS or Linux with pidfd support, run `python3 test/stdlib/process.py build/mamba` with Python 3 and a native C linker. The driver builds a temporary async program at `-O0` and `-O2`. It exercises argument passing, environment overrides, simultaneous large stdout and stderr, shared waits, exit delivery during repeated yields and child reaping. A low descriptor limit exposes leaked pipes and registrations during repeated timeouts.

## Freestanding executor

The [executor fixture](fixtures/executor.jvav) first drains ready work without a clock. It then installs a simulated clock and wait provider, signals an event and resumes a manual coroutine. Cross-link it from the repository root with a compiler that includes both architectures.

```sh
for target in x86_64_freestanding aarch64_freestanding x86_64_uefi aarch64_uefi
do
    build/mamba --target "$target" -O2 test/stdlib/fixtures/executor.jvav -o "/tmp/$target.bin"
done
```

## Add a case

Group related behaviors in one file under `src/` with a namespace such as `stdlib_tests.collections`. Use a parameterless top-level `[test]` function and [`std.testing` assertions](../../docs/kdj.md#run-tests). Each selected test runs in a fresh process, so counters for lazy evaluation and destruction start from their initial values.

Use `[test, timeout(5000)]` for cases that could otherwise traverse an infinite sequence. Async tests here exercise immediately ready operations. The synchronous test entry point does not drive an event loop. Check the observed outcome in the test function so a failed assertion cannot be lost in a discarded awaitable.

Keep expected compilation failures in the compiler's [diagnostic tests](../../src/mamba/tests/features). Lakers compiles all sources before applying the test filter.
