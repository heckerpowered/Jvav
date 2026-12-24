# Contributing to Jvav

You can help by reducing a compiler bug to a small example, clarifying a rule in the draft, translating a diagnostic or improving the tools. Start with the part of the project you use. Most changes need only a subset of the toolchain.

## Report a problem

Search [existing issues](https://github.com/heckerpowered/Jvav/issues) for the same behavior. If you find a match, add any new details there. Otherwise, [open an issue](https://github.com/heckerpowered/Jvav/issues/new) with enough information for someone else to reproduce it.

- Include the smallest source file or workspace that shows the problem. For a cross-file issue, give the filenames and their order on the command line.
- Share the exact command or editor steps, what you expected and what happened. Include the diagnostic text when available.
- Identify the release tag or commit, operating system and architecture. For a build failure, include the compiler and CMake versions.

For a language design question, cite the [working draft](docs/draft/J0001R1.pdf) by clause and paragraph if possible. A short example showing how two interpretations differ is especially useful.

## Where to make a change

| Area | Starting point |
| --- | --- |
| Language rules and proposals | [Draft sources and editorial guide](docs/draft/CONTRIBUTING.md) |
| Lexer, parser, binding and control flow | [Front-end design](docs/lexer.md) and [implementation](src/mamba/src/code_analysis/) |
| Compiler options and messages | [Command-line driver](src/mamba/src/main.cpp) and [language packs](docs/diagnostics.md) |
| Project creation, builds and execution | [Lakers](src/lakers/) |
| Package resolution and lock files | [Helicopter](src/helicopter/) |
| Shared compiler and workspace interfaces | [Toolchain modules](src/toolchain/) |
| Package both commands for distribution | [KDJ install rules](CMakeLists.txt) and [release workflow](.github/workflows/ci.yml) |
| Native code and string ownership | [LLVM backend](docs/llvm.md) and [native Jvav sources](src/stdlib/detail/) |
| JVM and .NET output | [Managed backends](docs/managed.md) |
| Library functions written in Jvav | [Standard library](src/stdlib/README.md) |
| Editor features | [Language server](src/lsp/) and [VS Code extension](src/vscode/README.md) |
| Website content and local preview | [Website guide](docs/website/README.md) |

## Naming Jvav code

Follow the C++ standard library convention of lowercase words separated by underscores (`snake_case`) for Jvav types, functions, variables, parameters and enumerators. Prefer full words, as in `memory_order.acquire_release` and `memory_order.sequentially_consistent`. Keep widely recognized abbreviations such as `ascii` and `utf8`. Preserve established spellings such as `OpenGL` when referring to an external name.

This is the default style for new code and examples. It imposes no additional restrictions on identifiers. Preserve existing `std_` APIs in the unnamed namespace. Group new [library declarations](src/stdlib/README.md) under a named namespace such as `std.concurrency.atomic`. Prefer an import and short names at call sites.

## Build from source

Use a checkout of `main`. If you plan to contribute through a fork, clone your fork in place of the upstream URL.

```sh
git clone https://github.com/heckerpowered/Jvav.git
cd Jvav
```

Install CMake 3.30 or later, Ninja, Python 3 and a toolchain for C and C++. The project requests C++26. CMake fetches Boost and fast_io during configuration, so the first build needs network access.

For `-c` and `--emit-llvm`, install the LLVM development files before configuring. Put `llvm-config` on your `PATH` or add `-DLLVM_DIR=/path/to/lib/cmake/llvm` to the configuration command. With `-DMAMBA_ENABLE_LLVM=OFF`, the front end, [machine targets](src/stdlib/intrinsic/README.md#native-aarch64-objects), managed backends and language server still build.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
```

With Ninja, the compiler and language server are `build/project` and `build/lsp`. The native project and package managers are `build/lakers` and `build/heli`. On Windows, all four executables have the `.exe` suffix. See [KDJ](docs/kdj.md) for individual targets and installation. The compiler embeds [native support written in Jvav](docs/llvm.md#freestanding-programs).

### Work on the compiler

Save the [README example](README.md#compile-a-jvav-file) as `MathLib.jvav` in the repository root. Use the local compiler to check the file.

```sh
build/project MathLib.jvav
```

To debug the compiler in VS Code, install [CMake Tools](https://marketplace.visualstudio.com/items?itemName=ms-vscode.cmake-tools) and [CodeLLDB](https://marketplace.visualstudio.com/items?itemName=vadimcn.vscode-lldb). Select `project` as the CMake launch target, set `args` to `["MathLib.jvav"]` in [launch.json](.vscode/launch.json), build the target and press F5.

### Check a change

Choose checks that exercise the behavior you changed. The [LLVM guide](docs/llvm.md#external-functions) includes a native compile-and-link example. For the JVM and .NET backends, install a JDK and the .NET 8 SDK and run the [host toolchain checks](docs/managed.md#verification-with-the-host-toolchains).

```sh
python3 src/mamba/tests/managed/verify.py build/project
```

For editor changes, follow the [VSIX packaging instructions](src/vscode/README.md#build-the-extension). You can build a server-only package for editor work. To test running and debugging, include the compiler with its LLVM backend. For website changes, use the [local preview](docs/website/README.md#local-preview).

## Submit a pull request

Create a branch for your change and open a pull request against `main`. Keep unrelated cleanup separate so reviewers can follow the change. Explain the problem, the observable effect and how you checked it. Mention any relevant platforms or cases you could not cover.

When a change affects a documented command, example or language rule, update the corresponding guide. For changes to the specification, keep the English and Simplified Chinese editions aligned.

[CI](https://github.com/heckerpowered/Jvav/actions/workflows/ci.yml) builds the toolchain and VS Code extension on Linux x64, macOS arm64 and Windows x64. The `Compile` check summarizes the platform builds. Branch and pull request builds provide workflow artifacts.

Successful pushes to `main` publish development builds titled `Jvav 0.1.N` and tagged `v0.1.N`. If the workflows on `main` change before publication, the older build remains available as workflow artifacts. The next release lists changes since the previous release. Write commit subjects in English for this changelog.

The patch number `N` is the CI run number, shared with the VSIX. Reruns keep the same number. Other branches and pull requests also use run numbers, so releases can skip numbers.

## Publish the VS Code extension

Each platform builds a VSIX with the same Mamba and language server binaries as its toolchain archive. CI extracts the tools, starts the server and compiles a sample before uploading the package.

Marketplace publishing is off by default. To enable it for the upstream repository, a maintainer must complete these steps once.

1. In [Marketplace publisher management](https://marketplace.visualstudio.com/manage), open or create the publisher with ID `jvav`.
2. Add a [Trusted Publishing policy](https://code.visualstudio.com/api/working-with-extensions/publishing-extension#publish-with-github-actions-and-trusted-publishing) for owner `heckerpowered`, repository `Jvav` and workflow `ci.yml`. Leave the environment empty.
3. Set the [repository Actions variable](https://github.com/heckerpowered/Jvav/settings/variables/actions) `JVAV_PUBLISH_MARKETPLACE` to `true`.

On the next successful push to `main`, CI verifies the three VSIX checksums from the GitHub release and publishes them under `jvav.jvav` using OIDC. If an upload fails, rerun the failed job. It skips platforms already published for that version and stops if `main` has advanced.
