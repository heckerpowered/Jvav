<h1 align="center">Jvav Programming Language</h1>

<p align="center">
  <a href="https://jvav.heckerpowered.net/tour/">Language tour</a> ·
  <a href="https://github.com/heckerpowered/Jvav/releases">Downloads</a> ·
  <a href="src/vscode/README.md">VS Code</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

Jvav is a programming language under active development. It lets you declare a function `pure` and have the compiler check that its result depends only on its arguments and constants. A pure function can use loops and local variables. It cannot read mutable global state or perform I/O.

This repository contains **Mamba**, the open-source Jvav compiler, along with the standard library, native runtime, language server and VS Code extension. Mamba implements a subset of the [working draft](#language-specification).

## Getting started

Choose a development build from [GitHub Releases](https://github.com/heckerpowered/Jvav/releases) or [build from source](CONTRIBUTING.md#build-from-source).

| Platform | Toolchain | VS Code extension |
| --- | --- | --- |
| Linux x64 | `jvav-toolchain-linux-x64.tar.gz` | `jvav-vscode-linux-x64.vsix` |
| macOS Apple Silicon | `jvav-toolchain-macos-arm64.tar.gz` | `jvav-vscode-macos-arm64.vsix` |
| Windows x64 | `jvav-toolchain-windows-x64.zip` | `jvav-vscode-windows-x64.vsix` |

Extract the toolchain archive and open a terminal in the extracted directory. The compiler is `bin/mamba` (`bin\mamba.exe` on Windows). The [VS Code extension](src/vscode/README.md) bundles its own language server and can be installed separately.

### Compile a Jvav file

Save the following function as `MathLib.jvav`. It adds the integers from 1 through `n` using only local state.

```jvav
pure fun sum(n: int): int {
    var total = 0
    for (var i = n : i > 0 : i -= 1) {
        total += i
    }
    return total
}
```

Run the first command to check the source. The next two commands produce libraries for Java and C#.

```sh
bin/mamba MathLib.jvav
bin/mamba --emit-jvm MathLib.jvav -o MathLib.class
bin/mamba --emit-msil MathLib.jvav -o MathLib.dll
```

With the class on the Java class path or the DLL referenced by a C# project, `MathLib.sum(10)` returns `55`. See the [managed backend guide](docs/managed.md) for calling conventions and examples in both languages.

## Compiler and libraries

| Task | Guide |
| --- | --- |
| Generate LLVM IR, compile native objects or call C functions | [LLVM backend](docs/llvm.md) |
| Use Jvav functions from Java or C# | [JVM and .NET backends](docs/managed.md) |
| Classify ASCII characters, work with integers or format decimal values | [Standard library](src/stdlib/README.md) |
| Select a diagnostic language or contribute a translation | [Diagnostic language packs](docs/diagnostics.md) |
| Follow a source file through parsing, binding and purity checking | [Mamba front end](docs/lexer.md) |

## Language specification

Read the J0001R1 working draft in [English](docs/draft/J0001R1.pdf) or [Simplified Chinese](docs/draft/J0001R1-zh-CN.pdf). The draft separates language rules from proposals. A feature described in a proposal may be unavailable in Mamba.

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
