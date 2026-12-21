# Local development with KDJ

[Lakers](../src/lakers/) (`lakers`) creates projects, builds and runs them. [Helicopter](../src/helicopter/) (`heli`) manages local source packages. Both are native C++ commands. Helicopter currently accepts local paths only and does not contact a registry.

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

consteval fun build(context: build_context): library {
    return library("geometry", "0.1.0")
}
```

| Command | Effect |
| --- | --- |
| `lakers check` | Restore local dependencies and check the root and its packages together. |
| `lakers build` | Produce a debug executable or library object in `.lakers/build/<host>/debug/`. |
| `lakers build --release` | Optimize native code with `-O2` in a separate release directory. |
| `lakers build --emit object` | Request a specific output. Other choices are `llvm`, `jvm` and `msil`. Mixed C++ roots support only checks and executables. |
| `lakers run --release -- a b` | Launch the new host executable with two arguments. A failed build never launches an older binary. |
| `lakers clean` | Remove the managed build directory, including all configurations. Keep scripts, locks and sources. |
| `lakers metadata --json` | List root sources, ordered packages, their sources and missing paths by evaluating build scripts without updating locks. |

Set `JVAV_COMPILER` or `JVAV_LINKER` to an executable path to override tool discovery. A Windows release build can use Mamba's direct executable output. Native debug builds use the host linker. The editor passes its own compiler and linker settings.

The program inherits standard streams. Launcher messages go to standard error. A normal exit forwards the program's exit code, including nonzero values. A Unix signal returns 128 plus its number. `lakers run --report result.json` writes a new file with a version and status (`exited`, `crashed`, `terminated`, `interrupted`, `launch_failed` or `build_failed`) and, when applicable, an exit code, signal or Windows exception code. Use a fresh filename. Windows process status alone cannot distinguish an explicit return of a known exception code from that exception.

## Declare and restore dependencies

The only hand-written configuration is `build.jvav`. After running `heli add --path ../geometry`, the application script looks like this.

```jvav
import std.build

consteval fun build(context: build_context): project {
    var app = project("demo", "0.1.0")
    app.dependency(path: "../geometry")
    return app
}
```

Mamba evaluates each script with the selected target flags. Only calls on the returned object contribute paths. Each path is relative to its declaring script. The referenced project supplies the package name and version. A package can expose several namespaces. Use its package name with `heli remove` or `heli why`, and its namespace with `import`.

The one-argument forms `project("demo")` and `library("geometry")` default to version `0.1.0`. Versions have three nonnegative decimal components. Dependency package names start with an ASCII letter and may also contain digits, underscores and hyphens.

`heli add` accepts a direct constructor return (including an expression body) or a local project variable followed by literal dependency calls and a return. Helicopter uses Mamba's syntax ranges and evaluates the proposed edit before replacing the script. For computed paths, helper calls or conditional dependencies, edit the script directly. Use `heli install` to refresh the lock afterwards.

To migrate a project that used separate package settings, move its name and version into the constructor and add one call per local path. Start with the leaf libraries. The tools only read build scripts. Existing package settings are never imported or deleted automatically. Regenerate the lock after migration.

- `heli tree` shows shared nodes with `(*)`. `heli why geometry` shows each path to that package.
- `heli remove geometry` removes the direct edge. A remaining transitive dependency still participates in the build.
- `heli install` and normal builds regenerate stale locks. `heli update` refreshes local versions. An optional package argument checks membership before refreshing the graph. There is only one live version per path.
- Commit `jvav.lock` and ignore `.lakers/`. The lock covers package identities, relative paths, evaluated description fingerprints and edges. Source edits do not change the lock. Each root owns its lock and ignores locks inside dependencies.
- `heli install --locked` and `lakers build --locked --offline` require a matching lock when dependencies or a lock file are present. All local operations already work offline. After an interrupted update run `heli install` to reconcile the lock with the surviving build script.
- `heli resolve --read-only --json` reports the plan without writing files. Omit `--read-only` to restore before printing it.

Dependencies supply Jvav files under `src/`. Mamba skips nested projects, sorts files within a package and compiles dependencies before their consumers, breaking ties by package name. Cycles and different sources for one name are errors. Packages cannot contribute C++ files, a program entry point, unnamed or standard namespaces, or a namespace owned by a different package. Public transitive declarations may be visible because all files share one compilation.

The low-level `mamba --project` command works independently for projects with no declared packages. Lakers obtains output metadata with `--describe-project --json` and supplies resolved package roots with `--dependency-plan`. The description contains `packageVersion` and `dependencyPaths`. The `--script-only` modifier evaluates an edit before publication. After resolving dependencies, `--sources-only` lists the files of the complete plan without evaluating the root again.
