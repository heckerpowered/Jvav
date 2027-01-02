# The Mamba front end

Mamba reads source files, parses them into syntax trees, resolves names and types, checks control flow and purity, and infers escaping exceptions. The compiler and language server share this analysis.

- To use the front end from C++, start with [the integration guide](#7-integration).
- For the experimental command-line lowering of `transition`, see [state transitions](transitions.md).
- To change how Mamba scans source files, see [the lexer core](#2-lexer-core) and [chunk boundaries](#3-safe-chunk-boundaries).
- To trace a diagnostic, follow [name lookup](#8-declarations-and-name-lookup), [semantic binding](#9-semantic-binding), [control flow](#10-statement-lowering-and-control-flow-graphs), [purity checking](#11-purity-checking) and [exception inference](#111-inferred-exceptions).

The lexer processes read-only source ranges and produces ordered tokens, line starts and diagnostics. Task order, chunk boundaries and SIMD width must all yield the same result for a given input.

## Conditional compilation

Mamba selects branches before collecting imports, asking Clang for bindings or parsing Jvav declarations. Each directive occupies one line. Put `#` at the first nonblank position outside a comment. A group starts with `#if`, accepts any number of `#elif` branches and an optional final `#else`, and ends with `#endif`. Groups can nest.

```jvav
#if target.windows
fun platform_id(): int = 1
#elif target.posix
fun platform_id(): int = 2
#else
#error "This application requires Windows or POSIX"
#endif

fun main(): int = platform_id()
```

The first true branch wins. An inactive import never opens a header or loads a module. An inactive branch contributes no declarations, definitions, warnings or errors. Its conditional directives still have to balance.

| Directive | Effect in the active branch |
| --- | --- |
| `#define LOGGING` | Define the file-local boolean `LOGGING` as true. |
| `#define VERSION 3` | Bind an integer. An optional `=` may precede the value. |
| `#define MODE "fast"` | Bind a string. |
| `#undef LOGGING` | Remove the name from the current file, including an initial package definition. |
| `#error "message"` | Stop compilation with a source diagnostic. |
| `#warning "message"` | Report a warning and continue. |

Conditions must have type `bool`. Expressions support boolean, signed 64-bit integer and string literals, names, parentheses, `!`, comparisons, equality, `&&` and `||` in that order of precedence. Both sides of a comparison must have the same type. Booleans permit equality and inequality only. Use `defined(NAME) && NAME` for an optional flag. A defined false flag still satisfies `defined(NAME)`. Directly reading an unknown name is an error unless short-circuit evaluation skips it. Remove a name before defining it again. Definitions are visible only in directives. There is no text substitution.

| Built-in conditions | Selection |
| --- | --- |
| `target.windows`, `target.linux`, `target.darwin` | Windows, Linux or macOS |
| `target.android`, `target.ios`, `target.uefi` | Android, iOS/iPadOS device or UEFI firmware |
| `target.posix` | Linux, macOS, Android or iOS/iPadOS |
| `target.desktop`, `target.mobile` | Linux, macOS or Windows for desktop. Android or iOS/iPadOS for mobile. Together they cover the hosted targets. |
| `target.freestanding` | External stream provider or UEFI |
| `target.allocation_failure` | The string `"terminate"` (default) or `"propagate"` selected for the native product |
| `target.hosted`, `target.provider` | Native OS services or an external stream provider. UEFI sets neither flag. |
| `target.aarch64`, `target.x86_64` | Native architecture |
| `target.jvm`, `target.msil`, `target.wasm`, `target.vulkan` | Managed, WebAssembly or shader output, with native OS and architecture flags cleared |
| `target.debug`, `target.release` | Build profile, independent of optimization and debug symbols |

The compiler reserves `target` and `defined`. A bare file check uses the host and debug profile by default. Use `--target` and `--release` to select other conditions. To select a whole file, enclose its namespace, imports and declarations in `#if` and `#endif`. The standard library uses this form. The earlier first-line `// jvav:target` selector remains supported for existing projects. Use `--define` for Jvav conditions and `-D` for the external C/C++ compiler.

```sh
mamba --target aarch64_linux --release --define LOGGING --define VERSION=3 --define 'MODE="fast"' main.jvav
```

In a project, [build script definitions](kdj.md#package-conditions) apply to the package's own sources. For C++ clients of the front end, call [`select_branches`](../src/mamba/include/code_analysis/conditional.h) before import discovery. Keep the result alive while the compilation holds views into the selected source. The pass preserves line endings and byte offsets so diagnostics still identify the original locations.

## 1. Data flow

```text
file A ──┬─ lex [0, a) ────► slot 0 ─┐
         ├─ lex [a, b) ────► slot 1 ─┼─► cursor A ─► parser A
         └─ lex [b, end) ──► slot 2 ─┘

file B ──── lex [0, end) ──► slot 0 ───► cursor B ─► parser B
```

Each file enters the scheduler independently. Parsing can start on file B as soon as it is ready. The parser for file A waits only for the tokens it needs next. For a single small file, the same task goes straight from lexing to parsing, avoiding another trip through the queue and a handoff between threads. For large files, tasks can finish out of order.

| Unit | Boundaries | Purpose |
| --- | --- | --- |
| Source chunk | At file boundaries or just after a complete line break outside a block comment | Run in parallel with separate output for each chunk |
| SIMD vector | A fixed number of consecutive bytes | Search bytes in parallel within a chunk, even across token boundaries |
| Token | Defined by the lexical rules | Smallest unit of parser input |

The scheduler queues work at chunk granularity. Individual tokens and SIMD vectors never enter the task queue.

## 2. Lexer core

The caller owns the source buffers and keeps them unchanged until scanning finishes. A chunk holds a view into one buffer. Positions are zero-based byte offsets from the start of the file. Ranges include the start and exclude the end.

```cpp
struct source_chunk {
    std::size_t file_offset;
    std::string_view bytes;
};

[[nodiscard]] lexed_chunk lex(source_chunk source);
```

The [lexer](../src/mamba/src/code_analysis/lexer/lexer.cpp) writes only to its own output. The scheduler tracks the file and sequence number of each chunk. Whitespace contributes to the line index but produces no tokens. The source buffer preserves the original spelling.

Each scanner takes the **remaining unconsumed bytes** as input. Only the outer loop in `scan_chunk` advances the cursor.

| Operation | Responsibility |
| --- | --- |
| `scan_chunk` | Skip horizontal whitespace and record the offset after each line break. |
| `scan_identifier_or_keyword` | Read the entire identifier before passing its spelling to `classify_keyword`. |
| `scan_integer` | Return the token length and either an integer value or a diagnostic. |
| `scan_character` | Consume a single-quoted character literal and its optional prefix, stopping at a line break. |
| `scan_string` | Distinguish plain strings, escaped strings and unterminated strings. |
| `scan_punctuation` | Select the longest valid operator or punctuation mark. |

The first byte selects the scanner. Each iteration consumes at least one byte. An invalid byte produces one `bad_token` and one diagnostic. The lexer returns at the end of a chunk. Only the [token cursor](../src/mamba/src/code_analysis/lexer/token_cursor.cpp) can report end of file (EOF).

## 3. Safe chunk boundaries

Identifiers, integers, operators, character literals, strings and `//` comments end on the same physical line. A block comment can extend across several lines. The scanner records each comment's byte range for the language server and preserves its line breaks in the line index. The parser sees only the surrounding tokens.

The [scheduler](../src/mamba/src/code_analysis/lexer/pipeline.cpp) plans chunks incrementally. Let `B` be the target chunk size in bytes.

1. For the first chunk, start searching at offset `B`. For subsequent chunks, start at the first multiple of `B` at or after the chunk's start.
2. Find the next CR or LF. Include that byte in the chunk. If a CR is immediately followed by LF, include both bytes even if the pair crosses a window boundary.
3. If a block comment crosses the proposed boundary, extend the chunk to the first line break outside the comment. Skip delimiters inside character literals, strings and line comments. A block comment ends at the first `*/`. An unterminated comment extends to EOF and produces a diagnostic at its opening delimiter.
4. If the search reaches EOF, include the remaining bytes in the final chunk. A trailing line break creates no extra chunk. An empty file still gets one delivery so the consumer can observe EOF.
5. Schedule the chunk as soon as its bounds and buffer reservation are available. Limit the number of chunks in flight per file to avoid scanning the entire file before parsing starts.

A file containing one very long line may yield only one chunk. SIMD still applies within it. Any change that allows a token to span physical lines must also account for chunk boundaries.

The lexer builds the line index as it scans. Every file starts with a line at offset 0. The chunk that consumes a line break records the start of the next line. The next chunk does not record that position again. A final line break leaves an empty line at the end of the file.

## 4. SIMD scanning

The scalar and SIMD implementations share the same token rules. Vector operations answer local questions such as which byte first falls outside an identifier. The least significant mask bit corresponds to the lowest address. Only complete vectors are loaded within a chunk. Bounded scalar reads handle the tail. The scanner assumes neither readable memory beyond the mapping nor extra zero padding.

| Range | Vector query | How the scanner uses the result |
| --- | --- | --- |
| Split point search | CR or LF | Find the first complete line break. |
| Whitespace | Space, tab, CR or LF | Skip the whitespace prefix and enumerate line breaks within it. |
| Identifier | ASCII letter, digit or underscore | Find the first byte that fails to match. |
| Integer | Digit valid in the selected base | Find the digit span and check for overflow during conversion. |
| String | Double quote, backslash, CR or LF | Jump to the first byte requiring special handling. |

The scanner consumes each mask where it is produced. Short tokens can take the scalar path directly. Punctuation can span three bytes, as in `<=>` or `<<=`. The scanner checks the remaining length before looking ahead. For example, `===` yields `==` followed by `=`. This avoids consuming overlapping candidates twice or recognizing operators inside strings as separate tokens.

### Binary data

`byte` is a built-in unsigned 8-bit integer for binary data. It occupies one byte and ranges from 0 through 255. Overloads, template arguments and `typeof` distinguish `byte`, `uint8` and `char8`. A value of any of the three types converts losslessly to the others. Use `byte[16]` for sixteen inline bytes and `span<view byte>` to read a range without copying it.

### Character types and literals

`char` is an alias for `char8`. Each character type holds one unsigned code unit. Each has a distinct type identity and follows the arithmetic and conversion rules of the unsigned integer of the same width.

| Type | Width | Literal | Value |
| --- | --- | --- | --- |
| `char`, `char8` | 8 bits | `'A'` or `u8'A'` | 0x41 |
| `char16` | 16 bits | `u'中'` | 0x4E2D |
| `char32` | 32 bits | `U'😀'` | 0x1F600 |

The lexer reads the prefix and quoted contents as a single token. The parser decodes one Unicode scalar from UTF-8 source or a Unicode escape (`\u` with four hex digits or `\U` with eight). The scalar must fit in one code unit of the selected encoding. For example, `'中'` needs three UTF-8 bytes and `u'😀'` needs a UTF-16 surrogate pair, so both are errors. The prefix determines the type even when an assignment declares a wider destination.

Character literals accept `\0`, `\a`, `\b`, `\f`, `\n`, `\r`, `\t`, `\v`, `\\`, `\'` and `\"`. Use `\x` followed by one or more hexadecimal digits for a raw code unit within the type's unsigned range. For example, `'\xFF'` stores byte 255 and `u'\xD800'` stores a single surrogate. Raw units can be used to process incomplete or ill-formed input. Empty literals, multiple characters, invalid escapes and overflow are diagnosed.

### Strings and backslashes

Source text inside double quotes must be valid UTF-8 after escape processing. An unprefixed literal or `u8"…"` has type `string` (`string8`). The parser encodes `u"…"` as `string16` and `U"…"` as `string32`, using the native byte order of the target. Prefixes are adjacent to the opening quote. See [strings and views](../src/stdlib/README.md#strings-and-views) for indexing, slicing and ownership.

Ordinary strings and C strings use the character escapes above. Each escape denotes a Unicode scalar encoded at the selected width. In strings, `\x` takes exactly two hexadecimal digits. Unknown and incomplete escapes are errors. Ordinary strings may contain zero. C strings reject embedded zero and add one terminating zero.

A raw UTF-8 literal starts with `r"`. It ends at the next double quote, treating every backslash as ordinary text. A physical line break always stops the scan. Line continuation and escaping a quote by doubling it are unsupported.

| Source | Result |
| --- | --- |
| `"a\"b"` | One string with the value `a"b` |
| `"a\\"` | One string with the value `a\` |
| `"a\n"` | The letter `a` followed by a line feed. |
| `r"a\n"` | Three bytes spelling `a\n`. |
| `"a""b"` | Two adjacent string tokens |

For a non-raw string, search for the next special byte after the opening quote. At a backslash, check whether another byte follows before a line break. If so, skip both bytes and resume the search. The first unskipped double quote closes the string. An odd run of backslashes before a quote therefore escapes it, while an even run lets it close the string. If a backslash occupies the last byte of a vector, check the next byte within the chunk and reload the vector from the first unconsumed position. Tasks need no shared escape state.

A CR, LF, end of file or lone trailing backslash before the closing quote produces one unterminated string diagnostic. The error token covers every byte from the opening quote up to the line break or end of file, including any trailing backslash. The whitespace scanner consumes the line break. A zero-length diagnostic at the end of the file is valid, but the scanner must never read a byte at that position.

An unescaped UTF-8 string refers directly to the source range between the quotes. The syntax tree owns the decoded bytes for escaped and wide literals. Scanning and decoding follow the same escape rules.

### Other lexical conventions

- Identifiers match `[A-Za-z_][A-Za-z_0-9]*`. Keyword matching is exact and case-sensitive and runs after the full spelling has been consumed. For example, `extern` is a keyword, while `external` and `to` are identifiers.
- The lexer recognizes decimal, `0o` or `0O` octal, `0b` or `0B` binary and `0x` or `0X` hexadecimal notation. A single `0` is valid. An explicit prefix must start with zero and be followed by at least one valid digit. The lexer diagnoses missing digits and digits invalid for the base. A wider magnitude uses a dedicated token whose source span supplies the digits during binding. An invalid value must remain distinguishable from a valid zero.
- Leading zeroes alone leave the base decimal. For example, `010` is ten and both `008` and `0o10` are eight. After a digit invalid for the selected base, recovery consumes the remaining consecutive decimal digits so that `0b102` cannot split into two valid integers.
- The [token kinds](../src/mamba/include/code_analysis/lexer/lexer.h) list the supported operators and punctuation. File length determines EOF. An embedded NUL leaves the rest of the file available for scanning. Unrecognized bytes outside strings follow the invalid-byte recovery rule.

## 5. Output and lifetime

Each `lexed_chunk` is writable only during construction. The parser can look ahead by reading just the token kinds because each field occupies a separate column.

| Column | Representation |
| --- | --- |
| `kinds` | One 8-bit lexical kind per token, separate from AST node kinds |
| `starts`, `lengths` | Byte offsets relative to the chunk and byte lengths, usually 32 bits each |
| `integer_values` | Valid 64-bit integer values in source order |
| `line_starts` | Byte offsets after line breaks, relative to the start of the chunk |
| `diagnostics` | Diagnostic codes and source ranges in order of occurrence |

The three main columns use 9 bytes per ordinary token, excluding spare capacity, integer values and other side tables. The file offset of the chunk uses `std::size_t`. If a chunk exceeds the 32-bit range, its entire offset and length columns use a wider representation. The lexer makes this choice once on entry to the chunk. It must never truncate a long token.

Strings with escapes have a distinct internal kind. The parser sees one string kind for both forms. Invalid integers have their own error kind and take no space in the integer value column. Consuming a valid integer also advances the cursor's integer index. Error recovery uses the same operation to skip tokens. Lookahead leaves all indices unchanged.

The parser copies the kinds, file-relative ranges and literal values it needs into the syntax tree. The AST holds no pointers into temporary columns. The pipeline adds the line starts and diagnostics to the file's result before calling the consumer. Once the callback returns, the pipeline can release the token buffers. Callers must keep the original source alive for as long as they use views into it.

## 6. Ordered publication and backpressure

Each file has a queue of result slots in source order. A worker fills one chunk and publishes it under the scheduler mutex. The consumer reads the completed columns without taking a lock for each token.

Suppose chunks finish in the order `2 → 0 → 1`. Chunk 2 stays in its slot. The parser can start when chunk 0 is published. If lookahead reaches the end of chunk 0 before chunk 1 is ready, only parsing for that file pauses. Once chunk 1 is published, the parser can consume chunks 1 and 2 in succession.

### Watching the pipeline

By default, Mamba draws a compact progress panel on interactive standard error after about 200 ms. The top bar shows overall progress and elapsed time. Stage paths such as `:frontend:parsing` and `:llvm:optimize` have their own bars, with up to six active tasks indented under the corresponding stages. A moving segment indicates activity when the amount of work is unknown. A filled bar and percentage indicate measured progress. The panel collapses when compilation ends.

Lexing, parsing and binding have separate bars so their progress can overlap. Lexing counts bytes scanned. Parsing counts source bytes delivered to the parser after each chunk returns. Binding counts files whose members have been bound, including deferred members once their types are available. Active worker counts follow stage transitions. A parser that enters the binder counts toward binding until it resumes parsing. Short terminals show the three percentages on one line.

LLVM IR generation counts completed files and shows the current functions. During [parallel native compilation](llvm.md#optimization-levels), persistent partitions keep the same numbers from `:llvm:prelink` through `:llvm:thinLTO`. The first stage runs local optimization and produces summaries. The second builds the index, imports selected definitions, optimizes and emits objects. With the whole-program inliner, Mamba instead merges the results of `:llvm:optimize` for `:llvm:wholeProgram` and starts new partitions for `:llvm:emit`. Each active partition shows its current pass, function when available, or object emission. Completed partitions leave the list.

The overall percentage estimates progress through one compiler invocation using stage milestones and completed work. A check-only invocation gives the front end most of the bar. A retry can repeat a stage without moving the overall percentage backwards. Only a successful finish takes the top bar to 100%. The percentage does not predict remaining time.

| Option | Output |
| --- | --- |
| `--progress=compact` (default) | Redraw in a terminal with cursor support, at least 40 columns and three rows. Stay quiet if standard error is redirected or `TERM=dumb`. Set `NO_COLOR` to a nonempty value for an uncolored bar. |
| `--progress=plain` | Write a line per stage to standard error, including in CI and on short runs. |
| `--progress=off` | Disable progress without suppressing diagnostics. |
| `--progress` or `--progress=full` | Show the detailed front-end timeline below. |
| `--progress=replay` | Replay the measured front-end timeline. |

Run `build/mamba --progress a.jvav b.jvav` from a source checkout. The panel covers the front end, including imported library sources. A terminal with cursor control and at least 79 columns and 14 rows refreshes approximately every 80 ms. Short compilations and redirected standard error produce a single summary per analysis. Diagnostics follow the panel. Generated code and analysis reports on standard output remain separate.

The three lanes share one time axis from the start of analysis through binding. Each marked cell indicates some activity during that interval. The durations at the right measure wall time with at least one worker in that stage. Each throughput divides completed work by that stage's active time. The `busy` percentage measures the fraction of pipeline time with activity. The three percentages can add up to more than 100%.

| Stage | Work counted |
| --- | --- |
| Lexing | Source bytes in scanned chunks |
| Parsing | Tokens consumed when a chunk returns, excluding EOF and any token saved for lookahead |
| Binding | Top-level members processed during parsing or after the type index becomes available |

A parser can hand a member to the binder before the file is complete. The worker switches from Parsing to Binding for that call and switches back on return. Other workers may concurrently scan later chunks or parse other files. The `deferred` count reports members processed after waiting for type lookup. Further semantic checks are timed separately as `Checks`. During streaming the panel shows active worker counts. Once binding ends it shows each stage's peak.

The `All 3` lane marks intervals that contained simultaneous activity in all three stages. The `2+ stages` total includes these intervals. Both use measured stage transitions before rounding to display columns. Sequential stages may share a column even when the overlap duration is zero. These measurements describe instrumented work intervals, including scheduling delays. Enabling progress adds timing and synchronization overhead.

For a short compilation, run `build/mamba --progress=replay a.jvav b.jvav`. After front-end analysis, Mamba replays the pipeline over approximately three seconds. The header shows the time scale and position in the original pipeline. The footer shows the measured front-end and subsequent check times. The three-second playback is excluded from both. Press any key in an interactive terminal to skip to the summary. If standard error is redirected or the terminal cannot redraw the panel, only the summary is printed and there is no playback delay.

During playback, `done` compares each stage's completed bytes, tokens or members with its actual final count. The count can reach 100% while the binder is still resolving dependencies. Worker counts and throughput follow the recorded samples. The timeline uses a fixed horizontal scale so that concurrent intervals line up throughout playback. The final panel switches back to `busy` percentages and peak worker counts. The recorder retains up to 256 evenly spaced samples, reducing the sampling rate for longer compilations. Short bursts may fall between frames, but the duration totals still use the original transitions.

### Delivering tokens

The worker that publishes the first outstanding chunk delivers all consecutive ready chunks in source order. It releases the scheduler mutex during the callback and keeps the current chunk at the head of the queue so no second worker can deliver tokens for that file.

The cursor's `peek()` returns a token kind when input is available, `std::nullopt` when the next chunk is needed and `token_kind::end_of_file` at EOF. The EOF token has zero length and its offset equals the file size. Repeated lookahead returns the same result.

When `peek(1)` needs more input, the consumer can leave one token unread. The pipeline saves that token and its value before releasing the chunk. It can carry the token across any number of whitespace-only chunks, so the parser can make progress even with a single chunk in flight.

### Limiting memory use

The scheduler limits the number of chunks in flight per file and estimates their combined buffer usage across the compilation. Each file requests reservations in source order. The estimate allows for column storage and temporary allocations during vector growth. Reserving space before dispatch ensures that later chunks cannot use the capacity needed by an earlier chunk.

A chunk whose estimate exceeds the budget reserves the entire budget and runs alone. The budget limits scheduling. It excludes source buffers, syntax trees, persistent line indices and retained diagnostics.

### Handling failures

A worker exception stops scheduling and wakes waiting workers. Once all workers have joined, the pipeline propagates the first exception to the caller. Recoverable lexical errors travel with each chunk as diagnostics. The pipeline delivers them in input file order, then by source offset, preserving emission order at the same offset.

## 7. Integration

The [lexer core](../src/mamba/include/code_analysis/lexer/lexer.h) provides the synchronous operation `lex(source_chunk)`. The [pipeline](../src/mamba/include/code_analysis/lexer/pipeline.h) exposes `lex_sources(sources, consume, options)`. It uses read-only file views and returns line indices and diagnostics in input order. Callers must keep the underlying source storage alive and unchanged until the function returns.

Calls to `consume(file_index, cursor)` for one file run sequentially but may move between workers. Callbacks for different files can overlap. The parser keeps its context per file and must never retain a cursor reference. Check `cursor.peek()` first and use `cursor.peek(1)` when lookahead is necessary. Return when input is missing. The scheduler calls the consumer again when the next chunk is ready. A callback may leave at most one token pending for lookahead and must consume through EOF on the final chunk. If the callback violates this contract or throws, the scheduler stops dispatching tasks, waits for the workers to exit and propagates the exception to the caller.

The command-line driver maps each input file through fast_io and passes read-only views of the mappings to [`analyze_sources`](../src/mamba/include/code_analysis/compilation.h). Empty files need no mapping. Read failures and lexical, syntax or binding errors produce a nonzero exit status. The driver merges diagnostics by input file and source position, with one-based line numbers and byte columns. A [language pack](diagnostics.md) determines the diagnostic language. By default, the driver runs only front-end analysis. See the [LLVM backend](llvm.md) for IR and object file options. Call [`parse_sources`](../src/mamba/include/code_analysis/parser/parser.h) directly if you need only syntax trees.

Each file has a [recursive descent parser](../src/mamba/src/code_analysis/parser/parser.cpp). When a chunk runs out, the grammar rule waiting for the next token suspends. The callback returns and releases the current chunk. Parsing resumes at the same point when the next chunk arrives. A whitespace-only chunk cannot end an expression. Only the end of the file produces EOF. Files can be parsed concurrently, while grammar rules within one file run in source order.

A [`syntax_tree`](../src/mamba/include/code_analysis/parser/syntax_tree.h) connects parent and child nodes using file-local node indices. Identifiers and unescaped UTF-8 strings store byte ranges into the original file. Escaped and wide strings store the decoded result. Callers that need to recover the original spelling should retain the same source snapshot. On a syntax error, missing tokens have zero-length ranges and missing or invalid expressions retain error nodes.

A three-part `for` header requires both semicolons in `for (initializer; condition; update)`. The form `for (item in source)` traverses an iterable or expands a parameter pack. An integer interval can appear directly after `in`. Both `for (i in a..<b)` and `for (i in a..b)` visit integers in ascending order. The first excludes `b` and the second includes it.

Assignment, `?:` and `condition ? a : b` associate to the right. Both conditional branches and the right operand of `?:` accept assignments. The fallback operator binds more tightly than the conditional. Between shifts and logical AND, precedence decreases from `&` through `^`, `|`, ordering and type tests, then equality. In an ungrouped `if` or `while` condition, a following brace starts the statement body. Group the condition to include a trailing closure. Conversion with `as` or `as?` binds more tightly than multiplication. In `x as int*y` and `x is T? a : b`, the following operand identifies multiplication and conditional selection regardless of horizontal spacing. Use `(p as int*) + n` or `(x is T?) ? a : b` to make the target type explicit. `is` and `!is` have comparison precedence. Other binary operators associate to the left. A `return` or `break` operand must start on the same line as the keyword. The parser checks the original bytes between the keyword and the next token, including when a line break falls on a chunk boundary.

In `val p = lookup() ?: return 1`, Mamba calls `lookup()` once and takes the return branch if the result compares equal to `null`. A raw pointer keeps its type and qualifiers. An optional unwraps one layer, so a present `T*?` containing a null pointer yields that pointer. To check both layers, write `val p = (lookup() ?: return 1) ?: return 2`.

By default, chunks target 64 KiB, each file can have up to 8 chunks in flight and the global budget for estimated in-flight column storage is 256 MiB. A chunk exceeding the budget runs alone. With GCC or Clang, the SSE2 and little-endian AArch64 NEON paths process 16 bytes at a time. Other targets and tails shorter than a vector use the scalar path.

## 8. Declarations and name lookup

After parsing a top-level member, the parser invokes [declaration binding](../src/mamba/src/code_analysis/binding/declarations.cpp) on the same worker. The callback accesses existing nodes in place only for the duration of the call and retains node indices between calls. Each file maintains its own scopes, symbols and unresolved calls. Other files can continue lexing and parsing.

The binder registers a function's name and its parameters in source order before looking up names in the body. A recursive call can use an explicit result type or one already established by a base case. The binder groups forward calls within the file by function name and resolves them when the signature becomes available. After parsing all files, the compilation context collects functions in input order and resolves outstanding calls. An overload set can supply several possible signatures for a closure argument. The binder compares the explicit parameter count and types before checking the body with the selected signature.

For an unqualified free call such as `distance(a, b)`, the binder waits for the argument types before completing lookup. Public functions in their associated namespaces join the ordinary candidates. Template bodies and `requires` expressions use the substituted types. Use `geometry.distance(a, b)` or `::distance(a, b)` to suppress argument-dependent lookup. The [overload rules](draft/chapters/profile.tex) apply to the combined set.

A public extension can satisfy a [structural interface](draft/chapters/templates.tex) when the receiver has no member of that name. Lookup uses the interface's scope and the receiver's declaring namespace. An extension imported only at a call site does not change structural matching.

An `extension R : P, Q { ... }` block publishes its methods as ordinary receiver functions. For each applicable receiver, the binder makes the implementations of requirements available across namespaces and checks both structural interfaces. An `override` must be selected for at least one requirement. A generic block evaluates its `where` constraint using the receiver's type arguments. A block without an interface list groups ordinary extensions and leaves their visibility unchanged.

A [receiver closure](draft/chapters/profile.tex) takes its implicit receiver from the expected function type. For example, in a parameter of type `T.(int) -> int` the receiver occupies the first call slot, and the body names only the integer argument. The [closure binder](../src/mamba/src/code_analysis/binding/closures.cpp) resolves remaining unqualified members on `this` after lexical and namespace lookup. The receiver is supplied at invocation. Captures are taken when the closure is created.

An untyped parameter introduces its own template type. For example, `fun first(a, b) = a` accepts `first(42, true)` and returns an `int`. Each instance deduces its result independently. The binder completes a callee's pending result before it types the enclosing expression, including across files.

An expression body such as `fun answer() = 42` follows the return rules of a block containing `return 42`. An explicit `return work()` in a `void` function evaluates the `void` operand once and exits the function. A bare return and a return of a `void` expression agree during deduction. For a block without a result annotation, the binder finds a common type of all returns after `if constexpr` selection and applies the ordinary return conversions. `int` and `uint32` combine to form `bitint(33)`. Incompatible returns produce one diagnostic pointing to both sites.

Top-level [`extern` declarations](llvm.md#external-functions) follow the same name lookup and call checks as ordinary functions. Each function in a declaration block is a separate top-level member. Its signature becomes available as soon as the parser reads the parameters and return type. Use `context.function_syntax(id).external()` to read the ABI from the declaration. External functions have no body, so `flow_for` returns a null pointer for them.

Top-level variables are local to their file. The binder processes the initializer before introducing the new variable. Lookup proceeds outward from the current scope. Redeclaring a visible outer variable in a nested block produces a diagnostic. A variable declared in a `for` initializer is visible in the condition, update and loop body. Its scope ends with the loop.

The [`compilation_context`](../src/mamba/include/code_analysis/compilation.h) owns each file's syntax tree, symbols and diagnostics. Use `files[i].symbol_for(node)` to get a `symbol_id` from a declaration or reference in the current file, then read the target symbol with `context[id]`. For cross-file references, the ID identifies the target file. The `loop_targets` map associates each valid `break` or `continue` node index with the node ID of its innermost enclosing loop.

### Declarations in call arguments

Use `var` or `val` in place of a writable argument to introduce a local on the successful path. A concrete parameter type, or a generic type fixed by other arguments, supplies the local type. Write `: T` when the call alone cannot determine it.

```jvav
fun positive(n: int, result: mut int): bool {
    if (n <= 0) return false
    result = n
    return true
}

fun twice(n: int): int {
    if (!positive(n, val value)) return 0
    return value * 2
}
```

- A direct Boolean call in `if` introduces the names in the true branch. A negated call introduces them in the `else` branch. For an early-exit guard without an `else`, the failure branch must end in `return`, `throw`, `break` or `continue`. The names then remain available in the enclosing block.
- A direct call in `while` creates fresh bindings on each successful iteration. Compound conditions such as `a || read(val n)` are rejected. Use a nested condition for additional checks.
- A standalone `void` call such as `fill(val answer)` introduces the name after normal return. A call returning a status code needs an existing variable and an explicit status check.
- The destination must be a `mut` or `mut ref` parameter or a forwarding parameter inferred to require write access. A declaration supplies the writable reference implicitly. A reference-carrying adapter such as `hex(val n: int)` can pass it to a scanner. Existing variables still require `hex(ref n)`.
- The callee may read a `mut` parameter before writing. Each attempt starts with zero for numbers and characters, false for Booleans, an empty string for `string`, or null for nullable and pointer types. Other types require an explicitly initialized variable. The callee decides what success means. A successful call that never writes leaves the initial value. The resulting `val` is read-only and `var` is mutable.

### Read-only extension properties

A file-scope `val` with a receiver declares a computed property. Each read evaluates its receiver once and calls the getter. The receiver is available as `this`. Structure extensions access the receiver in place for the call and follow the same `view` and `mut` access inference as members. A getter has no backing field and adds no storage to the receiver.

```jvav
struct Size { val width: int, val height: int }
val Size.area: int64 = this.width as int64 * this.height
val Size.square: bool get() = this.width == this.height

fun pixels(): int64 = Size(640, 480).area
```

The expression after `=` is shorthand for a getter. A block getter uses `get() { return expression }`. Ordinary fields and member properties take precedence. Extension lookup uses the static receiver type, the file's visible namespaces and the receiver's declaring namespace. Two equally applicable imported getters make a read ambiguous. A property and a method can share a spelling because `item.value` and `item.value()` request different declarations. Assignment to an extension property is rejected.

### Function templates

The [working draft](draft/chapters/templates.tex) defines deduction, specialization and instantiation. A visible type name such as `int` in a declaration pattern matches that type. A fresh name introduces a type parameter. Declare a compile-time value with `val N: int`. Without `val`, the annotation is a constraint on a type parameter. Supply arguments directly, as in `buffer<int, 16>`.

```jvav
fun max<T>(a: T, b: T): T {
    if (a > b) return a
    return b
}

consteval fun factorial<val N: int>(): int = N * factorial<N - 1>()
consteval fun factorial<0>(): int = 1
```

`max(1, 2)` and `max<int>(1, 2)` select the same instance. Keep the opening `<` adjacent to the function name. Supply value arguments explicitly. Each step of `factorial<5>()` requests a new instance until the specialization for zero stops the recursion.

A function template can accept another template. In `make<C<class>, T>`, `C` takes one type argument. The caller supplies a template name, as in `make<vector, int>()`. Ordinary nested applications such as `vector<vector<int>>` use the usual type syntax.

The [template registry](../src/mamba/src/code_analysis/binding/templates.cpp) collects definitions across files, selects the unique most specialized match and publishes the concrete signature before binding the body. A partial specialization such as `scale<T, 0>` still binds `T`. A matching `scale<int, 0>` takes precedence for `int`. Only the selected definition and the selected arm of each `if constexpr` undergo semantic binding.

### Compile-time values

Value arguments, Boolean constraints and `if constexpr` conditions need a value during template selection or binding. The [constant evaluator](../src/mamba/src/code_analysis/binding/evaluation.cpp) runs ordinary `constexpr` and `consteval` calls. For example, after `import std.type_traits`, `is_same<T, U>()` selects the [library template](../src/stdlib/type_traits/type_traits.jvav) or its repeated-parameter specialization. A `requires { expr }` query checks expression validity without evaluating the call.

Each constant evaluation has its own [heap](../src/mamba/src/code_analysis/binding/constant_heap.h). Calls within it can share and update dynamic arrays, class instances and typed storage from `allocator<T>`. A successful evaluation preserves the allocations reachable from its result. Later evaluations can read them through any alias. To build a modified result, allocate a fresh destination and copy the elements. The standard `vector<T>` uses typed slots during evaluation so that growth transfers live values without consulting a native heap.

The interpreter rejects uninitialized reads, invalid releases, dangling results and cycles in persistent allocations. Class handles and pointers into this heap are confined to translation. A runtime expression can use a folded element or size, or an array whose elements all have runtime representations.

Use `val N: auto` to retain the argument's static type or specify a type to convert the constant before matching. Integer, character, Boolean and enum arguments compare by value. Floating-point arguments compare by bit pattern, strings by encoded contents and constant structs by field values in declaration order. Pointer arguments can be `null` or the address of a named object with static storage. A class instance cannot be a value argument.

### Parameter packs

```jvav
fun count<T...>(args: T...): int = args.length
fun forward<T...>(args: T...): int = count<T...>(args...)
fun sum<T...>(args: T...): int = (0 + ... + args)
consteval fun product<val N: int...>(): int = (1 * ... * N)

fun total<T...>(args: T...): int {
    var result = 0
    for (x in args) result += x
    return result
}
```

Put a single pack last in each parameter list. [Expansion](../src/mamba/src/code_analysis/binding/template_expansion.cpp) gives every argument its own parameter and static type. The caller evaluates each argument once. The binder copies the loop body into a fresh scope per element in order. Empty packs omit the body. A return exits the enclosing function. `break` exits the expansion and `continue` advances to the next element. `for constexpr` also supports constant ranges, type packs and reflection sequences such as `typeof(T).fields`. A compile-time transfer skips instantiation only when the transfer is certain to execute.

For `items: view T...`, deduction maps each owning string to the corresponding string view. Other inferred argument types are unchanged. Explicit type arguments still specify their exact types. The normal view lifetime rules apply. The printing functions use this form to access text directly for the duration of a call.

For `items: mut T...`, each element gives write access to its argument. The caller must supply distinct writable locations with the exact types expected after substitution. A loop over the pack or a forwarded expansion can update the original locations.

A bare function template parameter `x: T`, an omitted parameter type and each element of `items: T...` automatically forward their arguments. A wrapper can pass `items...` directly to another function. An argument must be writable only if the instantiated body requires write access, including through another call. Explicit `view`, `mut`, `ref`, `mut ref` and `move` keep their existing meanings. Use `x: value T` or `items: value T...` for ordinary value passing. Concrete types and compound types such as `box<T>` retain their usual behavior.

`is_literal(x)` is a compile-time Boolean. A literal keeps its origin across forwarding calls and pack expansions. An independent local variable or a computed constant has no literal origin. The [standard library scanner](../src/stdlib/io/scan.jvav) uses this distinction to match `"+"` in `scan(val a: int, "+", val b: int)` and read a field into a writable `string` argument.

For a binary operator `op`, `(... op args)` folds left and `(args op ...)` folds right. Use `(initial op ... op args)` or `(args op ... op initial)` to supply an initial value. Empty packs produce the initial value. With no initial value, only `&&` and `||` accept an empty pack, yielding `true` and `false` respectively.

### Struct and class templates

```jvav
struct buffer<T, val N: int> { val data: T[N] }
struct pair<T, U> {
    val first: T
    val second: U
}
struct pair<T, T> {
    val left: T
    val right: T
}

class box<T> { var value: T }
class box<bool> { var flag: bool }

fun shared(): int {
    val a = box<int>(1)
    val b = a
    b.value = 2
    return a.value
}
```

Use `val` for fields initialized once and `var` for replaceable values. A visible `mut var` field also permits writes through read-only paths. Reference fields in structures use `ref` or `mut ref`. An initializer can supply the type of a field. Constructors accept positional, named and default arguments. A primary constructor can declare fields directly, as in `class box<T>(var value: T)`. A constructor in the body has the type's name. Initialization and destruction follow [the draft](draft/chapters/storage.tex).

Supply record arguments explicitly. The selected definition determines the fields and their order. For example, `pair<int, int>(1, 2)` has fields `left` and `right`. A value binding takes an independent value. `ref route = a` aliases the storage of `a`. Initialize a fixed array field with a literal of the declared length, as in `buffer<int, 3>({1, 2, 3})`.

Each successful class construction creates a new object. Assignment and argument passing share its identity. In `shared`, both bindings refer to the same object, so the result is 2. `val` prevents replacing the stored reference. An ordinary parameter grants read-only access and `view` also prevents the view from escaping. A class can derive from one class and a structure from one structure. Both can implement interfaces. Methods use static dispatch by default. Declare `virtual` for dynamic dispatch, `override` for an implementation and `final` to prevent extension. Runtime interfaces use ordinary `interface` declarations. Structural requirements use `concept interface`.

Type annotations currently accept a narrower set of value arguments than constructor calls. Use a bound value parameter, decimal number, Boolean, enumerator, UTF-8 string literal or null pointer in an annotation. General constant expressions belong in a call.

Mamba limits distinct instances to 256 per primary template and 4096 per compilation. Record resolution has a nesting limit of 128. Pack expansion allows 512 levels of syntax nesting and 65,536 generated nodes per instance.

## 9. Semantic binding

The nodes of each top-level member occupy a contiguous range in the syntax tree, with children preceding their parents. [Semantic binding](../src/mamba/src/code_analysis/binding/semantics.cpp) processes expressions in that order, then uses the initializer's result to infer the variable's type or check an explicit type. A symbol holds `std::nullopt` while type inference is pending. If the type cannot be determined, `type_symbol::error` prevents cascading diagnostics in enclosing operations.

Once name binding finishes, semantic binding starts immediately for members that have no dependencies on unresolved calls. The binder defers members with unresolved calls in source order, along with any members that reference variables in them whose types are still pending. When the last pending call in the file finds its signature, the binder processes the deferred members before binding the new function's body. If cross-file calls remain, it processes the outstanding members file by file after collecting all function signatures.

The result of `files[i].expression_for(node)` is the node's [expression information](../src/mamba/include/code_analysis/binding/expressions.h). The fields `type`, `category` and `constant` describe the original expression. The accessors `converted_type()` and `converted_constant()` give the type and value used by the parent. In `val x: double = 1 + 2`, for example, the addition produces the `int` constant 3. Conversion to `double` takes place when initializing `x`. Variables, parameters, string literals and assignment expressions are lvalues. Parentheses preserve the enclosed expression's value category. Assignment also requires a writable target.

[Operator binding](../src/mamba/src/code_analysis/binding/operators.cpp) records operand and result types. Mamba and the language server use the [LLVM integer type range](llvm.md#integer-widths) for type checking and constant evaluation. A target may have additional restrictions on run-time values. See §§5–6 of the [working draft](draft/J0001R1.pdf) for conversions and constant evaluation. Each evaluation allows 100,000 steps, a nesting depth of 256, 4 MiB of string concatenation and 16 MiB of cumulative interpreter storage for dynamic allocation headers and slots. Specialization is limited to 256 instances per function and 4,096 per compilation. Branch and loop conditions require `bool`. This stage checks the value of each `return`. Control-flow analysis determines whether all paths return.

[Constant folding](../src/mamba/src/code_analysis/binding/constant_folding.cpp) propagates known values of read-only variables. It can fold `false && f()` but must preserve the call on the left of `f() && false`. Integer overflow wraps at the result width. Division or remainder by zero and nonfinite floating-point results leave the original operation in place. String constants have storage independent of the source. Expressions referencing the same constant share its contents. Each file's size in bytes sets a cumulative budget for concatenation results. The compiler defers concatenations that exceed the remaining budget until runtime.

## 10. Statement lowering and control-flow graphs

As soon as semantic binding finishes for a function, the current worker [builds its control-flow graph](../src/mamba/src/code_analysis/flow/lowering.cpp). For functions with no dependencies on other files, this can finish before the parser reads the next member. Functions waiting for cross-file signatures get their graphs when binding completes. Once all pending members in a file have been bound, its top-level statements form a separate graph in source order.

Use `files[i].flow_for(declaration)` to get a function's [control-flow graph](../src/mamba/include/code_analysis/control_flow.h). Pass the syntax tree's root node to get the graph for top-level statements. A file containing only function declarations returns a null pointer for that query. Block IDs are local to the graph. Operations within a block reference variable declarations or expressions in execution order. The block's terminator determines what happens next.

| Statement | First entry | End of body or `continue` | `break` |
| --- | --- | --- | --- |
| `while` | Test the condition | Test the condition | Exit the loop |
| `do while` | Execute the body | Test the condition | Exit the loop |
| `for` | Run the initializer, then test the condition | Run the update, then test the condition | Exit the loop |

Branches implement short-circuit evaluation of `&&` and `||` in conditions. For example, `if f() || true` still calls `f()` first, and both paths eventually enter the true branch. Other value expressions retain their binding results so the backend can generate evaluation instructions.

Traversing successor edges from `entry` determines the `reachable` flag of each block. The graph retains unreachable blocks and their predecessors to help locate the corresponding source statements. A group of connected blocks remains unreachable if no path leads to it from the entry. The command-line compiler and language server report unreachable code as a warning. Warnings alone leave the command-line exit status successful.

Integer flow analysis can rule out additional paths. Once the incoming ranges have stabilized, the compiler warns about conditions it can prove always true or always false and points to the first unreachable statement. For example, inside `if (fee == 0)`, the test `fee > 9900` always fails. Hover in the unreachable arm can still show the value known at the test. Statements in that arm contribute no facts to later code.

An explicit `return` ends the current path. Only paths that reach the end of the function naturally enter `fallthrough`. For a non-`void` function, any such path produces an error at the function name. An unconditional loop without a reachable `break` produces no missing-return diagnostic. Semantic binding reports type errors in individual `return` statements.

## 11. Purity checking

Declaring a function with `pure fun` requires the compiler to check its body. A `pure` function can call an unannotated function if its implementation passes the same checks. The analysis requires no proof of termination and gives no guarantee that arithmetic will succeed.

- Parameters and locals belong to the current invocation. Parameters and local `var` bindings can be reassigned. Local `val` bindings remain read-only.
- Reading or writing a top-level `var` violates purity. A function can read a top-level `val` when its value folds to a constant at the point of use. The caller must pass any value needed from runtime state explicitly.
- An `extern` declaration supplies a calling convention but gives no evidence of purity. A reachable external call prevents the compiler from proving purity.

Once a function's control-flow graph is ready, [purity analysis](../src/mamba/src/code_analysis/binding/purity.cpp) records reachable global accesses and calls. Folded values use their constants directly, so `false && probe()` skips the right operand while `probe() && false` still requires the call to be checked. Name and type checking still cover unreachable code.

After all cross-file calls have been resolved, the analysis starts at global accesses and external calls and propagates their effects back to callers. Each function records only the first cause discovered. Mutually recursive functions can pass if no path leads to one of these operations. When a `pure` function violates its declaration, the diagnostic identifies the operation or call in that function and gives a call chain leading to the cause.

## 11.1 Inferred exceptions

The [exception analysis](../src/mamba/src/code_analysis/binding/exceptions.cpp) runs after name and type binding. It starts each function with an empty set and revisits callers whenever the callee gains an exception. Each incremental revision starts over so removing a throw also updates callers whose source text has stayed the same. Read `function_symbol::exceptions` for the resulting set and `is_noexcept()` for the empty-set check. Use `function_body(file).flow_for(declaration)` to see the graph with unreachable handler edges removed.

`throw` raises a payload-free enumeration value or rethrows an `exception` value. Ordinary calls propagate exceptions automatically. The compiler computes the escaping values across recursive calls and removes those covered by handlers. An empty set implies `noexcept` even without a modifier. Writing `noexcept` checks this property at compile time. The boolean query `noexcept(expression)` checks the operand without running it.

```jvav
enum input_error { negative }

fun check(n: int): int {
    if (n < 0) throw input_error.negative
    return n
}

fun bounded(n: int): int {
    return try { check(n) } catch (input_error.negative) { 0 }
}
```

`bounded` is inferred to be `noexcept`. A handler may also bind all values of one type with `catch (e: input_error)` or handle all remaining exceptions with `catch`. A final `catch (e)` is short for `catch (e: exception)`. It binds the remaining exception as a read-only value. Rethrowing it preserves the original type and member. A value-producing block yields its final expression. An earlier `return`, `throw`, `break` or `continue` transfers control and contributes no value.

`try? check(n)` yields an `int?`. Use `?:` for a lazy default or `try!` to make failure a trap.

When the operand returns `void`, `try?` evaluates it once and continues after either success or a catchable exception. The expression has type `void`, so it cannot supply a value or take a `?:` fallback. For example, `try? await task` waits for an `awaitable<void>` and ignores any exception from that await. A later `await task` still observes the original outcome. Plain `try await task` propagates the exception.

The LLVM, JVM and CIL backends support exception propagation. The experimental machine backend cannot lower live exception paths.

For a [suspending function](draft/chapters/profile.tex), the call still contributes argument exceptions. When the producer of an awaitable is unknown, the checker combines exceptions from async functions returning the same handle type. It also combines matching producers for coroutine `resume` and `result`, and for generator iterator `has_next` and `next`.

## 11.2 Function contracts and named scalars

The checker follows reachable calls through unannotated helpers and recursive groups for each of `pure`, `isolated` and `noalloc`. A failure of one property does not imply a failure of the others. An isolated function can write through a `mut` parameter. Raw memory operations, synchronization and access to runtime globals prevent that guarantee. Neither `isolated` nor `noalloc` accepts unverified foreign calls or target instructions.

The allocation check is conservative across targets. It accounts for dynamic arrays, copying a dynamic string view to an owning string, runtime string concatenation, optional results from `try?` and calls that may require a managed exception status array. Fixed inline arrays, static string literals and string slices are allowed. The guarantee excludes work the host performs independently, such as JIT compilation.

A `noreturn` function has a `void` result and no reachable normal exit. Exception handlers still receive thrown values. Ignoring the result of a `nodiscard` or explicitly `pure` function in an expression statement or loop update produces a warning by default. Write `discard` to acknowledge an unused result. Applying `nodiscard` to a `void` function remains an error.

```jvav
using octet = byte
distinct channel_id = uint64
using percentage = int[0..100]

pure noalloc fun complement(value: percentage): percentage
    ensures result >= 0 && result <= 100
{
    return 100 - value
}

fun adjust(value: int): int {
    if (value < 0 || value > 100) return 0
    return complement(value)
}
```

The [range analysis](../src/mamba/src/code_analysis/binding/memory.cpp) uses the two failed comparisons in `adjust` to establish the precondition for conversion to `percentage`. The same analysis checks `requires` at calls and `ensures` at normal exits. In a postcondition, a parameter denotes its entry value even if the function reassigns it. A returned range or a proven bound on `result` can inform later checks in the caller.

Use comparisons between integer parameters, decimal literals and, in postconditions, `result`. Combine comparisons with `&&`. The checker tracks integer intervals up to 64 bits and direct comparisons. Integer arithmetic follows the width and signedness of the operation. When wraparound splits a range, the checker can fall back to the full type range. It can reject a true condition when the available facts are insufficient. There is no automatic runtime fallback.

An `unsafe fun` can specify `unsafe requires` alongside ordinary `requires`. Only the former allows the caller to take responsibility for an unproven condition in an `unsafe` block. A known contradiction remains an error. The compiler can infer safety requirements from bounded pointer accesses, simple integer assumptions and calls that forward parameters. An opaque unsafe function without a complete safety contract still requires an explicit block. See `[effect.safety]` and `[storage.safety]` in the [draft](draft/J0001R1.pdf).

A `private fun` is visible in its defining file. Public and private functions acquire ordinary preconditions only through explicit `requires` clauses. A hover suggestion leaves the signature and the caller's obligations unchanged. Explicit callee preconditions, range conversions, memory bounds and safety requirements still need proof.

```jvav
private fun quotient(a: int, b: int): int = a / b

fun divide(a: int, b: int): int requires b != 0 = a / b

fun ratio_or_zero(a: int, b: int): int requires true {
    if (b == 0) return 0
    return divide(a, b)
}
```

Hovering over `quotient` or its divisor can suggest `requires b != 0`. Only `divide` declares that requirement. The early return in `ratio_or_zero` proves it at the call. A guard such as `requires !enabled || b != 0` applies to the comparison immediately after `||`.

Integer division and remainder with a known zero divisor are errors even without a contract. An ordinary function with no precondition may use a divisor whose value is unknown at compile time. Writing `requires true` explicitly admits every value of the parameter types and requires proof that the divisor cannot be zero on any path that reaches the operation.

### Inferred postconditions

The compiler keeps facts shared by all reachable normal returns. A comparison that is already decided by the current ranges can eliminate a branch. A successful Boolean predicate can narrow several arguments when they are stable names. For example, a digit predicate can narrow its argument to the digit range.

| Expression or return paths | Information available to callers |
| --- | --- |
| `x & 0xff` | The result lies between 0 and 255 inclusive. |
| `x % 10` for signed `int` | The result lies between −9 and 9 inclusive. A nonnegative input narrows the lower bound to 0. |
| `x / 100` for signed `int` | Division truncates toward zero, giving bounds of −21474836 and 21474836. |
| `x * 2 + 1` | Callers can substitute the argument into the expression at the original arithmetic width. For `x` between 0 and 100 the result lies between 1 and 201. |
| `return a` or `return b` | The result equals one of the two entry values. If both are nonzero, so is the result. |
| Text concatenation and slicing | `.size()` counts code units. A slice is at most as long as the input. |
| Array literals and returned arrays | `.length` counts elements. A guard on the input length can establish that the result is no longer than that input. |

When arguments narrow the declared domain, the checker can revisit one level of callees with those ranges. For example, `format_int(value, base)` can return empty text for an invalid base. The decimal wrapper passes 10, so that fallback is unreachable. A specialized range applies only to that call. General summaries propagate through further calls.

The language server reads these facts from the bound function symbol. Hover and completion details combine declared and inferred modifiers and contracts in the function signature. Each postcondition starts on a new line, with numeric bounds grouped by `&&`. For widened magnitudes such as `std.math.abs(value: int): int64`, the signature shows `ensures result >= 0`. The compiler retains the inferred upper bound of 2147483648 for callers. Explicit bounds always appear in the signature. The display can describe relationships such as `result == a || result == b` beyond the comparisons currently accepted in handwritten contracts. Outstanding requirements appear separately as `// missing` comments and do not change the public signature. An inferred effect does not impose a `nodiscard` requirement.

### Aliases and named scalars

`using octet = byte` gives `byte` another name. Values pass between `octet` and `byte` in both directions without conversion. An alias may refer to a built-in type, a named type or another alias, including a qualified name from a different namespace. Alias chains must resolve to a type without cycling. Aliasing a distinct type preserves its identity. Aliasing a range preserves its bounds.

A distinct value has the size, alignment and representation of its underlying type. `channel_id(7)` constructs an ID and `id as uint64` extracts the number. Fields, arrays, optionals, references, pointers and function signatures retain the ID's type. In particular, `&id` points to a `channel_id` slot. Passing it to a function expecting `uint64*` would let that function bypass the explicit constructor and is rejected.

Range constraints still apply to by-value scalar bindings and function results. A range cannot be bound to a reference, addressed or used directly in a foreign declaration.

Both declarations accept template parameters. A `distinct` specialization includes the arguments in its identity even when they do not change its storage. A `using` specialization resolves to its target in the scope that declared the alias.

```jvav
distinct port<T> = uint16
using io_port<T> = port<T>
using buffer<T, val N: int> = T[N]

fun width(p: port<uint8>): int = 8
fun width(p: port<uint32>): int = 32
fun raw<T>(p: port<T>): uint16 = p as uint16
fun port<T>.number<T>(): uint16 = this as uint16
struct uart(var data: io_port<uint8>)
```

`io_port<uint8>(0x3f8)` selects the 8-bit overload of `width`. Passing the same value to `raw` deduces `T` as `uint8`. The extension `uart(io_port<uint8>(0x3f8)).data.number()` deduces the same argument from the receiver. Both port types store one `uint16`. An object of type `buffer<uint8, 4>` has the same type as `uint8[4]`.

## 12. Evaluating performance

Use the single-threaded scalar path of the same implementation as the baseline. Keep diagnostics, numeric conversion and line indexing identical. Consider many small files, a single large file and very long lines separately. Measure source bytes per second, latency to the first token available for parsing, parser wait time and peak memory for in-flight results. Chunk size, scheduling window, the threshold for short strings and SIMD width all remain parameters to measure.
