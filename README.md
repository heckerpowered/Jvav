<h1 align="center">Jvav Programming Language</h1>

Jvav is a programming language first proposed by Dr. Haoyang Zhang and implemented by Heckerpowered.

### Language Standard

Read the J0001R1 working draft in [English](docs/draft/J0001R1.pdf) or [Simplified Chinese](docs/draft/J0001R1-zh-CN.pdf). The draft distinguishes language rules from proposals still under discussion.

To suggest a change, [open an issue](https://github.com/heckerpowered/Jvav/issues/new) or edit the [draft sources](docs/draft/) and submit a pull request. See the [editorial guide](docs/draft/CONTRIBUTING.md) for help keeping the two editions in sync.

### Mamba

[Mamba](src/mamba/) is the open-source compiler for Jvav. Its [front end](docs/lexer.md) checks programs and reports [diagnostics](docs/diagnostics.md) in English or Simplified Chinese. The [language server](src/lsp/) uses the same analysis in the editor.

Mamba can emit [LLVM IR and native object files](docs/llvm.md), as well as [JVM class files and .NET assemblies](docs/managed.md). The compiler implements a subset of the working draft.

### Downloads

Download the toolchain for Linux x64, macOS arm64 or Windows x64 from [GitHub Releases](https://github.com/heckerpowered/Jvav/releases). Each archive contains the compiler (`bin/project`), language server (`bin/lsp`), string runtime (`lib/`) and standard library sources (`stdlib/`). For VS Code, install the matching `.vsix` separately. It includes its own language server.

[CI](https://github.com/heckerpowered/Jvav/actions/workflows/ci.yml) builds all three platforms on branch pushes, pull requests and manual runs. A push to `main` publishes a release tagged `main-<12-character commit SHA>` after every platform succeeds. Other builds are available as workflow artifacts.

### Contributing

#### Clone the repository

```sh
git clone https://github.com/heckerpowered/Jvav.git
cd Jvav
```

The previous implementation is available on the [legacy branch](https://github.com/heckerpowered/Jvav/tree/legacy).

#### Developing with CMake

Install CMake 3.30 or later, Python 3, a C compiler and a recent C++ compiler. The project requests C++26. CMake downloads Boost and fast_io during configuration. The commands below use Ninja.

For native code generation, install LLVM with its development files. Put `llvm-config` on your `PATH` or pass `-DLLVM_DIR=/path/to/lib/cmake/llvm` to CMake. LLVM is optional for the front end, language server and managed backends.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
```

This builds the compiler as `build/project` and the language server as `build/lsp`.

#### Compile a Jvav file

Save this function in `MathLib.jvav`.

```jvav
pure fun twice(x: int): int {
    return x * 2
}
```

Run the compiler without an output option to check the source. Use `--emit-jvm` or `--emit-msil` to build a library that Java or C# can call.

```sh
build/project MathLib.jvav
build/project --emit-jvm MathLib.jvav -o MathLib.class
build/project --emit-msil MathLib.jvav -o MathLib.dll
```

### Testing

With a JDK and the .NET 8 SDK installed, run the [managed backend checks](docs/managed.md#verification-with-the-host-toolchains) from the repository root.

```sh
python3 src/mamba/tests/managed/verify.py build/project
```

### Debugging with Visual Studio Code

1. Install [CMake Tools](https://marketplace.visualstudio.com/items?itemName=ms-vscode.cmake-tools) and [CodeLLDB](https://marketplace.visualstudio.com/items?itemName=vadimcn.vscode-lldb).
2. Open the repository in VS Code, configure CMake and select `project` as the launch target.
3. Set `args` in [launch.json](.vscode/launch.json) to `["MathLib.jvav"]` to debug the example above. Build the target and press F5.

For syntax highlighting, diagnostics and navigation in `.jvav` files, see [Jvav for VS Code](src/vscode/README.md).

### License

Jvav is available under the [MIT License](LICENSE).

## Stats

![Jvav repository activity](https://repobeats.axiom.co/api/embed/9d883f8bbbda01e4daecabafda78f2a9f7971d42.svg "Repobeats analytics")

## Website

Visit [jvav.heckerpowered.net](https://jvav.heckerpowered.net/) for the [language tour](https://jvav.heckerpowered.net/tour/) and [language design](https://jvav.heckerpowered.net/design/).

[![Jvav homepage with the interactive blue surface illustrating program state](docs/images/website.png)](https://jvav.heckerpowered.net/)
