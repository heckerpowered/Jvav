# Jvav for VS Code

Write, run and debug [Jvav](https://jvav.heckerpowered.net/) in VS Code. Each release includes the Mamba compiler and the Jvav language server for your platform. Open a `.jvav` file to get diagnostics, completion, automatic imports and navigation.

[Language tour](https://jvav.heckerpowered.net/tour/) · [Source code](https://github.com/heckerpowered/Jvav) · [Report an issue](https://github.com/heckerpowered/Jvav/issues)

## Install

Use VS Code 1.85 or later on Linux x64, macOS arm64 or Windows x64. In the **Extensions** view, search for `@id:jvav.jvav` and select **Install**. VS Code selects the package for the machine that runs the extension.

For a manual installation, download `jvav-vscode-<platform>.vsix` from [GitHub Releases](https://github.com/heckerpowered/Jvav/releases). Choose `linux-x64`, `macos-arm64` or `windows-x64`, then use **Extensions → … → Install from VSIX…**.

For an untitled document, select **Jvav** as the language mode. To associate another file extension with Jvav, map its filename pattern to `jvav` in `files.associations`.

## Run and debug

Open a Jvav file in a trusted window. Press **F5** to build and debug, or **Ctrl+F5** to run in the integrated terminal. Both commands also appear in the editor toolbar. You can start from any source in the project or from `build.jvav` itself. No `launch.json` is required.

For example, save the following program as `main.jvav`. Click the gutter beside `return` and press F5. The **Variables** view shows `answer` with the value 42. Press F5 again to continue.

```jvav
fun main(): int {
    val answer = 17 + 25
    return answer - 42
}
```

- A [build file](https://github.com/heckerpowered/Jvav/blob/main/README.md#build-a-project) owns its sibling `src/` tree. Mamba builds that project with `--project` and excludes nested projects.
- An individual file in `jvav.projectRoots` runs independently. Outside a build project, a configured source directory groups its files for launch. Otherwise only the active file is compiled. Automatic grouping by `main` and `jvav.dependencyPaths` apply to editor analysis.
- The extension saves modified inputs before compiling. The program needs a global entry point such as `fun main(): int`. Open **Output → Jvav Build** to see the compile and link commands and their diagnostics.

The bundled Mamba compiler generates native object files. Install a C toolchain for the final link. The default linker driver is `/usr/bin/clang` on macOS, `cc` on Linux and `clang.exe` on Windows. Set `jvav.linker.path` to use another driver. To use a different Mamba build, set `jvav.compiler.path` to its absolute path.

For source debugging, install [CodeLLDB](https://marketplace.visualstudio.com/items?itemName=vadimcn.vscode-lldb). F5 builds with [`-g -O0`](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#command-line). On macOS, install the Xcode Command Line Tools for Clang and `dsymutil`. The **Run and Debug** view also accepts a `jvav` launch configuration with optional `args` and `stopOnEntry`.

## Explore a file

Save this example as `sum.jvav`. Hover over the call to `sum` to see its signature, then press F12 to jump to its definition.

```jvav
fun sum(n: int): int {
    var total = 0
    for (var i = 0 : i < n : i += 1) {
        total += i
    }
    return total
}

val answer = sum(10)
```

- **Find All References** (Shift+F12) shows where a symbol is used. **Go to Symbol in Editor** lists top-level functions and variables.
- **Trigger Suggest** offers keywords, types and names visible at the cursor.
- TextMate provides syntax highlighting. Semantic highlighting distinguishes functions, parameters, variables, read-only bindings, types and enum members. Your theme controls the colors.
- Mamba reports diagnostics as you edit. The server supports English and Simplified Chinese and uses the client locale when available. See [diagnostic language packs](https://github.com/heckerpowered/Jvav/blob/main/docs/diagnostics.md#default-language) for locale selection and custom translations.

## Analyze a function

Place the cursor inside a function definition and open the editor context menu or Command Palette.

- **Jvav: Analyze Function** opens the analysis output with the signature, proved properties and any limitations. Hover shows the shorter set of result relations. Diagnostics for failed contracts can include concrete inputs and the operation that wrapped.
- Hover over an integer local or parameter to see what the compiler knows at that point. For example, if `shipping_fee` returns only `0` or `800`, hovering over `val fee = shipping_fee(total)` shows `fee == 0 || fee == 800`. Inside `if (fee == 0)`, a read shows `val fee: int = 0`. In the `else` branch it shows `val fee: int = 800`. Larger sets can appear as bounds. These hints leave the declared type unchanged.
- Hover names the limits of a narrower integer type. For `val dx: int64 = x` with `x: int`, it shows `val dx: int64` followed by `dx >= int32.min_value && dx <= int32.max_value`. Inside `if (dx >= 0)`, the lower bound becomes `dx >= 0`. Type `int.` to complete either constant, or hover over a limit to see its decimal value.
- Inside `if (fee == 0)`, the compiler warns that `fee < 9900` is always true and `fee > 9900` is always false. It marks the first statement of an unreachable path. When you hover over `fee` there, the tooltip explains that the displayed value was known at the preceding condition.
- For `fun divide(a: int, b: int): int = a / b`, hover over `divide` or the divisor `b` to see the suggestion `requires b != 0`. It appears outside the signature and imposes no obligation on callers. Declare `requires true` to check that the function handles every permitted input, including zero.
- **Jvav: Compare Function with Previous Version** compares an edited document with its last saved text. For a saved or untitled document, choose a previous source file. Keep the original namespace and function name. The editor sends the old text to the local server and keeps the current buffer intact.

The comparison reports equivalent, different or unknown. A difference includes the arguments and both outcomes. The command uses the current workspace dependencies for both versions and ignores stale replies if the document changes during analysis.

## Templates

```jvav
fun max<T>(a: T, b: T): T {
    if (a > b) return a
    return b
}

class Box<T> { var value: T }
class Box<bool> { var flag: bool }

val high = max(3, 5)
val box = Box<bool>(true)
```

Hover over `max(3, 5)` to see the source template and its concrete `max<int>` signature. Type `<` or a comma for template parameter hints. Inside the call parentheses, signature help follows the function parameters or constructor fields. For `box.`, completion offers the selected specialization’s `flag` field.

- **Go to Definition** opens the selected specialization. A call inside a template may select several definitions across the current instances. In that case the editor lists the matching locations.
- **Find All References** on a primary template covers its specializations and instances. On a specialization it covers uses that selected that definition. Repeated expansions at the same source location appear once.
- Type parameters, compile-time values, packs and loop variables have their own source scopes. They support navigation before the first instantiation. Inside `for (x in args)`, hover over `x` for the types observed in current instances. Completion keeps members with matching signatures across those types. Before instantiation, it uses declared receiver types, fields shared by record specializations and dependent members already used on the same binding.
- Completion includes pack expansion such as `args...` and the compile-time property `args.length`. The outline lists source declarations and their fields, omitting generated instances.

### Inspect a template

Place the cursor on a function, struct or class template name and choose **Jvav: Preview Template Expansion** from the context menu or Command Palette. At a call, the preview uses the selected instance. At a declaration, pick an instance from the workspace. The read-only tab shows substituted types and values, unrolled pack loops, fold order and the chosen `if constexpr` branches. Run the command again after editing to open a fresh snapshot.

```jvav
consteval fun sum<T...>(args: T...): int = (0 + ... + args)

val total = sum(1, 2, 3)
```

With editor inlay hints enabled, the call shows the inferred arguments `<int, int, int>` and the compile-time result `= 6`. Hover over the result to see recorded fold steps and function returns. The server uses values computed by Mamba. It leaves runtime results blank. Traces are bounded to 128 steps per expression and 4096 steps per analysis.

- **Jvav: Show Specializations and Instances** lists source definitions and available instances. Select a definition to open its declaration or an instance to visit its first recorded use. CodeLens above the declaration provides the same navigation, reference counts and preview. The row stays hidden when references, specializations and instances are all zero.
- **Problems** includes links to the chain of calls that first requested a failing instance. For an error in another file, follow the related location from the outer call to the failing expression. Ambiguous selection lists matching candidates.
- **Signature Help** lists the concrete signatures when one call in a template body selects several instances. An incomplete call can show the primary and specialization declarations.

### Change a template

Use **Rename Symbol** on a template to update its family and indexed uses across files. Parameters and local names follow their source scopes. Rename declines conflicts, edits to bundled sources and field accesses shared by distinct declarations.

Use **Refactor** on a call to insert inferred arguments or generate a full specialization next to the selected definition. Generation is available for instances with representable argument patterns and editable definitions. It skips existing full specializations and functions with explicit preconditions or postconditions. For conflicting deductions of a single type parameter, **Quick Fix** can suggest an explicit type when the arguments convert to it.

## Documentation on hover

Place a `/** ... */` comment immediately before a declaration. Hover over its name at the declaration or a use site to see the signature, documentation, namespace and source location. The completion list also displays documentation for individual enum members.

Hover over an enum type to see its declaration and the first paragraph of its documentation. Hover over a member to see its zero-based position in declaration order, its full documentation and the name of the declaring enum. Reordering the declaration changes these ordinals.

```jvav
/**
 * Returns the smaller of the two signed integers.
 *
 * When the values compare equal, the function returns `left`.
 */
fun minimum(left: int, right: int): int {
    if (left <= right) return left
    return right
}
```

Separate paragraphs with a blank comment line. Use backticks for inline code. Ordinary line and block comments stay out of the tooltip.

## Instruction reference

Import `std.intrinsic.aarch64`, `std.intrinsic.x86_64`, `std.intrinsic.jvm` or `std.intrinsic.msil` and type a mnemonic directly in a function. For example, `add(x0, x0, x1)` uses physical AArch64 registers. Completion offers instructions and register names for the imported target. F12 on a branch label or a named local operand such as `temp` in `iload(temp)` opens its declaration.

Type `__` to select `aarch64`, `x86_64`, `jvm` or `msil`, then narrow the list with a mnemonic. For example, `__x86_64_vmread` shows operand forms and `__msil_ldc_i4` shows the encoding and stack behavior of `ldc.i4`. Hover over an instruction for its signature or operand details. The search term `__vmenter` finds the Intel VMX and AMD SVM entry instructions. The [catalog](https://github.com/heckerpowered/Jvav/blob/main/src/stdlib/intrinsic/README.md) explains the reference data.

Items marked “reference only” are reserved spellings. Calling them produces a diagnostic. To insert a callable fence, use `thread_fence` from `std.intrinsic` or `atomic_thread_fence` from `std.atomic`.

## How workspace files interact

One workspace can hold several independent [Jvav projects](https://github.com/heckerpowered/Jvav/blob/main/README.md#build-a-project). Each `build.jvav` groups the files in its sibling `src/` tree into one compilation, even when a subdirectory contains a global `fun main`. A nested project has its own sources. The server analyzes each build file separately and discovers project boundaries without calling `build`.

For loose sources, a directory containing a global `fun main` starts a separate project. Source files belong to the closest enclosing project or to the workspace folder when no such directory exists. Duplicate declarations within a project still produce diagnostics.

Use `jvav.projectRoots` to override detection for specific paths. Other paths still use automatic detection. A directory includes its descendants except for nested projects. A file can be a standalone program even when another program shares the directory. For example, the following settings separate two libraries and two programs.

```json
{
    "jvav.projectRoots": ["lib/a", "lib/b", "examples/hello.jvav", "examples/echo.jvav"]
}
```

Use `["."]` to group all program sources in a folder. Build files stay separate. Use `jvav.dependencyPaths` for sources shared by the projects in that folder. Diagnostics, navigation, completion, references and rename use the selected project's sources and dependencies.

Unsaved edits take precedence over the saved file. Closing a document restores its saved version for analysis. The server publishes diagnostics only for open documents.

The server lexes and parses only files whose contents change. When a function name, signature or symbol ID changes, Mamba reuses existing syntax trees to bind affected files again, including callers that previously could not resolve the function. Adding or removing files can also change file IDs and require rebinding. Purity analysis reuses per-file results and propagates effects through calls within each project.

## Index dependencies and import names

The language server indexes the [bundled standard library](https://github.com/heckerpowered/Jvav/blob/main/src/stdlib/README.md) for completion and automatic imports. Press F12 on a library call to open its read-only Jvav source. If your project or a dependency supplies the same namespace, the server uses your files for that namespace.

The extension indexes `.jvav` files in the workspace, including unopened files. For a trusted workspace, set `jvav.dependencyPaths` to directories of additional source files. Paths can be absolute or relative to each workspace folder. For example, you can point a separate project at a checkout to edit the library or use the original `std_` functions.

```json
{
    "jvav.dependencyPaths": ["../Jvav/src/stdlib"]
}
```

Type `import ` to list indexed namespaces. After a dot, completion replaces only the unfinished segment. Hover over an enum to see its members or press F12 to open its declaration.

Choose `memory_order` or `atomic_thread_fence` from completion to insert `import std.atomic` after the file's namespace and existing imports. Typing `memory_order.` lists the enum members. Changes to saved dependencies update the index. Mamba automatically selects imported standard library modules. Pass other dependencies explicitly on the command line.

## Use a local language server

To iterate on the server without reinstalling the extension, open **Preferences → Open User Settings (JSON)** and set the absolute path to your build on the machine running the extension.

```json
{
    "jvav.server.path": "/absolute/path/to/Jvav/build/managed/lsp",
    "jvav.server.autoRestart": true
}
```

Use `lsp.exe` on Windows. Both settings are machine-specific. Only trusted workspaces use the custom executable. Changing the path switches servers immediately. Clear the path to restore the bundled server.

Automatic restart defaults to off. When enabled, the extension watches the custom executable, including builds outside the workspace. Rebuild it with `cmake --build build/managed --target lsp` if you use the directory above. After the executable changes, the extension restarts the server, indexes saved files again and synchronizes unsaved documents. If the executable disappears during linking, the current server stays active until a replacement is available.

## Build the extension

Start at the [repository root](https://github.com/heckerpowered/Jvav). Install the [compiler build prerequisites](https://github.com/heckerpowered/Jvav/blob/main/CONTRIBUTING.md#build-from-source) including LLVM, Node.js 22 or later and pnpm 10. CI uses Node.js 24.

```sh
cmake -S . -B build/vsix -G Ninja -DCMAKE_BUILD_TYPE=Release -DMAMBA_LINK_LLVM_STATIC=ON
cmake --build build/vsix --target project mamba_llvm lsp
cd src/vscode
pnpm install --frozen-lockfile --ignore-scripts
pnpm run package ../../build/vsix/lsp ../../build/vsix/project
```

The script takes the server and compiler executable paths in that order. On Windows, append `.exe` to both paths. Relative paths start in `src/vscode`. The script writes a platform-specific VSIX to that directory. When packaging a release toolchain, it includes the notices from the toolchain's `licenses/` directory.

For editor-only development, build just the `lsp` target and run `pnpm run package` with no arguments. This uses the server from `build/vsix` and omits the compiler. Running a program with that package requires `jvav.compiler.path` or `mamba` on PATH.

## Use the language server with another editor

Launch `lsp` over standard input and output. The server implements the Language Server Protocol with full-document synchronization and UTF-16 position offsets. Standard open, change and close notifications are sufficient for open documents.

For cross-file analysis of unopened files, the VS Code extension also sends the custom notification `jvav/workspaceFiles`. Its parameters have the following shape.

```ts
{
    reset: boolean,
    files: { uri: string, text?: string }[]
    folders?: { uri: string, projects?: string[], dependencies?: string[] }[]
}
```

On a full reset, `folders` can replace the workspace folders supplied during initialization. Use absolute URIs for folders, project roots and dependencies.

Set `reset` to `true` to replace the entire set of saved files or `false` to update only the listed entries. Omit `text` to remove a saved file. An empty string represents a file with no contents. These updates leave unsaved editor buffers intact.
