<h1 align="center">Jvav Programming Language</h1>

<p align="center">
  <a href="https://jvav.heckerpowered.net/tour/">Language tour</a> ·
  <a href="https://github.com/heckerpowered/Jvav/releases">Downloads</a> ·
  <a href="src/vscode/README.md">VS Code</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

Jvav is a programming language under active development. Its open-source compiler, **Mamba**, implements a subset of the [working draft](#language-specification).

This repository contains Mamba and the Jvav standard library, language server and VS Code extension.

## Getting started

On Windows x64, run the [PowerShell installer](docs/website/install.ps1) in Windows PowerShell 5.1 or PowerShell 7. It adds KDJ to the current session and your user PATH.

```powershell
irm https://jvav.heckerpowered.net/install.ps1 | iex
```

On Linux x64 or an Apple Silicon Mac, run the [Bash installer](docs/website/install.sh).

```sh
curl -fsSL https://jvav.heckerpowered.net/install.sh | bash
```

The Bash installer adds `~/.kdj/current/bin` to your Bash or Zsh startup file. Open a new terminal or run the printed export command.

On all three platforms, use `kdj --version` to see the installed version and `kdj update` to update it. See [KDJ installation](docs/kdj.md#install-and-update) for version selection and PATH options.

For a manual installation, choose a development build from [GitHub Releases](https://github.com/heckerpowered/Jvav/releases) or [build from source](CONTRIBUTING.md#build-from-source).

| Platform | Toolchain | VS Code extension |
| --- | --- | --- |
| Linux x64 | `jvav-toolchain-linux-x64.tar.gz` | `jvav-vscode-linux-x64.vsix` |
| macOS Apple Silicon | `jvav-toolchain-macos-arm64.tar.gz` | `jvav-vscode-macos-arm64.vsix` |
| Windows x64 | `jvav-toolchain-windows-x64.zip` | `jvav-vscode-windows-x64.vsix` |

The [VS Code extension](src/vscode/README.md) includes Mamba and the language server for your platform. To run programs, install a C toolchain for linking. For source debugging, install CodeLLDB as well.

For a manual installation, extract the toolchain archive and open a terminal in the extracted directory. The examples below use `bin/mamba` (`bin\mamba.exe` on Windows). With either installer, use `mamba` instead.

### Run a single file

Save this script as `hello.jvav`.

```jvav
import std.io

println("Hello, Jvav!")
```

Run `jvav hello.jvav` from the directory containing the file. The runner compiles into a temporary directory, starts the program and removes its build files when it exits. It also accepts a parameterless `main` returning `int` or `void`. Windows x64 releases include the linker for native Jvav scripts. Linux and macOS require a host C linker.

Use `jvav --help` for the command syntax or `jvav --version` for the installed release.

### Compile a Jvav file

Save the following function as `MathLib.jvav`. It adds the integers from 1 through `n` using only local state.

```jvav
pure fun sum(n: int): int {
    var total = 0
    for (var i = n; i > 0; i -= 1) {
        total += i
    }
    return total
}
```

Run the first command to check the source. The remaining commands produce a JVM class, a .NET assembly and a WebAssembly module.

```sh
bin/mamba MathLib.jvav
bin/mamba --emit-jvm MathLib.jvav -o MathLib.class
bin/mamba --emit-msil MathLib.jvav -o MathLib.dll
bin/mamba --emit-wasm MathLib.jvav -o MathLib.wasm
```

With the class on the Java class path or the DLL referenced by a C# project, `MathLib.sum(10)` returns `55`. See the [managed backend guide](docs/managed.md) for calling conventions and examples in both languages.

In JavaScript, call `instance.exports.sum(10)` on the instantiated Wasm module. To run a script directly with Node.js, use `jvav --wasm hello.jvav`. The [WebAssembly guide](docs/wasm.md) also covers building Mamba itself for the browser.

For a native program with a global `main()`, use `-o` to link an executable. Omit `--target` to build for the host, or select a [cross-compilation target](docs/llvm.md#native-executables).

```sh
mamba main.jvav -o app
mamba --target aarch64_linux main.jvav -o app-linux
mamba --target x86_64_darwin main.jvav -o app-macos
mamba --target aarch64_windows main.jvav -o app.exe
```

Mamba shows [compact build progress](docs/lexer.md#watching-the-pipeline) on interactive terminals for compilations lasting about 200 ms or longer. Use `--progress=off` to hide it or `--progress=plain` for a log of stage changes. The detailed front-end panel remains available with `--progress` and the three-second replay with `--progress=replay`. Progress goes to standard error.

### Analyze a function or check a refactor

`bin/mamba --analyze billing.remaining billing.jvav` reports proved result relations and other properties. Given two versions of a function, `bin/mamba --compare is_even before.jvav after.jvav` checks the accepted inputs and return values. A difference comes with concrete arguments. See [function analysis](docs/analysis.md) for examples, limits and exit codes.

### Manage a project with Lakers and Helicopter

The KDJ tools `lakers` and `heli` live beside Mamba. Add the toolchain's `bin/` directory to your path. Both commands are native C++ executables and run without Python. With a local CMake build, build the `kdj` target and add the directory containing `mamba` to your path.

```sh
lakers new geometry --lib
lakers new demo
cd demo
heli add --path ../geometry
lakers run
```

Helicopter adds `dependency(path: "../geometry")` inside the executable block in `demo/build.jvav`. The application initially prints a greeting. Define a function under `namespace geometry` in the library and use `import geometry` in the application to call it. Local packages are compiled from their current sources on each build.

Use `heli list` to discover [source packages](docs/kdj.md#named-packages) in the Jvav Git repository. Run `heli add sqlite` or add `package("sqlite")` inside the executable block in `build.jvav` and run `heli install`. The first install downloads the requested package. Commit `jvav.lock` to share its revision. For native applications, `lakers build --target` downloads [runtime libraries](docs/kdj.md#runtime-libraries-for-an-explicit-target) declared by packages for that target and places them beside the executable.

Use `heli add --git URL` to depend on a public HTTPS Git repository. Commit `jvav.lock` to share the selected revision. Build the application for another platform with `lakers build --release --target aarch64_linux`. See [Lakers and Helicopter](docs/kdj.md) for all six native targets, conditional dependencies, offline builds and editor integration.

### Build a project

For a project with several files, put the sources under `MathLib/src/` and save this file as `MathLib/build.jvav`.

```jvav
import std.build

fun build(context: build_context) {
    context.executable("MathLib") {
        version = "0.1.0"
    }
}
```

For a project without dependencies, pass the directory or its `build.jvav` to Mamba. Use `lakers check` or `lakers build` to resolve packages declared by the build script. The first command checks the project. The second writes `MathLib.class` in the current directory.

```sh
bin/mamba --project MathLib
bin/mamba --project MathLib/build.jvav --emit-jvm
```

Mamba compiles the [build script](docs/kdj.md#build-scripts) for the host and runs it in the package directory. It [reuses the last successful description](docs/kdj.md#incremental-build-scripts) while the script and its inputs are unchanged. Only build projects and dependencies you trust. An existing `consteval fun build` keeps its compile-time behavior.

The [build context](src/stdlib/build/project.jvav) describes the requested output. The flags `context.jvm`, `context.msil` and `context.wasm` correspond to `--emit-jvm`, `--emit-msil` and `--emit-wasm`. All three are false for other formats and for checking. The project name supplies the default output stem. Use `-o` to override the output.

Declare a library with `context.library("geometry") { version = "0.1.0" }`. Run `heli pack` to create a [local .jpkg archive](docs/kdj.md#local-jpkg-archives) and `heli add ./geometry-0.1.0.jpkg` in a consumer that has a copy of the archive.

Mamba collects `.jvav` files recursively under `src/` in lexicographic path order, using `/` as the separator. This order determines top-level initialization. A directory with its own `build.jvav` starts a separate project and is skipped. Select one project per invocation, or pass individual source files in the order you want.

## Compiler and libraries

| Task | Guide |
| --- | --- |
| Look up integer types, constant evaluation, the standard library and target architectures | [Working draft](docs/draft/J0001R1.pdf), §§5, 6, 12–17 and 25 |
| Generate LLVM IR, compile native objects or call C functions | [LLVM backend](docs/llvm.md) |
| Write and run tests with `std.testing` | [Lakers tests](docs/kdj.md#run-tests) |
| Inspect a Windows driver with Intel VMX and AMD SVM guest transitions | [Virtualization driver](examples/virtualization-driver/) · [Windows sysroot](docs/windows-sysroot.md) |
| Cross-compile with built-in system APIs | [Native sysroots](docs/native-sysroots.md) |
| Capture a native crash and inspect every thread's stack and registers | [Native crash dumps](docs/llvm.md#native-crash-dumps) |
| Use C++ headers, `vector<int>`, `map<string, int>` and `cout` | [C++ header imports](docs/llvm.md#c-header-imports-and-the-stl) |
| Call C++ from Jvav and Jvav from C++ in one host build | [Mixed C++ builds](docs/llvm.md#mixed-c-builds) |
| Write AArch64, x86-64, JVM or MSIL instructions in a function | [Instruction statements](src/stdlib/intrinsic/README.md#instruction-statements) |
| Build a freestanding program | [Freestanding programs](docs/llvm.md#freestanding-programs) |
| Emit raw program words or AArch64 objects using Jvav target definitions | [Experimental targets](src/stdlib/intrinsic/README.md#experimental-machine-architectures) |
| Use Jvav functions from Java or C# | [JVM and .NET backends](docs/managed.md) |
| Run Jvav or Mamba in a browser | [WebAssembly and the playground](docs/wasm.md) |
| Query types at compile time, fold argument packs or use pairs and cells | [Template utilities](src/stdlib/README.md#template-utilities) |
| Import integer math, numeric conversions, bit operations, ASCII, formatting, random numbers, native memory, system streams or memory fences | [Standard library](src/stdlib/README.md) |
| Connect to a TCP server or listen on an IPv4 or IPv6 address | [Blocking TCP](src/stdlib/README.md#blocking-tcp) |
| Scan typed fields and transfer bytes between streams, files, buffers and sockets | [Generic I/O](src/stdlib/README.md#generic-io) |
| Select a diagnostic language or contribute a translation | [Diagnostic language packs](docs/diagnostics.md) |
| Follow a source file through parsing, binding and purity checking | [Mamba front end](docs/lexer.md) |

## Language specification

Read the J0001R1 working draft in [English](docs/draft/J0001R1.pdf) or [Simplified Chinese](docs/draft/J0001R1-zh-CN.pdf). The draft separates language rules from proposals. A feature described in a proposal may be unavailable in Mamba.

Use the same clause identifiers in either edition.

| Topic | Draft clauses |
| --- | --- |
| Compile-time annotations and reflection | `[temp.annotation]`, `[temp.annotation.query]` |
| Async functions, timers and joining results | `[stmt.async]`, `[lib.async]` · [Native scheduling](docs/llvm.md#async-functions-and-coroutines) |
| Coroutines and generators | `[stmt.yield]`, `[lib.coroutine]`, `[lib.generator]` |
| Pointer access, assumptions and safety contracts | `[storage.access]`, `[storage.safety]`, `[storage.assume]`, `[effect.safety]` |

## Contributing

Bug reports, small examples that clarify a language rule, documentation fixes and code contributions are welcome. [Open an issue](https://github.com/heckerpowered/Jvav/issues/new) or see the [contribution guide](CONTRIBUTING.md) for build instructions, project layout and pull requests.

Dr. Haoyang Zhang first proposed Jvav. Heckerpowered developed the original implementation, available on the [legacy branch](https://github.com/heckerpowered/Jvav/tree/legacy).

## License

Jvav is available under the [MIT License](LICENSE).

## Stats

![Jvav repository activity](https://repobeats.axiom.co/api/embed/9d883f8bbbda01e4daecabafda78f2a9f7971d42.svg "Repobeats analytics")

## Website

Explore the [Jvav website](https://jvav.heckerpowered.net/) in English or [Simplified Chinese](https://jvav.heckerpowered.net/zh/).

[![Jvav homepage with the interactive blue surface illustrating program state](docs/images/website.png)](https://jvav.heckerpowered.net/)
