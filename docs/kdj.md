# Local development with KDJ

[Lakers](../src/lakers/) (`lakers`) creates projects, builds and runs them. [Helicopter](../src/helicopter/) (`heli`) manages local and remote source packages. Both are native C++ commands. Listing published packages and downloading sources require Git on `PATH`.

## Install and update

Both installers download a prebuilt KDJ from [GitHub Releases](https://github.com/heckerpowered/Jvav/releases) into your home directory.

### Windows x64

Run the [PowerShell installer](website/install.ps1) in Windows PowerShell 5.1 or PowerShell 7.

```powershell
irm https://jvav.heckerpowered.net/install.ps1 | iex
```

The installer adds `$HOME\.kdj\current\bin` to the current PowerShell session and your user PATH. It uses a directory junction to select the active release. No administrator privileges are required for a standard user profile on NTFS.

For a specific release, pass `-Version` directly to the installer. The example also uses `-NoModifyPath` to leave PATH unchanged. Replace the example version with a published KDJ version.

```powershell
$installer = [scriptblock]::Create((Invoke-RestMethod https://jvav.heckerpowered.net/install.ps1))
& $installer -Version 0.1.23 -NoModifyPath
```

For the short installation command, set `$env:KDJ_NO_MODIFY_PATH = '1'` before installing to skip PATH changes. You can then run `& "$HOME\.kdj\current\bin\kdj.cmd" --version` directly.

The packaged `kdj.cmd` runs the local updater with Windows PowerShell. If your organization restricts script execution, use the manual ZIP installation allowed by your environment.

### Linux x64 and macOS arm64

The [Bash installer](website/install.sh) needs Bash, curl, tar and either sha256sum or shasum.

```sh
curl -fsSL https://jvav.heckerpowered.net/install.sh | bash
```

The installer adds `~/.kdj/current/bin` to your Bash or Zsh startup file. To leave your startup files untouched, use `curl -fsSL https://jvav.heckerpowered.net/install.sh | KDJ_NO_MODIFY_PATH=1 bash`. For the current terminal or another compatible shell, run the export directly.

```sh
export PATH="$HOME/.kdj/current/bin:$PATH"
```

To install a specific tag, replace `bash` in the installation command with `bash -s -- <version>`.

### Update or switch releases

```sh
kdj --version
kdj update
```

Use `kdj update <version>` to select a specific release, including an earlier version. Only releases containing the KDJ updater and version file for your platform support this workflow.

The installer resolves the tag once and compares the archive's SHA-256 checksum with that release's `SHA256SUMS` before extraction. It checks the package contents and version before switching `~/.kdj/current`. Previous releases stay under `~/.kdj/versions` and can be selected again without downloading them. A failed download or checksum leaves the active version unchanged.

## Choose a language

Lakers and Helicopter use [Mamba's language packs](diagnostics.md) for help, diagnostics and status messages. Both forward the selected language to Mamba for every project and dependency. JSON keys, status codes and signal names stay the same in every language.

```sh
lakers --locale zh-CN --help
heli --locale en tree
lakers --language-pack translations/ja.mlang check
```

Use `--locale auto` to return to the environment default. Arguments after `lakers run --` go directly to the program.

## Compiler instance limits

Mamba defaults to 8192 instances across a template registry and 256 for a single template. The constant evaluator applies the same settings to its own specialization counters. Recursion depth checks remain independent. For large projects, adjust the limit named in the diagnostic after checking that type arguments stop changing.

| Scope | Mamba and Lakers option | Environment variable for Lakers and Mamba |
| --- | --- | --- |
| Overall | `--max-template-instances N` | `MAMBA_MAX_TEMPLATE_INSTANCES` |
| Per template | `--max-instances-per-template N` | `MAMBA_MAX_INSTANCES_PER_TEMPLATE` |

Use a positive decimal integer. Command-line values override the corresponding environment variables. Lakers forwards these options to the product compiler for `build`, `check`, `run` and `test`. To set limits for build scripts as well, use the environment variables. An unset or empty variable uses the default. These examples affect just one invocation in a POSIX shell.

```sh
lakers build --max-template-instances 16384 --max-instances-per-template 512
MAMBA_MAX_TEMPLATE_INSTANCES=16384 MAMBA_MAX_INSTANCES_PER_TEMPLATE=512 lakers check
mamba --max-template-instances 16384 --max-instances-per-template 512 example.jvav
```

## Build from source

After [configuring CMake](../CONTRIBUTING.md#build-from-source), build either target with `cmake --build build --target lakers` or `cmake --build build --target heli`. Lakers links the Helicopter resolver directly. Both use the [shared toolchain library](../src/toolchain/) to locate projects and call Mamba. They use `JVAV_COMPILER` when set. Otherwise they look for `mamba` beside the executable, then on `PATH`.

To stage a complete KDJ from a Release build, run these commands at the repository root.

```sh
cmake --build build --config Release --target kdj
cmake --install build --config Release --component KDJ --prefix "$PWD/build/kdj"
```

The installation includes `bin/jvav`, `bin/mamba`, `bin/lsp`, `bin/lakers`, `bin/heli` and `stdlib/`. Optional package sources are downloaded separately. On Windows the executables have the `.exe` suffix.

For [cross-compilation with Mamba](llvm.md#native-executables), KDJ release builds use `-DMAMBA_REQUIRE_LLD=ON`. The compiler embeds LLVM's ELF, Mach-O and COFF linkers. A source build can select a matching LLD package with `-DLLD_DIR=/path/to/lib/cmake/lld`. With the release toolchain's LLVM 20.1.8, CMake can also build the linker libraries from pinned upstream sources when the development package is missing.

## Use the Jvav shell

Run `jvav` in a terminal to start an interactive session. Enter ordinary Jvav declarations, statements and expressions. The shell waits for closing parentheses, brackets and braces. It displays a printable final expression automatically. Use `discard` to suppress the result.

```text
> val price = 21
> fun twice(n) = n * 2
> twice(price)
42
> price.let { it + 1 }
22
> :imports
import std.scope
> :quit
```

The session retains declarations and live values. Submitting a new line does not execute earlier statements again. A compilation error leaves the previous session intact. Use `:imports` to list the session's imports and `:quit` or EOF to exit. The interactive shell requires a native LLVM build and a host linker. It loads native code into the shell process and retains the loaded images until exit. An exit or a fatal error in that code can end the session.

Use `-e` for one command. With redirected standard input, `jvav` reads the entire stream as one program. Use `-i` to process successive submissions from a pipe.

```sh
jvav -e '6 * 7'
printf 'val n = 3\nn.let { it * 4 }\n' | jvav
```

These modes resolve names in the current scope and explicit imports first. For a missing name the shell looks up public standard library declarations for the host and asks Mamba to check candidate imports. If multiple namespaces work, write an explicit `import` to select one. The shell does not load a project, fetch packages or infer C/C++ header imports. A `.jvav` file keeps its normal import and output rules.

## Run a script

Use `jvav file.jvav` for a single source file. Top-level statements run once, before an optional global `main()`. The runner preserves the working directory, passes arguments after the filename to the process and returns its exit code. It does not read `build.jvav` or change project locks. Use `mamba file.jvav` to check the same file without executing it.

```sh
jvav --locale en hello.jvav
jvav hello.jvav -- first second
```

With Node.js on your path, `jvav --wasm hello.jvav` compiles a temporary [WebAssembly module](wasm.md) and runs it in Node.js. This mode accepts a single source file without script arguments.

## Create an application and a library

Add the KDJ `bin/` directory to your path. Use a build with LLVM and a host C linker for native applications.

```sh
lakers new geometry --lib
lakers new demo
cd demo
heli add --path ../geometry
```

Add the following function below `namespace geometry` in `../geometry/src/geometry.jvav`.

```jvav
pure fun area(width: int, height: int): int = width * height
```

Use it from `src/main.jvav`.

```jvav
import geometry
import std.io

fun main(): int {
    println(area(6, 7))
    return 0
}
```

`lakers run` builds the application and runs it in the project root. It should print 42. Changes to the library are visible on the next build. Use `lakers init` or `lakers init --lib` in an existing directory to keep the sources under `src/`. An existing build file is never replaced. From a subdirectory both tools look up the nearest project. Use `--project <directory>` to select a different root.

## Build and run

Lakers accepts `--progress=compact`, `--progress=plain`, `--progress=off`, `--progress=full` and `--progress=replay` on `build`, `check`, `run` and `test`. For a single script, place the option before the filename, as in `jvav --progress=off file.jvav`. The default [compact display](lexer.md#watching-the-pipeline) uses standard error. When Lakers links a host executable, the compiler hands progress over to the host linker and, on macOS debug builds, to debug symbol generation. Parallel artifact recipes share one list of active targets. Each product has its own compilation progress.

The application template calls `context.executable` in `build.jvav`. Declare a library with `context.library` to produce a relocatable object by default.

```jvav
import std.build

fun build(context: build_context) {
    context.library("geometry") {
        version = "0.1.0"
    }
}
```

| Command | Effect |
| --- | --- |
| `lakers check` | Restore dependencies and check the root and its packages together. |
| `lakers build` | Produce a debug executable or library object in `.lakers/build/<host>/debug/`. |
| `lakers build --release` | Optimize native code with `-O2` in a separate release directory. |
| `lakers build --target aarch64_windows` | Build for Windows on ARM64 and write the result under `.lakers/build/aarch64_windows/debug/`. |
| `lakers build --emit object` | Request a specific output. Other choices are `driver`, `llvm`, `jvm`, `msil` and `wasm`. Mixed C++ roots support only checks and executables. |
| `lakers build --target x86_64_windows --emit driver --test-sign` | Build a [test-signed kernel driver](windows-sysroot.md#test-sign-a-driver) and export its public certificate. |
| `lakers run --release -- a b` | Launch the new host executable with two arguments. A failed build never launches an older binary. |
| `lakers test` | [Run the root project’s tests](#run-tests) in separate host processes. |
| `lakers clean` | Remove all build configurations and the workspace's compiled scripts and cached descriptions. Keep sources, locks and Git snapshots. |
| `lakers metadata --json` | List root sources, ordered packages, their sources and missing dependencies without fetching or updating locks. |

Set `JVAV_COMPILER` or `JVAV_LINKER` to an executable path to override tool discovery. A Windows release build can use Mamba's direct executable output. Native host debug builds use the host linker. The editor passes its own compiler and linker settings.

The program inherits standard streams. Launcher messages go to standard error. A normal exit forwards the program's exit code, including nonzero values. A Unix signal returns 128 plus its number. `lakers run --report result.json` writes a new file with a version and status (`exited`, `crashed`, `terminated`, `interrupted`, `launch_failed` or `build_failed`) and, when applicable, an exit code, signal or Windows exception code. Use a fresh filename. Windows process status alone cannot distinguish an explicit return of a known exception code from that exception.

## Run tests

Add a file such as `src/math_tests.jvav` to an application or library. Import [`std.testing`](../src/stdlib/testing/testing.jvav) to use its annotations and assertions. The compiler recognizes these specific types, so a custom annotation named `test` has no effect on discovery.

```jvav
import std.testing

[test]
fun addition() {
    assert_equals(4, 2 + 2)
}

[test, timeout(1000)]
fun positive() {
    assert_true(3 > 0)
}

[test, ignore("Waiting for fixtures")]
fun pending() {
    fail()
}
```

| Command | Effect |
| --- | --- |
| `lakers test` | Build one native test executable and run the selected tests in source order. |
| `lakers test --list` | List names, including ignored tests, without launching the program. Dependency resolution and build scripts still apply. |
| `lakers test addition` | Select names containing `addition`. Matching is case-sensitive and includes the namespace. A filter with no matches reports an error. |
| `lakers test --release` | Optimize the test executable. Assertions remain active. |

Combine the filter with `--list`, `--release`, `--locked` or `--offline`. The test command targets the host. It discovers safe, non-generic, parameterless top-level functions returning `void` in the root project's sources, including private functions. Leave the application entry point unmarked. Dependencies are available to the tests and their own tests are excluded.

Each selected test starts in the project root with fresh process state and inherited standard streams. Top-level initialization runs in every process. Files, external services and other persistent resources are shared. The test executable has a separate entry point and does not replace ordinary build outputs. Ordinary builds still compile the declarations under `src/`.

Use `assert_true(condition)`, `assert_false(condition)`, `assert_equals(expected, actual)`, `assert_not_equals(expected, actual)` or `fail()`. A failed assertion throws `assertion_error`. An uncaught exception, nonzero exit, crash or timeout fails that test. The remaining tests continue. A positive timeout counts milliseconds from process launch, including startup. Without `[timeout]` there is no deadline. An ignored test starts no process.

Lakers returns 0 for a successful run, including an empty suite, and 1 for test or build failures. Invalid command syntax returns 2.

## Build scripts

Define `fun build(context: build_context)` in `build.jvav`. Call `context.executable`, `context.library` or [`context.driver`](windows-sysroot.md#test-sign-a-driver) to declare each product. No return value is required. Mamba compiles this file separately for the host, runs it in the directory containing the script and then discovers sources under `src/`. The script can use ordinary Jvav functions, read files, generate sources and choose dependencies at run time.

The configuration parameter has type `library.() -> void` or `project.() -> void`. The product is `this` inside the receiver closure. Its opening brace goes on the same line as the call. The block runs once, immediately after registration. Inside the block, assign fields such as `version` and call methods such as `package("vulkan")` directly on the product. You can still read `context` and refer to earlier declarations. Assign the expression to a local when another product needs the [configured library](#multiple-build-products). Calls without a block still accept an optional version argument.

This example enables a local library when the package's `features.txt` contains at least one byte. An absent file selects the default configuration.

```jvav
import std.build
import std.io
import std.io.file

fun build(context: build_context) {
    context.executable("demo") {
        rerun_if_changed(path: "features.txt")
        try {
            val features = file.open("features.txt")
            if (features.bytes.length != 0) dependency(path: "../geometry")
        } catch (file_error.not_found) {
            println("Using default features")
        }
    }
}
```

Each product has its own dependencies. All references to a product share its list. Lakers resolves each package description before compilation. Script output goes to standard error, so a command's JSON or output path stays on standard output. An unsuccessful script stops resolution before the lock is updated. Changes the script makes to other files persist.

**Run build commands only for trusted code.** Scripts from the root and its dependencies run with your user permissions. Project checks and commands that resolve or describe packages can execute them too. `--locked`, `--offline` and `--read-only` govern how the package manager handles locks and downloads. They do not restrict code inside a script. Keep Git snapshots immutable. Use `lakers metadata --json --sources-only` to list sources from the last locked graph without executing scripts or fetching packages.

Scripts returning `project` or `library` remain supported. In that form the return value selects the sole product. Existing `consteval fun build` declarations continue to use the compile-time evaluator and work without a native backend. Remove `consteval` to use runtime operations. The native script needs an LLVM-enabled Mamba with a host linker such as the one bundled in KDJ. Even when producing JVM, MSIL or cross-compiled output, the script runs on the build machine.

### Per-product native settings

An ordinary build function can configure each application or library independently. This example produces a statically linked x86-64 ELF file.

```jvav
import std.build

fun build(context: build_context): project {
    val kernel = executable("kernel")
    kernel.target = x86_64
    kernel.environment = freestanding
    kernel.red_zone = false
    kernel.simd = false
    kernel.code_model = kernel_model
    return kernel
}
```

In a build function returning `void`, use `context.executable("kernel")` or `context.library("kernel")` to register the product. A library emits an object file by default. Source dependencies are compiled with the consuming product's settings. The build script itself runs on the host.

| Field | Default | Effect |
| --- | --- | --- |
| `target` | Requested platform | `x86_64` or `aarch64` selects the architecture. A complete target string such as `"x86_64_linux"` selects both architecture and platform. An explicit command-line target overrides the product target and environment. |
| `environment` | Inherited | `freestanding` selects standalone ELF and the freestanding provider. |
| `red_zone` | Target ABI | `false` disables use of the red zone throughout generated code. |
| `simd` | Target features | `false` limits generated code to general-purpose registers. Floating-point or vector operations that survive optimization are diagnosed. |
| `code_model` | LLVM default | `small_model`, `kernel_model` or `large_model`. The kernel model requires x86-64 Linux or standalone ELF. On AArch64 the large model requires standalone ELF. |
| `allocation_failure` | `terminate_allocation_failure` | Set `propagate_allocation_failure` to [propagate allocation errors](llvm.md#native-allocation) in the product and its source dependencies. |
| `subsystem` | `console_subsystem` | For [Windows applications](windows-sysroot.md#choose-the-application-subsystem), select `windows_subsystem` to start without a console. Override with `--subsystem windows` or `--subsystem console` on `lakers build` or `lakers run`. |

The standalone targets are `x86_64_freestanding` and `aarch64_freestanding`. With the default layout a standalone executable requires an external `_start` function, for example `[export("_start")]` on the platform entry. The entry is responsible for the stack, global initialization and control transfer. The ELF has no host startup code or default system libraries. The code model controls address generation and does not place the image at a particular address.

`lakers metadata --json` includes the product's explicit settings under `native`. The `build_context` flags describe the incoming request. Source conditions such as `#if target.freestanding` use the resolved product target.

To let callers recover from allocation failure, set the policy on each native product that needs it. Use an ordinary `fun build` for field assignments. Legacy `consteval fun build` scripts use the default unless Mamba receives a command-line override. The build script itself keeps the terminating default.

```jvav
import std.build

fun build(context: build_context) {
    context.executable("app") {
        allocation_failure = propagate_allocation_failure
    }
}
```

The resolved setting is available as `#if target.allocation_failure == "propagate"`. Rebuild source dependencies with the same setting because inferred exception signatures and default container types can change.

### Custom ELF layouts

For a standalone executable, import `std.build.link` in `build.jvav` and configure the product before returning it. Both `layout` and `linker_script` require an ordinary `fun build`. The `consteval` evaluator cannot assign these product settings. This example maps the first virtual page to physical address `0x200000`. The loader must establish that mapping before transferring control to `boot_entry`.

```jvav
import std.build
import std.build.link

fun build(context: build_context): project {
    val kernel = executable("kernel")
    kernel.target = x86_64
    kernel.environment = freestanding
    kernel.code_model = kernel_model
    kernel.red_zone = false
    kernel.simd = false
    kernel.layout {
        entry = "boot_entry"
        address = 0xffffffff80000000
        load_address = 0x200000
        segment("code", execute: true) {
            section(".text", align: 4096) {
                keep(".boot")
                include(".text", ".text.*")
            }
        }
        segment("constants") {
            section(".rodata", align: 4096) { include(".rodata", ".rodata.*") }
        }
        segment("data", write: true) {
            section(".data", align: 4096) { include(".data", ".data.*", ".got", ".got.*") }
            section(".bss", align: 4096, noload: true) {
                symbol("bss_start")
                include(".bss", ".bss.*")
                symbol("bss_end")
            }
            section(".stack", align: 4096, noload: true) {
                symbol("stack_bottom")
                reserve(64 * 1024)
                symbol("stack_top")
            }
        }
        discard_sections(".comment", ".note.*")
    }
    return kernel
}
```

Set the virtual base (default zero) and optional physical base before declaring sections. Each section inherits the difference between the bases. The named arguments `address` and `load_address` override placement for one section. For optional addresses, the maximum `uint64` value means to inherit placement. All sizes are bytes. Alignments must be positive powers of two. A `noload` section reserves memory without storing its contents in the file.

For automatic program headers, put every `section` directly in `layout`. For explicit permissions, group all sections in `segment` blocks. Each block declares one readable load segment by default. A segment may enable writing or execution. The author must account for any unmatched sections the linker places automatically.

Input patterns match in declaration order. Use `include` for ordinary inputs, `keep` to retain matching inputs through garbage collection, and `discard_sections` to remove matching inputs. Patterns accept `*` and `?`. A source-level `[section]` supplies an input name. A source-level `[keep]` roots the definition independently of a layout's retention rules.

In kernel code, import `std.link` and use a constant symbol name. `symbol_address` returns a `uintptr` without reading memory. For example, the stack occupies the half-open range from `stack_bottom` to `stack_top`.

```jvav
import std.link

[section(".boot"), export("boot_entry")]
private fun boot() { while (true) {} }

[export]
fun stack_size(): uintptr = symbol_address("stack_top") - symbol_address("stack_bottom")
```

To use an existing script, replace the whole `layout` block with `kernel.linker_script = "kernel.ld"`. Paths resolve relative to the package directory. Supply an `ENTRY` directive for a custom entry point. Lakers tracks changes to the script. Inspect `native.layout` or `native.linkerScript` in `lakers metadata --json`. For separate linking, use `lakers build --emit object`.

### Package conditions

An ordinary `fun build` can set a boolean, integer or string for [conditional compilation](lexer.md#conditional-compilation). Both `project` and `library` support `define`. Omitting the value sets it to true.

```jvav
import std.build

fun build(context: build_context) {
    context.executable("demo") {
        define("ENABLE_LOGGING", !context.release)
        define("API_VERSION", 3)
        define("FLAVOR", "desktop")
    }
}
```

In `src/main.jvav` the same names can guard declarations, imports and statements.

```jvav
#if ENABLE_LOGGING && API_VERSION >= 3
#warning "Logging is enabled"
#endif

fun main(): int = 0
```

Each package receives only its own definitions. A source file may add or remove names locally. A dependency may use the same name with a different value. The script itself is compiled as a host program in the debug profile. Use `context` inside the script to inspect the requested output. A project definition cannot influence compilation of the script that creates it.

`lakers metadata --json` reports definitions under `defines` on the root and package entries. `--sources-only` reads the last successful snapshot for the selected target and profile without executing scripts. A cold or cleaned cache, or an edited script, may have no snapshot. Build again after changing watched inputs to update the snapshot. Values are stored in the user cache and visible to project tools. Keep secrets out of definitions.

### Incremental build scripts

Mamba caches the host program and the last successful package description separately. With unchanged inputs it skips the script, including its output and side effects. An input change reruns the existing program. Editing `build.jvav` or changing the compiler rebuilds the program. Different workspaces, packages, targets and debug or release profiles have separate entries.

By default Mamba tracks file names, sizes and modification times under the package directory, skipping `.git`, `.lakers` and `jvav.lock`. Declare inputs on the corresponding application or library to replace this scan with just those inputs. The script itself is always tracked.

```jvav
context.executable("demo") {
    rerun_if_changed(path: "schemas")
    rerun_if_changed(path: "src/generated.jvav")
    rerun_if_env_changed(name: "DEMO_FEATURES")
}
```

- Paths are relative to the package directory unless absolute. Mamba checks file contents and metadata, including files in subdirectories. Creating a missing path or deleting a watched file triggers another run. Include generated files when the script needs to recreate missing outputs.
- Declare each environment variable the script reads. An unset variable and an empty value are distinct. The cache fingerprints the watched values without recording them in the input list.
- If the script reads the clock, queries remote data or must always produce a side effect, call `rerun_always()` in the block. This disables reuse of the description and still allows reuse of the compiled program.
- A cache hit still discovers current sources and resolves package dependencies. Editing an unlisted source can change the application without rerunning the script. `--sources-only` skips script execution even on a cold cache.

The cache lives under `jvav-build-scripts` in the user cache directory. On Unix, an absolute `XDG_CACHE_HOME` takes precedence over `~/Library/Caches` on macOS or `~/.cache` elsewhere. Windows uses `LOCALAPPDATA`. Run `lakers clean` to clear the current workspace's entries, including its dependency scripts. A failed run is retried on the next request. Without a usable cache, Mamba can run scripts in a temporary directory.

### Build multiple executables into one artifact

A runtime project script can declare inputs with `context.executable` and install one result with `app.install`. For example, [mini-os](../examples/mini-os/build.jvav) builds two firmware applications and installs one bootable disc.

```jvav
import std.build
import std.build.artifacts
import std.build.images

fun build(context: build_context): project {
    val app = project("mini_os")
    if (context.uefi) return app

    val esp = fat16_image()
    esp.add("EFI/BOOT/BOOTX64.EFI", context.executable("BOOTX64.EFI", target: "x86_64_uefi"))
    esp.add("EFI/BOOT/BOOTAA64.EFI", context.executable("BOOTAA64.EFI", target: "aarch64_uefi"))
    try app.install(iso9660(esp), "Hello-Jvav.iso")
    return app
}
```

Run `lakers build` in the project directory. It prints the installed file path. Inputs appear alongside it. The default build resolves the project separately for each declared native target, honors the selected profile and runs up to four compilers in parallel. Use `lakers check` to check each target without packaging. Explicit `--target` or `--emit` selects the normal single-target path. Mixed C++ inputs and launching the packaged file with `lakers run` are unsupported.

A recipe is a Jvav value with two methods.

- `inputs()` returns an iterable of `artifact` values. Use portable file names containing ASCII letters, digits, underscores, hyphens and interior dots. Names are unique ignoring case. Multiple uses of the same name and target share one compilation.
- `write(directory: string, output_path: string)` reads the named inputs from a temporary directory and creates the specified output. Throw if writing or closing fails. Lakers publishes the result only after the script succeeds.

The build function can run both during project resolution and again to write the artifact. Put output side effects inside `write`. Declare any additional recipe files and environment variables as [script inputs](#incremental-build-scripts). Lakers checks source and output contents before reusing executable inputs. The packaging cache also tracks the script, watched inputs and executable contents. `rerun_always()` disables packaging reuse.

## Cross-compile a project

Use the same `--target` and `--release` settings for package resolution, checks and builds. Lakers passes them to the root build script and every dependency. For example, run these commands in the application directory.

```sh
heli install --target aarch64_linux --release
lakers check --target aarch64_linux --release --locked --offline
lakers build --target aarch64_linux --release --locked --offline
lakers metadata --target aarch64_linux --release --json
```

| System | x86-64 | ARM64 | Application | Object |
| --- | --- | --- | --- | --- |
| Windows | `x86_64_windows` | `aarch64_windows` | `.exe` | `.obj` |
| Linux | `x86_64_linux` | `aarch64_linux` | No suffix | `.o` |
| macOS | `x86_64_darwin` | `aarch64_darwin` | No suffix | `.o` |
| Android | `x86_64_android` | `aarch64_android` | `.so` | `.o` |
| iOS / iPadOS device | — | `aarch64_ios` | `.dylib` | `.o` |
| UEFI | `x86_64_uefi` | `aarch64_uefi` | `.efi` | `.obj` |

See [native sysroots](native-sysroots.md) for mobile library integration and the firmware entry point. A Lakers library project still defaults to an object file.

An explicit native target writes to `.lakers/build/<target>/<debug-or-release>/`. The short forms `aarch64` and `x86_64` select the host operating system. For pure Jvav applications, Mamba uses its [embedded LLD drivers](llvm.md#native-executables). The host linker and `JVAV_LINKER` do not participate. A direct Windows debug executable uses `-O0` without `-g`. Use a host debug build for Windows debugger symbols.

For Windows x64 and ARM64, the [built-in Windows sysroot](windows-sysroot.md) lets pure Jvav applications call the covered system APIs without installing the Windows SDK or MinGW.

Use `--emit object` or `--emit llvm` with a native target. The options `--emit jvm`, `--emit msil` and `--emit wasm` select their own targets. The Wasm module goes under `.lakers/build/wasm/<debug-or-release>/`. Mixed C++ projects retain [Mamba's separate toolchain requirements](llvm.md). `lakers run` and editor launches always build for the host.

The [build context](../src/stdlib/build/project.jvav) provides the flags `windows`, `linux`, `darwin`, `android`, `ios`, `uefi`, `aarch64`, `x86_64`, `jvm`, `msil`, `wasm` and `release`. Managed outputs leave all native flags false. The release flag follows `--release`, independently of optimization flags. A conditional script can select a different package for each target.

```jvav
import std.build

fun build(context: build_context) {
    context.executable("demo") {
        if (context.windows && context.aarch64) {
            dependency(path: "../windows_arm64")
        }
        if (context.release) {
            dependency(path: "../telemetry")
        }
    }
}
```

## Multiple build products

A single product uses `src/`. With several declarations, place each product's sources in `<name>/src/` beside the shared `build.jvav`. In this example `graphics/src/` holds a library and `demo/src/` contains the application entry point.

```jvav
import std.build

fun build(context: build_context) {
    val graphics = context.library("graphics") {
        version = "1.0.0"
        package("vulkan")
    }
    context.executable("demo") {
        version = "1.0.0"
        dependency(graphics)
    }
}
```

Use `lakers build` or `lakers check` for all products and `heli install` to restore them. Use `--product demo` to select a single product, for example `lakers run --product demo` or `heli add --product demo ./vendor/geometry-0.1.0.jpkg`. The platform option `--target aarch64_windows` is independent of product selection. Single-output commands default to the first declared executable or driver, then the first library. Use `heli pack --product NAME` when there are several libraries.

The `std.build.artifacts` import reserves `context.executable(name, target: ...)` for recipe inputs. With that import, use `context.application(name) { ... }` to declare an application.

## Local .jpkg archives

In a library project, declare its version and optional metadata in `build.jvav`.

```jvav
import std.build

fun build(context: build_context) {
    context.library("geometry") {
        version = "0.1.0"
        description = "Geometry primitives"
        license = "MIT"
    }
}
```

Run `heli pack` to create `.lakers/packages/geometry-0.1.0.jpkg`. Use `heli pack --product graphics --output-dir dist` to select a library and an output directory for CI. The command prints the archive path. A GitHub Actions workflow can upload that file as a release asset.

Copy the archive into the consuming project, for example under `vendor/`, and run

```sh
heli add ./vendor/geometry-0.1.0.jpkg
lakers build --locked --offline
```

This writes `dependency(path: "vendor/geometry-0.1.0.jpkg")` inside the application block. You can also add the line yourself and run `heli install`. Keep the archive at that relative path on every checkout. The lock records its SHA-256 digest. A locked restore rejects changed bytes before running the package script. Only install trusted packages. Build scripts execute with your account's permissions.

The version 1 format uses deterministic, uncompressed ZIP entries. It includes `manifest.json`, `build.jvav`, the library's Jvav sources and optional `runtimes.json`, `LICENSE` and `README.md`. Use `heli pack` to create the archive. Repacking with a generic ZIP utility can change the format. Local path dependencies, sibling product dependencies and C++ sources cannot be packaged. Named and Git dependencies are resolved at install time. A fully offline build requires cached dependencies and target runtime archives.

## Named packages

Run `heli list` to read the package names under [packages/](https://github.com/heckerpowered/Jvav/tree/main/packages) at the remote repository's default revision. It works outside a project and runs no build scripts. The package sources are distributed separately from KDJ and the VSIX.

Inside a project, choose either workflow. For example, to add SQLite support with the CLI, run

```sh
heli add sqlite
heli tree
```

To declare the same dependency manually, edit `build.jvav` and run `heli install`. A normal Lakers build also restores missing dependencies.

```jvav
import std.build

fun build(context: build_context) {
    context.executable("demo") {
        package("sqlite")
    }
}
```

The first installation fetches the named directory from `https://github.com/heckerpowered/Jvav.git` and caches it in `.lakers/git/`. Projects and libraries can select a branch, tag or full commit with `package("sqlite", rev: "main")`, equivalent to `heli add sqlite --rev main`. The default is `HEAD`. Use `heli list --rev main` to inspect that revision.

Commit `build.jvav` and `jvav.lock`. Each named package has its own pinned commit and source checksum. Use `heli update sqlite` to follow a moving revision or `heli remove sqlite` to remove the direct dependency. On a fresh checkout, run `heli install --locked` with network access. With the snapshot cached, `lakers build --locked --offline` needs no Git fetch.

CSV is part of the [standard library](../src/stdlib/README.md#csv). To migrate an existing project, remove the CSV dependency from the product and replace `import csv` with `import std.serialization.csv`. Existing calls to `parse_csv(text)` still work.

| Package | Included operations | Windows | Linux | macOS |
| --- | --- | --- | --- | --- |
| [sqlite](../packages/sqlite/src/sqlite.jvav) | Open databases, prepare SQL, bind values and read rows | `sqlite3.dll` | `libsqlite3.so.0` | `libsqlite3.dylib` |
| [zstd](../packages/zstd/src/zstd.jvav) | Compress and decompress buffers, inspect frame sizes | `libzstd.dll` | `libzstd.so.1` | `libzstd.1.dylib` |
| [vulkan](../packages/vulkan/) | Vulkan 1.0–1.4, graphics and compute pipelines, swapchains and extension dispatch | `vulkan-1.dll` | `libvulkan.so.1` | `libvulkan.1.dylib` |
| [glfw](../packages/glfw/src/glfw.jvav) | Create windows, process events, query keys and create Vulkan surfaces | `glfw3.dll` | `libglfw.so.3` | `libglfw.3.dylib` |

The four native packages expose C APIs for desktop LLVM targets. For a library that Lakers does not [install with your application](#runtime-libraries-for-an-explicit-target), make it available to the platform loader on the target machine. The first call to a missing library or export raises [`dynamic_import_error`](llvm.md#dynamic-native-imports). Pointer operations require `unsafe` and follow the native API's ownership rules.

Use [SQLite's prepared statement API](https://www.sqlite.org/c3ref/stmt.html) to bind parameters and iterate over query results. For [zstd](https://github.com/meta/zstd/blob/dev/lib/zstd.h), check the result of each compression or decompression call with `ZSTD_isError` before using it as a byte count.

Use `heli add vulkan` and `import vulkan` to call `enumerate_devices()` without raw pointers. The [vulkan-info example](../examples/vulkan-info/) prints device names, API versions and image limits. It requires a Vulkan loader and a compatible driver. Use [bound instance and device methods](../packages/vulkan/README.md#working-with-a-bound-device) to call core and extension commands with named structure fields and spans.

The [managed compute API](../packages/vulkan/README.md#running-a-compute-shader) accepts `compute_data` or a writable span and needs no caller-side `unsafe` block. Use built-in integer operations or load a [supported elementwise shader](../packages/vulkan/README.md#loading-a-shader). For repeated dispatches, [prepare a task](../packages/vulkan/README.md#reusing-a-device-and-task) once to reuse its GPU resources. For native rendering, [device_resources and the frame operations](../packages/vulkan/README.md#recording-and-presenting) support scoped allocation, command submission and presentation.

For a Vulkan window, also run `heli add glfw`. Use [GLFW's required extensions](https://www.glfw.org/docs/latest/group__vulkan.html) when [creating the instance](https://docs.vulkan.org/refpages/latest/refpages/source/vkCreateInstance.html). The separate [`std.vulkan` shader namespace](llvm.md#vulkan-shaders) is for compiling shaders to SPIR-V.

Each directory in [packages](../packages/) is a standalone library with its own `build.jvav` and `src/`. To distribute a library independently, put those two entries at the root of a Git repository and use [Git packages](#git-packages). For named packages, match the directory and library names. Reference other named packages with `package` since each downloaded directory forms its own source tree.

### Runtime libraries for an explicit target

With `package("sqlite")` in the application block, run `lakers build --target aarch64_windows` from any supported host. Lakers places the ARM64 `sqlite3.dll` beside the executable in `.lakers/build/aarch64_windows/debug/`. Distribute both files. The host needs no Windows installation.

For an offline build, fetch the same target and profile in advance.

```sh
heli install --target aarch64_windows --release
lakers build --target aarch64_windows --release --locked --offline
```

| Package | Targets with automatic runtime downloads | Source |
| --- | --- | --- |
| [sqlite](../packages/sqlite/runtimes.json) | x86-64 and ARM64 Windows, x86-64 and ARM64 glibc Linux | [SQLite Windows DLLs](https://www.sqlite.org/download.html) and [SQLite_jll Linux builds](https://github.com/JuliaBinaryWrappers/SQLite_jll.jl/releases/tag/SQLite-v3.55.0%2B0) |
| [glfw](../packages/glfw/runtimes.json) | x86-64 Windows, Intel and Apple silicon macOS | [GLFW binary releases](https://www.glfw.org/download.html) |

An explicit target selects the same files even when it matches the host. Without `--target`, or when the package has no entry for the selected target, the application uses the system loader as before. Vulkan still requires a target-side loader and driver. This feature covers single-target application builds. Checks, metadata queries, object files and custom artifact recipes skip runtime downloads.

Helicopter reads each dependency's optional `runtimes.json` alongside `build.jvav`. Each target maps dynamic import filenames to an HTTPS `url` ending in `.zip` or `.tar.gz`, the archive's lowercase hex `sha256`, and the exact `member` path of a regular file inside it. See the manifests linked above for examples. Run `heli resolve --json --read-only --target x86_64_windows` to inspect the selected URLs of locally available packages without downloading archives.

The lock pins the entire runtime manifest. Helicopter uses `curl` on the host, checks the archive digest and caches it under `.lakers/runtimes/`. Cached archives are checked again on each restore and survive `lakers clean`. Lakers extracts only the requested files using `tar` (or `unzip` for ZIP files on Linux). A missing offline archive, a checksum mismatch or conflicting sources for the same output filename stops the build.

## Declare and restore dependencies

The only hand-written configuration is `build.jvav`. After running `heli add --path ../geometry`, the application script looks like this.

```jvav
import std.build

fun build(context: build_context) {
    context.executable("demo") {
        version = "0.1.0"
        dependency(path: "../geometry")
    }
}
```

Mamba evaluates each script with the selected target flags. Each local path is relative to its declaring script. The referenced project supplies the package name and version. A package can expose several namespaces. Use its package name with `heli remove` or `heli why`, and its namespace with `import`.

The one-argument forms `context.executable("demo")` and `context.library("geometry")` default to version `0.1.0`. Versions have three nonnegative decimal components. Dependency package names start with an ASCII letter and may also contain digits, underscores and hyphens.

`heli add` and `heli remove` can edit simple product blocks containing literal metadata and direct dependency calls. Use `--product NAME` to choose a block. Explicit calls on a local variable and the previous return-based form are still supported. Helicopter uses Mamba's syntax ranges and evaluates the proposed edit before replacing the script. For computed paths, helper calls or conditional dependencies, edit the script directly. Use `heli install` to refresh the lock afterwards.

To migrate a project that used separate package settings, declare the product by name and set its version in the block and add one call per local path. Start with the leaf libraries. The tools only read build scripts. Existing package settings are never imported or deleted automatically. Regenerate the lock after migration.

- `heli tree` shows shared nodes with `(*)`. `heli why geometry` shows each path to that package.
- `heli remove geometry` removes the direct edge. A remaining transitive dependency still participates in the build.
- `heli install` and normal builds regenerate stale locks and reuse existing Git pins. `heli update` refreshes Git revisions and local versions. Supply a package name to update only that Git dependency while resolving the graph.
- Commit `jvav.lock` and ignore `.lakers/`. The lock covers package identities, relative paths, evaluated description fingerprints and edges. Local source edits do not change the lock. Each root owns its lock and ignores locks inside dependencies.
- `--locked` requires a matching lock when dependencies or a lock file are present. `--offline` prevents Git fetches and runtime downloads. Combine them for an offline build of a previously installed graph. After an interrupted update run `heli install` to reconcile the lock with the surviving build script.
- `heli resolve --read-only --json` reports the plan without updating the lock or fetching dependencies. Omit `--read-only` to restore before printing it.

Dependencies supply Jvav files under `src/`. Mamba skips nested projects, sorts files within a package and compiles dependencies before their consumers, breaking ties by package name. Cycles and different sources for one name are errors. Packages cannot contribute C++ files, a program entry point, unnamed or standard namespaces, or a namespace owned by a different package. Public transitive declarations may be visible because all files share one compilation.

## Git packages

Use a public HTTPS repository containing `build.jvav` and `src/` at its root. Replace the example URL and tag with your own.

```sh
heli add --git https://github.com/example/geometry.git --rev v1.0.0
heli tree
heli why geometry
heli install --locked
lakers build --locked --offline
```

This adds `dependency(git: "https://github.com/example/geometry.git", rev: "v1.0.0")`. Omitting `--rev` or the `rev` argument selects `HEAD`. You can also specify a branch, a tag or a full lowercase 40-digit commit ID. Use `heli update geometry` to follow a moving branch and `heli remove geometry` to remove the dependency. For a local Git repository, the root project can use an absolute `file:///` URL.

Helicopter stores snapshots in `.lakers/git/`. A version 3 lock records the repository, requested revision, resolved commit and a SHA-256 digest of the checked-out files. Different dependency graphs can coexist by target and build profile. For a new target Helicopter reuses pins from existing profiles. A matching graph can satisfy `--locked` across targets. Local-only projects continue to use version 2. Pass the same target options to `heli install` as to the build when the script selects different dependencies. A cold `--locked` install can fetch the pinned commit. An offline build requires the corresponding cached files. `lakers clean` preserves these Git snapshots.

The Git subprocess uses an isolated configuration with prompting disabled. Use HTTPS URLs without credentials, query strings or fragments. Git packages may depend on other HTTPS packages and on paths inside their own repository. Symlinks and submodules are unsupported. A missing or modified cache entry cannot silently replace a locked snapshot. To recover a modified entry, move its directory out of the cache and run `heli install --locked`.

Editor indexing, `heli tree`, `heli why`, `heli resolve --read-only --json` and `lakers metadata --json` never fetch sources. The JSON commands report uncached dependencies in `missing` and identify the selected configuration in `profile`, for example `aarch64_linux/release`. Run `heli install` before indexing a fresh checkout. Launching a project from the editor runs a normal host build and can fetch dependencies.

The low-level `mamba --project` command works independently for projects with no declared packages. Lakers obtains output metadata with `--describe-project --json` and supplies resolved package roots with `--dependency-plan`. The description retains `packageVersion` and `dependencyPaths` for local paths. `dependencySources` lists all dependencies in declaration order as local path strings, objects with `package` and `rev`, or objects with `git` and `rev`. The `--script-only` modifier evaluates an edit before publication. After resolving dependencies, Lakers uses Mamba's `--sources-only` to list, check or compile the files of the complete plan without executing the root again.
