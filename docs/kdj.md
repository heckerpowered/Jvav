# Local development with KDJ

[Lakers](../src/lakers/) (`lakers`) creates projects, builds and runs them. [Helicopter](../src/helicopter/) (`heli`) manages local and Git source packages. Both are native C++ commands. Fetching a Git package requires Git on `PATH`. There is no package registry.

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

## Build from source

After [configuring CMake](../CONTRIBUTING.md#build-from-source), build either target with `cmake --build build --target lakers` or `cmake --build build --target heli`. Lakers links the Helicopter resolver directly. Both use the [shared toolchain library](../src/toolchain/) to locate projects and call Mamba. They look for `mamba` or the development binary `project` beside the executable, then for `mamba` on `PATH`. Set `JVAV_COMPILER` to select a different compiler.

To stage a complete KDJ from a Release build, run these commands at the repository root.

```sh
cmake --build build --config Release --target kdj
cmake --install build --config Release --component KDJ --prefix "$PWD/build/kdj"
```

The installation includes `bin/jvav`, `bin/mamba`, `bin/lsp`, `bin/lakers`, `bin/heli` and `stdlib/`. On Windows the executables have the `.exe` suffix.

For [cross-compilation with Mamba](llvm.md#native-executables), KDJ release builds use `-DMAMBA_REQUIRE_LLD=ON`. The compiler embeds LLVM's ELF, Mach-O and COFF linkers. A source build can select a matching LLD package with `-DLLD_DIR=/path/to/lib/cmake/lld`. With the release toolchain's LLVM 20.1.8, CMake can also build the linker libraries from pinned upstream sources when the development package is missing.

## Run a script

Use `jvav file.jvav` for a single source file. Top-level statements run once, before an optional global `main()`. The runner preserves the working directory, passes arguments after the filename to the process and returns its exit code. It does not read `build.jvav` or change project locks. Use `mamba file.jvav` to check the same file without executing it.

```sh
jvav --locale en hello.jvav
jvav hello.jvav -- first second
```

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

The application template returns a `project` from `build.jvav`. A library can select a relocatable object as its default Lakers output.

```jvav
import std.build

fun build(context: build_context): library {
    return library("geometry", "0.1.0")
}
```

| Command | Effect |
| --- | --- |
| `lakers check` | Restore dependencies and check the root and its packages together. |
| `lakers build` | Produce a debug executable or library object in `.lakers/build/<host>/debug/`. |
| `lakers build --release` | Optimize native code with `-O2` in a separate release directory. |
| `lakers build --target aarch64_windows` | Build for Windows on ARM64 and write the result under `.lakers/build/aarch64_windows/debug/`. |
| `lakers build --emit object` | Request a specific output. Other choices are `llvm`, `jvm` and `msil`. Mixed C++ roots support only checks and executables. |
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

Define `fun build(context: build_context)` in `build.jvav`. Return a `project` for an application or a `library` for a library. Mamba compiles this file separately for the host, runs it in the directory containing the script and then discovers sources under `src/`. The script can use ordinary Jvav functions, read files, generate sources and choose dependencies at run time.

This example enables a local library when the package's `features.txt` contains at least one byte. An absent file selects the default configuration.

```jvav
import std.build
import std.io
import std.io.file

fun build(context: build_context): project {
    val app = project("demo")
    app.rerun_if_changed(path: "features.txt")
    try {
        val features = file.open("features.txt")
        if (features.bytes.length != 0) app.dependency(path: "../geometry")
    } catch (file_error.not_found) {
        println("Using default features")
    }
    return app
}
```

Only dependencies added to the returned object participate. References to that object share its list. Lakers resolves each package description before compilation. Script output goes to standard error, so a command's JSON or output path stays on standard output. An unsuccessful script stops resolution before the lock is updated. Changes the script makes to other files persist.

**Run build commands only for trusted code.** Scripts from the root and its dependencies run with your user permissions. Project checks and commands that resolve or describe packages can execute them too. `--locked`, `--offline` and `--read-only` govern how the package manager handles locks and downloads. They do not restrict code inside a script. Keep Git snapshots immutable. Use `lakers metadata --json --sources-only` to list sources from the last locked graph without executing scripts or fetching packages.

Existing `consteval fun build` declarations continue to use the compile-time evaluator and work without a native backend. Remove `consteval` to use runtime operations. The native script needs an LLVM-enabled Mamba with a host linker such as the one bundled in KDJ. Even when producing JVM, MSIL or cross-compiled output, the script runs on the build machine.

### Package conditions

An ordinary `fun build` can set a boolean, integer or string for [conditional compilation](lexer.md#conditional-compilation). Both `project` and `library` support `define`. Omitting the value sets it to true.

```jvav
import std.build

fun build(context: build_context): project {
    val app = project("demo")
    app.define("ENABLE_LOGGING", !context.release)
    app.define("API_VERSION", 3)
    app.define("FLAVOR", "desktop")
    return app
}
```

In `src/main.jvav` the same names can guard declarations, imports and statements.

```jvav
#if ENABLE_LOGGING && API_VERSION >= 3
#warning "Logging is enabled"
#endif

fun main(): int = 0
```

Each package receives only its own definitions. A source file may add or remove names locally. A dependency may use the same name with a different value. The script itself is compiled as a host program in the debug profile. Use `context` inside the script to inspect the requested output. A returned definition cannot influence compilation of the script that creates it.

`lakers metadata --json` reports definitions under `defines` on the root and package entries. `--sources-only` reads the last successful snapshot for the selected target and profile without executing scripts. A cold or cleaned cache, or an edited script, may have no snapshot. Build again after changing watched inputs to update the snapshot. Values are stored in the user cache and visible to project tools. Keep secrets out of definitions.

### Incremental build scripts

Mamba caches the host program and the last successful package description separately. With unchanged inputs it skips the script, including its output and side effects. An input change reruns the existing program. Editing `build.jvav` or changing the compiler rebuilds the program. Different workspaces, packages, targets and debug or release profiles have separate entries.

By default Mamba tracks file names, sizes and modification times under the package directory, skipping `.git`, `.lakers` and `jvav.lock`. Declare inputs on the returned `project` or `library` to replace this scan with just those inputs. The script itself is always tracked.

```jvav
app.rerun_if_changed(path: "schemas")
app.rerun_if_changed(path: "src/generated.jvav")
app.rerun_if_env_changed(name: "DEMO_FEATURES")
```

- Paths are relative to the package directory unless absolute. Mamba checks file contents and metadata, including files in subdirectories. Creating a missing path or deleting a watched file triggers another run. Include generated files when the script needs to recreate missing outputs.
- Declare each environment variable the script reads. An unset variable and an empty value are distinct. The cache fingerprints the watched values without recording them in the input list.
- If the script reads the clock, queries remote data or must always produce a side effect, call `app.rerun_always()`. This disables reuse of the description and still allows reuse of the compiled program.
- A cache hit still discovers current sources and resolves package dependencies. Editing an unlisted source can change the application without rerunning the script. `--sources-only` skips script execution even on a cold cache.

The cache lives under `jvav-build-scripts` in the user cache directory. On Unix, an absolute `XDG_CACHE_HOME` takes precedence over `~/Library/Caches` on macOS or `~/.cache` elsewhere. Windows uses `LOCALAPPDATA`. Run `lakers clean` to clear the current workspace's entries, including its dependency scripts. A failed run is retried on the next request. Without a usable cache, Mamba can run scripts in a temporary directory.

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

See [native sysroots](native-sysroots.md) ([简体中文](native-sysroots.zh-CN.md)) for mobile library integration and the firmware entry point. A Lakers library project still defaults to an object file.

An explicit native target writes to `.lakers/build/<target>/<debug-or-release>/`. The short forms `aarch64` and `x86_64` select the host operating system. For pure Jvav applications, Mamba uses its [embedded LLD drivers](llvm.md#native-executables). The host linker and `JVAV_LINKER` do not participate. A direct Windows debug executable uses `-O0` without `-g`. Use a host debug build for Windows debugger symbols.

For Windows x64 and ARM64, the [built-in Windows sysroot](windows-sysroot.md) ([简体中文](windows-sysroot.zh-CN.md)) lets pure Jvav applications call the covered system APIs without installing the Windows SDK or MinGW.

Use `--emit object` or `--emit llvm` with a native target. The managed outputs `--emit jvm` and `--emit msil` select their own targets. Mixed C++ projects retain [Mamba's separate toolchain requirements](llvm.md). `lakers run` and editor launches always build for the host.

The [build context](../src/stdlib/build/project.jvav) provides the flags `windows`, `linux`, `darwin`, `android`, `ios`, `uefi`, `aarch64`, `x86_64`, `jvm`, `msil` and `release`. Managed outputs leave all native flags false. The release flag follows `--release`, independently of optimization flags. A conditional script can select a different package for each target.

```jvav
import std.build

fun build(context: build_context): project {
    var app = project("demo")
    if (context.windows && context.aarch64) {
        app.dependency(path: "../windows_arm64")
    }
    if (context.release) {
        app.dependency(path: "../telemetry")
    }
    return app
}
```

## Declare and restore dependencies

The only hand-written configuration is `build.jvav`. After running `heli add --path ../geometry`, the application script looks like this.

```jvav
import std.build

fun build(context: build_context): project {
    var app = project("demo", "0.1.0")
    app.dependency(path: "../geometry")
    return app
}
```

Mamba evaluates each script with the selected target flags. Only calls on the returned object contribute dependencies. Each local path is relative to its declaring script. The referenced project supplies the package name and version. A package can expose several namespaces. Use its package name with `heli remove` or `heli why`, and its namespace with `import`.

The one-argument forms `project("demo")` and `library("geometry")` default to version `0.1.0`. Versions have three nonnegative decimal components. Dependency package names start with an ASCII letter and may also contain digits, underscores and hyphens.

`heli add` accepts a direct constructor return (including an expression body) or a local project variable followed by literal dependency calls and a return. Helicopter uses Mamba's syntax ranges and evaluates the proposed edit before replacing the script. For computed paths, helper calls or conditional dependencies, edit the script directly. Use `heli install` to refresh the lock afterwards.

To migrate a project that used separate package settings, move its name and version into the constructor and add one call per local path. Start with the leaf libraries. The tools only read build scripts. Existing package settings are never imported or deleted automatically. Regenerate the lock after migration.

- `heli tree` shows shared nodes with `(*)`. `heli why geometry` shows each path to that package.
- `heli remove geometry` removes the direct edge. A remaining transitive dependency still participates in the build.
- `heli install` and normal builds regenerate stale locks and reuse existing Git pins. `heli update` refreshes Git revisions and local versions. Supply a package name to update only that Git dependency while resolving the graph.
- Commit `jvav.lock` and ignore `.lakers/`. The lock covers package identities, relative paths, evaluated description fingerprints and edges. Local source edits do not change the lock. Each root owns its lock and ignores locks inside dependencies.
- `--locked` requires a matching lock when dependencies or a lock file are present. `--offline` prevents all Git fetches. Combine them for an offline build of a previously installed graph. After an interrupted update run `heli install` to reconcile the lock with the surviving build script.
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

This adds `app.dependency(git: "https://github.com/example/geometry.git", rev: "v1.0.0")`. Omitting `--rev` or the `rev` argument selects `HEAD`. You can also specify a branch, a tag or a full lowercase 40-digit commit ID. Use `heli update geometry` to follow a moving branch and `heli remove geometry` to remove the dependency. For a local Git repository, the root project can use an absolute `file:///` URL.

Helicopter stores snapshots in `.lakers/git/`. A version 3 lock records the repository, requested revision, resolved commit and a SHA-256 digest of the checked-out files. Different dependency graphs can coexist by target and build profile. For a new target Helicopter reuses pins from existing profiles. A matching graph can satisfy `--locked` across targets. Local-only projects continue to use version 2. Pass the same target options to `heli install` as to the build when the script selects different dependencies. A cold `--locked` install can fetch the pinned commit. An offline build requires the corresponding cached files. `lakers clean` preserves these Git snapshots.

The Git subprocess uses an isolated configuration with prompting disabled. Use HTTPS URLs without credentials, query strings or fragments. Git packages may depend on other HTTPS packages and on paths inside their own repository. Symlinks and submodules are unsupported. A missing or modified cache entry cannot silently replace a locked snapshot. To recover a modified entry, move its directory out of the cache and run `heli install --locked`.

Editor indexing, `heli tree`, `heli why`, `heli resolve --read-only --json` and `lakers metadata --json` never fetch sources. The JSON commands report uncached dependencies in `missing` and identify the selected configuration in `profile`, for example `aarch64_linux/release`. Run `heli install` before indexing a fresh checkout. Launching a project from the editor runs a normal host build and can fetch dependencies.

The low-level `mamba --project` command works independently for projects with no declared packages. Lakers obtains output metadata with `--describe-project --json` and supplies resolved package roots with `--dependency-plan`. The description retains `packageVersion` and `dependencyPaths` for local paths. `dependencySources` lists all dependencies in declaration order as local path strings or objects with `git` and `rev`. The `--script-only` modifier evaluates an edit before publication. After resolving dependencies, Lakers uses Mamba's `--sources-only` to list, check or compile the files of the complete plan without executing the root again.
