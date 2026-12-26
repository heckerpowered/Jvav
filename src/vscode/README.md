# Jvav for VS Code

Write, run and debug [Jvav](https://jvav.heckerpowered.net/) in VS Code. Each release includes the Mamba compiler and the Jvav language server for your platform. Open a `.jvav` file to get diagnostics, completion, automatic imports and navigation.

[Language tour](https://jvav.heckerpowered.net/tour/) · [Source code](https://github.com/heckerpowered/Jvav) · [Report an issue](https://github.com/heckerpowered/Jvav/issues)

## Install

Use VS Code 1.85 or later on Linux x64, macOS arm64 or Windows x64. In the **Extensions** view, search for `@id:jvav.jvav` and select **Install**. VS Code selects the package for the machine that runs the extension.

For a manual installation, download `jvav-vscode-<platform>.vsix` from [GitHub Releases](https://github.com/heckerpowered/Jvav/releases). Choose `linux-x64`, `macos-arm64` or `windows-x64`, then use **Extensions → … → Install from VSIX…**.

For an untitled document, select **Jvav** as the language mode. To associate another file extension with Jvav, map its filename pattern to `jvav` in `files.associations`.

## Complete names before importing

Type `std.` to browse namespaces, then `std.io.` to see names in that module. Selecting a namespace leaves the imports alone. Selecting a declaration from a bundled module adds its import if needed.

By default, completion includes bundled system headers for all platforms. Choosing an analysis target limits the list to that platform. It matches auto-imports when you request completion or an import quick fix. Imported modules still participate in normal diagnostics. A workspace module that replaces a bundled namespace takes precedence.

For a value or a call result, completion checks extension methods and functions that accept the receiver as their first argument. This includes functions from indexed Jvav modules you have yet to import. For example, `1.` offers `is_even` from `std.math` and `format_int` from `std.format`. A read-only receiver rules out calls that need a mutable borrow.

Mamba checks what it can determine from the receiver, including pointer depth and repeated types in callback signatures. When the receiver determines the template arguments, it can check the selected body even without a `where` clause. If the answer depends on arguments you have yet to type, the candidate stays visible.

In a trusted workspace, type `cou` and select `cout` from `cpp <iostream>`. VS Code inserts `import cpp <iostream>` alongside the other imports. The same works for `cpp.cout` and C functions such as `printf` from `C "stdio.h"`. For an existing name, use **Quick Fix** to add the import.

Dot completion also uses indexed C and C++ standard functions and declarations from project files and configured include directories. Type `2.` and select `gcd` from `cpp <numeric>` to write `2.gcd(4)`. The entry shows which import it adds. The server checks the first parameter without running Clang on each keystroke. The compiler resolves the selected call after import. Add any library needed for linking separately.

An `unsafe` label on a C++ suggestion means the call needs an explicit safety decision. Selecting it only adds the import. After checking the foreign function's requirements, you can write `val fee = unsafe amount.net_charge()` or group several operations in an `unsafe { ... }` block.

In Jvav code, VS Code requests the completion list as you type without waiting for inline suggestions. To give inline suggestions priority, set `"editor.quickSuggestions": { "other": "offWhenInlineCompletions" }` under `[jvav]` on versions that support it. Use `editor.quickSuggestionsDelay` to add a delay in milliseconds.

The first list can be partial while the server refreshes diagnostics, navigation and inferred contracts in the background. If a member depends on a C++ specialization, completion can wait for Clang to resolve its type.

## Microsoft API reference

The standard library ships an offline reference for Microsoft SDK, WDK, Console and Windows desktop APIs. VS Code bundles the same catalog. Hover and signature help read it locally. Completion loads the summary for the selected Windows function after listing candidates. Chinese help uses bundled Jvav translations and retains English for untranslated passages. The marker `含机译` identifies entries containing machine translation. A shorter Jvav parameter name may be followed by its original SDK name.

The extension never contacts Microsoft Learn for documentation. The footer identifies Microsoft Learn in plain text. See `dist/ThirdPartyNotices.txt` for attribution and changes.

## Import C headers

In a trusted workspace, use `import C "stdio.h"` or `import C "./local.h"`. The server runs external Clang using the same C declaration importer as Mamba. Set `MAMBA_CLANG` in the editor environment to select another Clang executable. Set `jvav.server.cIncludePaths` to a list of include directories for the editor and use matching `-I` options for builds.

The editor and compiler check supported system calls at each use. For example, `discard printf(c"pid=%d\n", getpid())` can be written directly with `stdio.h` and `unistd.h` imported. Unknown formats and raw pointers with unproven storage still require `unsafe`.

For a native library, write `import C "sqlite3.h" link "sqlite3"` or put `link "sqlite3"` on its own line among the imports. Both forms request the library when you run or debug. Use a library name without a linker flag or directory. The linker must be able to find the library.

Type an opening quote after `import C` or a slash inside the path to complete files and directories. Use `./` to search beside the current file. Bare names also search the configured include paths and Clang's system include directories. Header extensions do not change the C language mode.

Complete supported declarations, hover for signatures and use **Go to Definition** to open the original header. Save changes to headers before querying them. The server caches declarations across Jvav edits and tracks included headers for changes. It uses the host SDK and C language mode. For C++ projects, see the mixed build settings below.

## Import C++ headers

In a trusted workspace, type `import cpp <ve` to complete `<vector>`, or use `import cpp "./metrics.hpp"` for a local header. The server uses external Clang++ in C++20 mode. Set `MAMBA_CLANGXX` to select the executable and `jvav.server.cIncludePaths` to add header directories. Use matching `-I` options for command-line builds.

Use any header that Clang++ can include. For example, import `<numeric>` and type `cpp.gc` to find `gcd`. With only system C++ headers imported, try `val n = optional<int>(gcd(84, 42))` from `<optional>` and `<numeric>`, then type `n.` to browse public methods. Complete candidates still need a valid C++ call and a result the bridge can represent.

Hover shows the Jvav signature and C++ spelling when Clang++ supplies a source location. **Go to Definition** opens the original header. The server caches the header index and overload decisions separately. Edits that keep the same call types reuse previous results. Save a changed header, including an extensionless file, to refresh its dependents.

F5 and Ctrl+F5 build a standalone Jvav file with header imports in one compiler invocation. See [C++ header imports and the STL](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#c-header-imports-and-the-stl) for the supported containers and stream operations.

## Mix Jvav and C++

In a trusted workspace, list the files for one mixed executable in `.vscode/settings.json`. Open a listed Jvav file to start the extension. F5 and Ctrl+F5 build these inputs together, leaving other entry points in the folder alone.

```json
{
    "jvav.cpp.sources": ["Calculator.jvav", "math.cpp"],
    "jvav.cpp.driver": "gcc"
}
```

For a [named C++ module](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#named-c-modules), replace `math.cpp` with `math.cppm` in the list. Use `export module math;` and export the function definitions. In Jvav, write `import math`. If your interface starts with an explicit global module fragment (`module;`), the clangd integration uses its first active simple angle-bracket include, such as `#include <format>`, to load the callback declarations. Fragments with only quoted or nested include paths can still produce a clangd diagnostic.

The default driver is `clang`. Select `gcc` for a Mamba build configured with GNU C++ and libstdc++. Both drivers use Clang to read declarations. See [mixed builds and compile-time strings](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#compile-time-strings-with-gcc) for toolchain requirements.

Opening the workspace and saving a listed source refresh the generated declarations and compilation database under `.jvav/cpp/`. Keep this directory out of version control. Jvav navigation opens the generated declaration. For clangd, add the following to the workspace's `.clangd` file.

```yaml
CompileFlags:
  CompilationDatabase: .jvav/cpp
```

For Microsoft's C/C++ extension, set `C_Cpp.default.compileCommands` to `${workspaceFolder}/.jvav/cpp/compile_commands.json`. If a save leaves Jvav with errors, C++ keeps the last usable Jvav declarations until those errors are resolved.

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

On Windows x64, Ctrl+F5 builds pure Jvav programs with Mamba's optimized console entry point and embedded LLD. Set `MAMBA_LLD_LINK` to an absolute executable path to override the linker. This mode omits the default C runtime.

F5 on Windows and both commands on macOS and Linux use a C toolchain for the final link. The default driver is `/usr/bin/clang` on macOS, `cc` on Linux and `clang.exe` on Windows. Setting `jvav.linker.path` selects the object-and-link workflow with that driver, including Ctrl+F5 on Windows. To use a different Mamba build, set `jvav.compiler.path` to its absolute path.

For source debugging, install [CodeLLDB](https://marketplace.visualstudio.com/items?itemName=vadimcn.vscode-lldb). F5 builds with [`-g -O0`](https://github.com/heckerpowered/Jvav/blob/main/docs/llvm.md#command-line). On macOS, install the Xcode Command Line Tools for Clang and `dsymutil`. The **Run and Debug** view also accepts a `jvav` launch configuration with optional `args` and `stopOnEntry`.

F5 stops on uncaught Jvav exceptions by default. Set `jvav.debug.exceptionBreakpoints` in Settings or override it with `exceptionBreakpoints` in a `jvav` launch configuration. Restart debugging after changing the mode.

| Mode | When execution pauses |
| --- | --- |
| `uncaught` | An exception escapes the entry point. The top frame points to the original expression, including failures propagated through `await`. |
| `all` | At each throw or failed runtime check, even if a handler or `try?` consumes the exception. Select the caller frame to inspect live locals. |
| `runtime` | Only on a failed check such as `value!!`, a failing cast or a missing required dynamic import. |
| `none` | Automatic exception breakpoints are disabled. Ordinary breakpoints remain available. |

The uncaught stop uses a compiler-generated frame. The throwing function may already have returned, so its locals are no longer available. Continue to print the usual error and exit. These stops require a matching Mamba build and source debug information for the failing expression.

Even at `-O0`, Mamba can inline calls such as `println`. The first time the debugger stops on a line where Mamba reported an optimization, the extension shows a warning with the file and line number. Stepping may revisit that line or skip a call. The warning appears at most once per debug session. Older compilers that omit the report still work without the warning.

## Explore a file

Save this example as `sum.jvav`. Hover over the call to `sum` to see its signature, then press F12 to jump to its definition.

```jvav
fun sum(n: int): int {
    var total = 0
    for (var i = 0; i < n; i += 1) {
        total += i
    }
    return total
}

val answer = sum(10)
```

- **Find All References** (Shift+F12) shows where a symbol is used. **Go to Symbol in Editor** lists top-level functions and variables.
- **Signature Help** lists ordinary overloads with the selected signature first. Hover, F12 and references follow that overload. If no overload matches, you can still inspect the candidate signatures.
- **Trigger Suggest** offers keywords, types and names visible at the cursor.
- **Go to Symbol in Workspace** searches indexed projects. **Go to Type Definition** follows a binding or a function result. **Go to Implementations** follows overrides and concrete subtypes.
- **Show Call Hierarchy** lists direct calls that Mamba resolved. Calls through function pointers and runtime dispatch may have additional targets. **Show Type Hierarchy** shows base types, interfaces and derived types.
- **Rename Symbol** updates ordinary functions, parameters, locals and fields across indexed sources. The server declines entry points, virtual method families, conflicting names and shared references with different targets.
- TextMate highlights nested type arguments in source and hover examples. Semantic highlighting distinguishes classes, structs, interfaces, enum members, namespaces, annotations, methods and functions. Your theme controls the colors.
- **Format Document** and **Format Selection** adjust indentation and common separators using your tab settings. Formatting preserves line breaks. You can also fold blocks, expand selections and toggle line or block comments.
- Mamba reports diagnostics as you edit. The server supports English and Simplified Chinese and uses the client locale when available. See [diagnostic language packs](https://github.com/heckerpowered/Jvav/blob/main/docs/diagnostics.md#default-language) for locale selection and custom translations.

## Run tests in VS Code

Open a trusted workspace containing a Lakers project. The **Testing** view shows tests marked with `[test]` from `std.testing` in open source files. Discovery while editing uses the same analysis as the editor.

Save your changes before running. **Refresh Tests** calls `lakers test --list` to discover the saved project, including unopened files. Refresh and Run can execute the project build script. Use **Run Test** on a project or an individual test. Lakers uses substring filters, so the extension declines an individual selection if it could run another test too.

## Read and write properties

Completion lists each property once and shows the accessors available here. Hover to see a restricted setter. Go to Definition on a read or write opens the property declaration.

```jvav
struct counter {
    var count: int = 0
        set = field = it < 0 ? 0 : it

    val doubled: int
        get = count * 2

    var updates: int = 0
        private set
}
```

A setter runs its expression and discards the result. Use `field` to access the backing storage directly. Writing `set(n) = field = n` names the incoming value `n` instead of `it`.

## Pointer safety in the editor

Mamba checks the memory operation at its use site. A pointer cast or address conversion does not require an unsafe block. The editor reports the missing proof, such as the extent of a buffer or alignment of an atomic word. An address obtained from a literal has no storage guarantee.

```jvav
var word: uint32 = 0
val address = &word as uintptr
val ptr = address as uint32*
__store_release(ptr, 1)
```

Hover over the atomic operations for their exact access requirements. A known null or out-of-bounds access remains an error inside `unsafe`. Raw native assembly requires an explicit unsafe context. Instructions with checked register operands retain their own access rules.

## Windows driver APIs

Import `std.system.windows.wdk.ntddk` and type `MmAllocateContiguousMemory(`. Signature help describes the byte count and the upper address bound. Hover shows the target header and kernel image. These notes use the language server's English or Chinese locale. Build the [driver example](../../examples/virtualization-driver/) with Lakers. Run and Debug launch user processes only.

## Inspect storage mappings

Use `at` to name existing storage. Completion after `at` lists backing fields. Press F12 on a name in a mapping to find its declaration.

```jvav
struct color {
    private var channels: uint8[4]
    var red at channels[0]
    var alpha at channels[3]
    val opacity at channels[3]
}
```

Writing `alpha` changes the value read through `opacity`. A mapping can also name a whole field or follow a path such as `pixel.channels[0]`. Array indices must be compile-time constants.

```jvav
struct flags {
    private var raw: uint16 = 0
    var enabled at raw[0]
    var mode: ubitint(3) at raw[1]
    val low_byte at raw[0..7]
}
```

Hover over `mode` to see that it occupies three bits starting at bit 1. Updating `mode` also changes what you read through `low_byte`.

For an integer `x`, hover over the opening bracket of `x[0]` or `x[4..7]` to see the result type. Bit 0 is the least significant bit. The slices `x[4..7]` and `x[4..<8]` select the same four bits.

## Analyze a function

Place the cursor inside a function definition and open the editor context menu or Command Palette.

- **Jvav: Analyze Function** opens the analysis output with the signature, proved properties and any limitations. Hover uses a smaller budget and can display mathematical identities, loop invariants and counterexamples.
- **Complexity** shows time, auxiliary space, output space, stack depth, peak heap and total allocation. Hover shows only known bounds, including zero. The full report marks unresolved bounds as `unknown`. Both omit the section when all six bounds are unknown.
- Open **Quick Fix** or **Refactor** inside a function to see verified rewrites. For example, Mamba can replace a counted sum with a closed form after checking the integer widths and all admitted inputs. The edit is applied only when selected.
- Hover over a function with two possible integer results to see which condition selects each value. For example, `ensures result == (net >= 9900 ? 0 : 800)` means the fee is 0 at or above 9900 and 800 below it. This shorthand appears only when the compiler proves both cases. It is display notation for inferred contracts.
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

Hover over `sum` at the call site to see the inferred arguments `<int, int, int>`, the compile-time result `6` and any recorded fold steps and function returns. Hover works even when editor inlay hints are hidden. With hints enabled, these arguments and the result also appear inline. For a constant initializer or a constraint query, hover over the declared name or the query to see the computed value. The server leaves runtime results blank. Traces are bounded to 128 steps per expression and 4096 steps per analysis.

- **Jvav: Show Specializations and Instances** lists source definitions and available instances. Select a definition to open its declaration or an instance to visit its first recorded use. CodeLens above the declaration provides the same navigation, reference counts and preview. The row stays hidden when references, specializations and instances are all zero.
- **Problems** includes links to the chain of calls that first requested a failing instance. For an error in another file, follow the related location from the outer call to the failing expression. Ambiguous selection lists matching candidates.
- **Signature Help** lists the concrete signatures when one call in a template body selects several instances. An incomplete call can show the primary and specialization declarations.

### Change a template

Use **Rename Symbol** on a template to update its family and indexed uses across files. Parameters and local names follow their source scopes. Rename declines conflicts, edits to bundled sources and field accesses shared by distinct declarations.

Use **Refactor** on a call to insert inferred arguments or generate a full specialization next to the selected definition. Generation is available for instances with representable argument patterns and editable definitions. It skips existing full specializations and functions with explicit preconditions or postconditions. For conflicting deductions of a single type parameter, **Quick Fix** can suggest an explicit type when the arguments convert to it.

## Documentation on hover

Hover signatures use short type names, including in template arguments and exception lists. For example, `std.memory.span<uint8>` appears as `span<uint8>` and `std.cryptography.crypto_error.random_failed` appears as `crypto_error.random_failed`. The source link still shows where the declaration comes from.

Place a `/** ... */` comment immediately before a declaration. Hover over its name at the declaration or a use site to see the signature, documentation, namespace and source location. The completion list also displays documentation for functions and individual enum members.

For standard library functions, completion shows the first paragraph. Hover over the function or open Signature Help on a template call to read the full documentation, including examples and return values where provided.

Standard library tooltips and instruction references follow the diagnostic language. In Simplified Chinese, the server uses the bundled translations and falls back to the original English for missing entries. Signatures, operand layouts and the source shown by Go to Definition keep their original spelling.

In `val value: object = 42`, hover over `object` to see the size and alignment of the built-in type and how to inspect the stored value with `is`, `as` and `as?`. Completion offers `object` without an import.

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

In an AArch64 or x86-64 instruction that accepts Jvav values, type `regi` to complete `register_of`. For example, `mov(register_of(result), register_of(value))` copies `value` to `result`. Inside the first pair of `register_of` parentheses, completion offers writable integer locals. For the source it also offers read-only locals and by-value parameters. LLVM chooses the registers for this instruction.

Type `__` to select `aarch64`, `x86_64`, `jvm` or `msil`, then narrow the list with a mnemonic. For example, `__x86_64_vmread` shows operand forms and `__msil_ldc_i4` shows the encoding and stack behavior of `ldc.i4`. Hover over an instruction for its signature or operand details. The search term `__vmenter` finds the Intel VMX and AMD SVM entry instructions. The [catalog](https://github.com/heckerpowered/Jvav/blob/main/src/stdlib/intrinsic/README.md) explains the reference data.

Items marked “reference only” are reserved spellings. Calling them produces a diagnostic. To insert a callable fence, use `thread_fence` from `std.intrinsic` or `atomic_thread_fence` from `std.concurrency.atomic`.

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

## Conditional compilation

The default **No target** setting leaves the build target open. For example, you can edit Windows driver sources on macOS and navigate to WDK declarations. A platform guard only reports an error when it fails for every applicable target. The editor dims code only when all applicable targets skip it.

The server binds one implementation at a time when declarations are mutually exclusive. Editing or requesting hover in another conditional branch switches the file to a compatible view. Use **Jvav: Select Analysis Target** to check a specific platform across the project. Select **No target** to clear the setting. Build scripts still use host conditions. These settings do not change the target passed to the compiler.

Set `jvav.server.release` for the release profile. The editor completes directives, `target.` conditions, file-local names and package definitions. After a terminal build, run **Jvav: Refresh Project Sources and Conditions** to load the latest cached `build.jvav` definitions for the selected target and profile. The editor never runs a build script to collect these values. Before the first build, optional `jvav.server.defines` values override the project snapshot for editor analysis.

```json
{
    "jvav.server.target": "x86_64_windows",
    "jvav.server.release": true,
    "jvav.server.defines": { "ENABLE_LOGGING": false, "API_VERSION": 3 }
}
```

## Source packages

In a trusted workspace, projects with `build.jvav` use Lakers for F5 and Ctrl+F5. The extension runs the native Lakers executable next to a configured compiler, then falls back to the bundled executable or `lakers` on PATH. Use matching versions of Lakers and Mamba. Run `heli add --path ../geometry` from the application to include a local library.

Run `heli add csv` in a project terminal or add `package("csv")` inside the product block in `build.jvav` and run `heli install`. Helicopter downloads package sources from Git into the project cache. The VSIX and KDJ omit these sources. Keep the extension and terminal toolchain versions aligned. Native bindings such as `vulkan` require a separately installed runtime library.

Indexing and the pre-launch save step use `lakers metadata --json --sources-only` to discover files from the last locked dependency graph without running build scripts. After editing dependencies, run `heli install` or build the project to refresh the lock. Missing packages appear in the language server output. A build executes ordinary `fun build` scripts for the project and its dependencies on the host.

The per-project list takes precedence over folder-wide `jvav.dependencyPaths` when the build script declares dependencies. Manual project roots and standalone sources retain their existing behavior.

## Index dependencies and import names

The language server indexes the [bundled standard library](https://github.com/heckerpowered/Jvav/blob/main/src/stdlib/README.md) for completion and automatic imports. Press F12 on a library call to open its read-only Jvav source. If your project or a dependency supplies the same namespace, the server uses your files for that namespace.

The extension indexes `.jvav` files in the workspace, including unopened files. For a trusted workspace, set `jvav.dependencyPaths` to directories of additional source files. Paths can be absolute or relative to each workspace folder. For example, you can point a separate project at a checkout to edit the library or use the original `std_` functions.

```json
{
    "jvav.dependencyPaths": ["../Jvav/src/stdlib"]
}
```

The extension starts indexing when the workspace contains a Jvav source file. In a trusted workspace with no open Jvav editor, it prepares at most one project in the background. It uses the last active workspace source when available, then looks for a unique `main.jvav` at the shallowest directory level. Opening a different project releases the unused analysis.

Use `"jvav.indexExclude": ["build"]` to skip generated copies of sources during automatic discovery. Entries are directory paths relative to the workspace folder. The default list is empty. Open files and explicitly configured dependencies remain available. This setting does not change build inputs or hide files in Explorer.

Type `import ` to list indexed namespaces. After a dot, completion replaces only the unfinished segment. Hover over an enum to see its members or press F12 to open its declaration.

Choose `memory_order` or `atomic_thread_fence` from completion to insert `import std.concurrency.atomic` after the file's namespace and existing imports. Typing `memory_order.` lists the enum members. Changes to saved dependencies update the index. Mamba automatically selects imported standard library modules. Pass other dependencies explicitly on the command line.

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

On macOS, the first launch of a new executable can delay a restart. To keep the existing server running during that delay, build in a separate directory and run the following from the repository root with a trusted local build. The script starts and shuts down the new server before replacing the watched executable atomically. It leaves the previous executable in place if startup fails.

```sh
node src/vscode/stage-server.js build/vsix/lsp build/managed/lsp
```

## Build the extension

Start at the [repository root](https://github.com/heckerpowered/Jvav). Install the [compiler build prerequisites](https://github.com/heckerpowered/Jvav/blob/main/CONTRIBUTING.md#build-from-source) including LLVM, Node.js 22 or later and pnpm 10. CI uses Node.js 24.

```sh
cmake -S . -B build/vsix -G Ninja -DCMAKE_BUILD_TYPE=Release -DMAMBA_LINK_LLVM_STATIC=ON
cmake --build build/vsix --target mamba_llvm kdj
cd src/vscode
pnpm install --frozen-lockfile --ignore-scripts
pnpm run package ../../build/vsix/lsp ../../build/vsix/project
```

The script takes the server and compiler executable paths in that order. It bundles `lakers` and `heli` from the compiler directory. On Windows, append `.exe` to both paths. Relative paths start in `src/vscode`. The script writes a platform-specific VSIX to that directory. When packaging a release toolchain, it includes the notices from the toolchain's `licenses/` directory.

For editor-only development, build just the `lsp` target and run `pnpm run package` with no arguments. This uses the server from `build/vsix` and omits the compiler. Running a program with that package requires `jvav.compiler.path` or `mamba` on PATH. Projects with `build.jvav` also need `lakers` beside the configured compiler or on PATH.

## Use the language server with another editor

Launch `lsp` over standard input and output. The server implements the Language Server Protocol with full-document synchronization and UTF-16 position offsets. Standard open, change and close notifications are sufficient for open documents.

For cross-file analysis of unopened files, the VS Code extension also sends the custom notification `jvav/workspaceFiles`. Its parameters have the following shape.

```ts
{
    reset: boolean,
    files: { uri: string, text?: string }[]
    folders?: { uri: string, projects?: string[], dependencies?: string[], projectFiles?: Record<string, string[]> }[]
}
```

The optional `projectFiles` maps a project’s `src/` URI to the exact source URIs of that project and its local packages. On a full reset, `folders` can replace the workspace folders supplied during initialization. Use absolute URIs for folders, project roots and dependencies.

Set `reset` to `true` to replace the entire set of saved files or `false` to update only the listed entries. Omit `text` to remove a saved file. An empty string represents a file with no contents. These updates leave unsaved editor buffers intact.
