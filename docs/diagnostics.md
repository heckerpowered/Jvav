# Mamba diagnostic language packs

Mamba includes English and Simplified Chinese diagnostics. The command-line compiler and language server share messages for lexing, parsing, binding, control flow and purity. Language packs also cover Mamba's driver and backend errors. Messages from the operating system and LLVM retain their original wording.

## Selecting a language

Use `--locale` to select a built-in language or `--language-pack` to load a [custom translation](#creating-a-language-pack). Run these examples from a source checkout after [building the compiler](../CONTRIBUTING.md#build-from-source). In an extracted toolchain, replace `build/mamba` with `bin/mamba`.

```sh
build/mamba --locale zh-CN main.jvav
build/mamba --locale en main.jvav
build/mamba --language-pack translations/ja.mlang main.jvav
build/lakers --locale zh-CN --help
build/heli --locale en --help
```

The `jvav` runner, Lakers and Helicopter share Mamba's catalog, environment defaults and language options. A relative language pack path is resolved in the directory where you started the command. The tools pass that absolute path to Mamba even when compiling dependencies in other directories. Custom translations must include the `jvav_`, `kdj_`, `lakers_` and `heli_` messages from the current catalog.

The driver processes options from left to right. A language option applies to subsequent command-line errors and to the entire compilation. Use `--locale auto` to restore the environment default. The driver writes diagnostics to standard error. On Windows, console text uses Unicode and redirected diagnostics use UTF-8. LLVM writes IR and object files, including output sent to standard output with `-o -`.

## Command-line output

A source diagnostic shows the location and message, the source line and a marker under the affected range. Line numbers and byte columns start at 1. Tabs expand to four-column tab stops. For a range that spans multiple lines, the marker covers only the first line. A single `^` marks missing syntax.

```text
bad.jvav:1:9: error: undeclared identifier 'missing'
  1 | val x = missing
    |         ^~~~~~~
```

On terminals that support color, errors appear in red, warnings in yellow and markers in green. Redirecting standard error or setting `NO_COLOR` to a nonempty value selects plain text.

## SARIF reports

Use `--sarif` to check sources and write a [SARIF 2.1.0](https://json.schemastore.org/sarif-2.1.0.json) report. Run from the repository root to keep source paths relative to the checkout.

```sh
build/mamba --sarif main.jvav
build/mamba --sarif --locale zh-CN main.jvav -o diagnostics.sarif
build/mamba --sarif --project . -o project.sarif
```

The default destination and `-o -` both select standard output. Terminal diagnostics still go to standard error. In this mode `-o` selects the report file and Mamba skips executable generation. Choose a separate invocation for code generation, project descriptions or proof reports. The usual project configuration and dependency requirements apply.

Each entry in `runs[0].results` contains a severity, a localized message and the source range. Named warnings keep their diagnostic code, such as `check-then-act`. Diagnostics without a specific code use `mamba-error`, `mamba-warning` or `mamba-note`. Additional source locations appear in `relatedLocations` on the same result. Lines and UTF-16 columns start at 1 and the end position is exclusive.

Warnings alone leave the exit status at zero. Source errors produce a report and a nonzero exit status. A successful check with no diagnostics writes an empty results array. Command-line and input failures can stop the check before a report is written. Use a fresh output path in CI to avoid reading a previous run's report.

### GitHub code scanning

On branch pushes and pull requests, [CI](../.github/workflows/ci.yml) uses the Linux x64 toolchain from the same run. [The collector](../tools/code_scanning.py) checks each Jvav project separately, including the self-hosted compiler, package and example projects, and the source trees of the test projects. It also checks the standalone device examples and Jvavify adapters. The compiler selects standard library modules through imports and target conditions. Standalone compiler fixtures include intentional errors and stay outside the scan.

The collector maps embedded library paths back to `src/stdlib/` and combines identical diagnostics. Source errors are included in the report. If an invocation crashes or produces no report, the scan fails without publishing a partial replacement. A separate job [uploads the SARIF file](https://docs.github.com/en/code-security/how-tos/find-and-fix-code-vulnerabilities/integrate-with-existing-tools/upload-sarif-file) under the category `mamba-jvav`. Look for **Mamba** in [Code scanning alerts](https://github.com/heckerpowered/Jvav/security/code-scanning). The scan runs independently of the required `Compile` check and release jobs.

To collect the same report from the repository root with an LLVM-enabled Linux build, run `python3 tools/code_scanning.py build/mamba build/mamba.sarif`. Project descriptions can execute build scripts. The collector does not run test suites or the resulting applications.

CI also runs the [experimental Jvav CodeQL extractor](../tools/codeql/README.md#github-code-scanning) independently. Its query results use the category `codeql-jvav`. Leave CodeQL default setup disabled to allow the workflow to upload those results.

## Tracing a secret value

When a `constant_time` check cannot establish that an index, shift count or loop condition is public, the error marks the use. The path starts with the source and ends at the use. Each arrow points to a value or operation that depends on the preceding value.

For example, `secret parameter 'key' → offset → index → array index` means that `offset` depends on `key`, `index` depends on `offset`, and the array access uses `index`. The notes start at the declaration of `key` and follow the same direction. A local passed by reference may have unknown secrecy even when the compiler cannot identify a secret input.

The command line shows a source excerpt for each step. The language server attaches the steps to the error as related locations. The checker reports one dependency path and considers all writes to each local, including writes in later loop iterations. A note at a reference binding or call explains where the checker could no longer establish that a value was public.

## Reading a template diagnostic

Read the first line for the cause. When two arguments give different types for the same template parameter, the compiler marks the conflicting argument and identifies both sources of the type. For example, consider this declaration and call.

```jvav
fun choose<T>(left: T, right: T): T = left
val result = choose(1, "2")
```

The English message reads `'choose' needs one type for 'T', but argument 1 gives int and argument 2 gives string`. If the caller intended two numbers, pass `choose(1, 2)`. If it intended two strings, pass `choose("1", "2")`.

Errors inside a template body include the instance being checked. The command line lists related locations under the source marker. In VS Code, follow the related locations to the caller or the declarations involved. When the definition is in another file, the calling file also shows the error at the call site.

For a failure during a pack iteration or fold, the compiler can mark the original argument even when another template forwards the pack. For example, the addition below fails on argument 4, `"12"`. The related locations include the fold expression and both calls. Arguments are numbered from 1, excluding the receiver in a method call.

```jvav
fun subtotal<Items...>(items: Items...): int = (0 + ... + items)
fun invoice<Items...>(items: Items...): int = subtotal(items...)
val total = invoice(120, 35, 8, "12")
```

An empty fold may need an initial value. For example, if an empty product should be 1, write `(1 * ... * factors)` for a left fold or `(factors * ... * 1)` for a right fold.

Read the declaration alongside the concrete call to see which form the compiler selected. For example, `inspect<int, Box>` can use the partial specialization `inspect<int, U>(a: int, b: U): int`. The notes distinguish primary templates, full and partial specializations, and show the receiver for extension functions. When the call is ambiguous, the notes list candidate signatures. An instruction with no matching overload also lists available forms.

Long call paths show the outermost call and the two calls closest to the error. The omitted count indicates how many intermediate calls were skipped. Up to three candidate declarations are shown. These display limits do not affect template selection.

## Writing a template diagnostic

Inside a `constexpr` block, use `assert(N > 0, "N must be positive")` to report a failed condition at the template call. The one-argument form retains the standard assertion diagnostic and its instantiation trace. An assertion checks the selected body. Use a constraint when a failing condition should remove an overload from consideration.

Pass a function parameter as the third argument to mark the corresponding input, even if the value is only known at run time.

```jvav
import std.type_traits

fun validate<T>(value: T) {
    constexpr {
        assert(is_same<T, int>(), "{function} expects int for argument {position}, got {type}.", value, zh: "{function} 的第 {position} 个实参必须是 int，实际为 {type}。")
    }
}

fun example() {
    validate(true)
}
```

The marker covers `true`. The English diagnostic reads `validate expects int for argument 1, got bool.` The selected message must be a nonempty UTF-8 string literal. Optional `en:` and `zh:` translations override the default message for the corresponding language.

The third argument can also be the current element in a loop over a parameter pack. Direct forwarding preserves the original call name, argument position and type. Positions start at 1 and exclude the method receiver. Without a target, braces in the message are literal.

The standard library uses this feature for unsupported output types. In `println("Error creating file: ", e)` with `e: file_error`, the diagnostic marks `e`. To supply text for the error, pass `describe(e)` as the second argument.

```jvav
fun describe(e: file_error): string_view {
    if (e == file_error.already_exists) return "File already exists"
    return "Unable to create file"
}
```

## Default language

| Caller | Selection |
| --- | --- |
| Command line | Use the first nonempty value of `LC_ALL`, `LC_MESSAGES` and `LANG`, in that order. If all three are empty or unset, use Simplified Chinese. |
| Language server | Prefer the file specified by the process environment variable `MAMBA_LANGUAGE_PACK`. If loading fails, log the error and use the built-in language selected by the client's `initialize.params.locale` or the environment default. |
| C++ API | `analyze_sources(sources, options, language)` and `parse_sources(sources, options, language)` accept a read-only `mamba::language_pack`. Omitting the language argument selects Simplified Chinese. |

Mamba matches built-in languages by primary language tag. It recognizes `zh` and `en` in forms such as `zh_CN.UTF-8` and `en-US`. The `C` and `POSIX` locales and unsupported environment locales select English. Explicitly passing an unknown tag or an invalid language pack on the command line produces an error.

## Creating a language pack

Copy [en.json](../src/mamba/locales/en.json), keep the keys, translate each value and save the file as UTF-8. Use each argument exactly once. Argument numbers start at 1 and can appear in any order. For example, the English message below names the expected type first, while the Chinese translation starts with the context of the error.

| Language | `type_mismatch` |
| --- | --- |
| en | `expected $2 for $1, got $3` |
| zh-CN | `$1需要 $2，实际为 $3` |

Run the language pack compiler from the repository root to create a standalone pack without rebuilding Mamba. This example assumes the translation is in `translations/ja.json`.

```sh
python3 src/mamba/tools/compile_languages.py --output translations translations/ja.json
```

The regular CMake build uses Python 3 to generate both built-in packs and embed them in Mamba, Lakers and Helicopter. Distributable copies are available under `src/mamba/languages/` in the build directory. Regenerate the corresponding packs whenever a message key or argument count changes.

## Binary format

The header contains the four-byte signature `MLPK`, a one-byte version number (1) and a 16-byte fingerprint of the message table. Sort the keys by name and write one line per key in the form `name:arity\n`. The first 16 bytes of the SHA-256 digest of these lines form the fingerprint. The loader uses it to detect incompatible message tables.

Messages appear in key order. A message with N arguments has N + 1 segments. Each segment contains a two-byte little-endian text length, a one-byte argument index and that many bytes of UTF-8 text. Index 0 marks the final segment. Any other index identifies the argument to append immediately after the text. Empty text allows an argument at the start of a message or two adjacent arguments.

The loader checks the fingerprint, record boundaries, argument indices and end of file. Each generated C++ message ID contains the index of the first segment and the argument count. The formatter looks up the segments by index and appends text and arguments in order. It treats names and operators from the source as data.

## File check followed by an operation

Mamba and the language server report `check-then-act` when a file operation depends on `std.io.filesystem.file.exists()` and both calls use the same unchanged path. For example, `if (file.exists(name)) file.read_text(name)` produces a warning at `read_text` with a note pointing to `exists`. An existence query describes a moment in time. Another process can change the file before the operation runs. Perform the operation directly and handle its result when possible.

The first version recognizes direct branches, negation, Boolean comparisons, necessary short-circuit conditions, loops, returning guards and immutable local Boolean aliases. Path matching uses bound symbol identities, immutable local aliases or identical constant strings. Merely displaying an existence result, operating on another path or performing an operation after both branches merge does not trigger the rule. A user-defined class with methods named `exists` and `read_text` does not acquire these semantics.

This is a warning about a potentially stale check. It does not prove that another process changes the file. The analysis deliberately skips mutable or borrowed path identities, computed path equivalence, filesystem aliases, interprocedural dependencies and predicates beyond its tracking limit. It does not infer operating-system-wide exclusion from an ordinary application lock. It uses the existing per-file control-flow diagnostic cache. `[shutup(check_then_act)]` suppresses the warning in its scope.

The API model follows the filesystem check/use distinction documented by [CodeQL](https://codeql.github.com/codeql-query-help/cpp/cpp-toctou-race-condition/). The implementation uses Mamba's own syntax, bindings and control-flow graphs. It does not copy another analyzer's rule implementation. [GCC's analyzer documentation](https://gcc.gnu.org/onlinedocs/gcc/Static-Analyzer-Options.html) describes the precision and cost limits of general path exploration, and [Clang's inlining documentation](https://clang.llvm.org/docs/analyzer/developer-docs/IPA.html) describes bounded interprocedural analysis. This first version keeps the check intraprocedural and bounded for interactive use.
