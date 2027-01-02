# Jvav extractor for CodeQL

Mamba can export a checked compilation as [TRAP](https://codeql.github.com/docs/codeql-overview/codeql-glossary/). The extractor uses the compiler's bound syntax, symbol identities and control-flow graphs. CodeQL imports the TRAP file using [jvav.dbscheme](jvav.dbscheme). The [QL library](jvav.qll) exposes these relations to queries.

This is an experimental language pack. It needs a [Mamba build](../../CONTRIBUTING.md#build-from-source) from this checkout. Building Mamba does not require CodeQL.

## Create a database

Use the CodeQL CLI with the extractor directory on its search path. Run these commands from the Jvav repository root. The example selects one project so unrelated programs with their own entry points stay separate.

```sh
export JVAV_MAMBA="$PWD/build/mamba"
pack="$PWD/tools/codeql"
db="$PWD/build/ascii-codeql"
codeql database create "$db" --language=jvav --search-path="$pack" \
    --source-root="$PWD/examples/ascii-rasterizer" --build-mode=none
codeql query run "$pack/Calls.ql" --database="$db"
```

The [database creation command](https://docs.github.com/en/code-security/reference/code-scanning/codeql/codeql-cli-manual/database-create) expects a new database directory. The launcher runs `mamba --emit-codeql --project .` in the source root. It reads `build.jvav` to select sources and settings. It stops after checking the program, before code generation or linking. Set `JVAV_MAMBA` to the compiler executable or put this build of `mamba` on `PATH`. Windows uses [autobuild.cmd](tools/autobuild.cmd).

For a file list, use an explicit command with Mamba on `PATH`. Put all files that share bindings in the same invocation, in initialization order.

```sh
codeql database create ../program-db --language=jvav --search-path="$pack" \
    --command="mamba --emit-codeql lib.jvav main.jvav"
```

For a project with multiple products or package dependencies, pass the normal Mamba options in that command, for example `mamba --emit-codeql --project . --product app --dependency-plan plan.json`. Supply an existing dependency plan. Extraction does not resolve packages. The selected target, release mode and definitions affect which code is visible.

## Export without the CLI

```sh
build/mamba --emit-codeql -o build/ascii-extraction --project examples/ascii-rasterizer
```

Each invocation writes one uncompressed `trap/mamba-*.trap` under the output directory and archives the original source bytes under `src/`. Use a fresh directory to isolate each snapshot. The standalone output still requires import by CodeQL before it can be queried. Omit `-o` inside CodeQL so Mamba uses `CODEQL_EXTRACTOR_JVAV_TRAP_DIR` and `CODEQL_EXTRACTOR_JVAV_SOURCE_ARCHIVE_DIR`. Input or analysis errors prevent TRAP publication.

## Query model and limits

- [Calls.ql](Calls.ql) lists call sites with source locations and statically selected targets. Overloads have distinct symbol identities even when their names match. An indirect call has no inferred target. A virtual call records the selected declaration only.
- `Node.getChild(i)` follows Mamba's bound tree. Some nodes share children. `isGenerated()` identifies nodes appended after parsing. The tree includes lowered expressions and instantiated bodies. It does not preserve every token or every intermediate compiler rewrite.
- `Call.getArgument(i)` uses bound operand slots. `getArgumentInEvaluationOrder(i)` follows evaluation order, with omitted defaults last. Slots and steps start at zero. A receiver or function value can occupy the first slot.
- `BasicBlock` exposes Mamba's ordinary graphs, including ordered operations, branches, handler edges and nested expression exits. There is no separate graph per constant evaluation or interprocedural data-flow library.
- The archive includes project and package inputs. The build description, embedded library bodies and generated foreign bindings are outside that set. Referenced external symbols retain their names and types.
- Locations use one-based lines and inclusive UTF-8 byte columns. Conditional masking preserves offsets. Files rewritten by experimental transition lowering have `File.isExpanded()` and no source locations until Mamba supplies an offset map. Zero-width synthetic nodes also lack locations.

The design follows the C# extractor's separation of [expression facts](https://github.com/github/codeql/blob/main/csharp/extractor/Semmle.Extraction.CSharp/Entities/Expression.cs) and [invocation binding](https://github.com/github/codeql/blob/main/csharp/extractor/Semmle.Extraction.CSharp/Entities/Expressions/Invocation.cs). Jvav has its own schema and QL classes. C# query packs expect a different database.
