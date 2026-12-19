# Mamba lexer design

The lexer lets work on different files, different regions of a file and downstream parsing overlap as early as possible. Its basic operation takes a read-only range of source bytes and produces ordered tokens, line starts and diagnostics. For a given input, the result must be independent of task order, chunk boundaries and SIMD width.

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
| Source chunk | At file boundaries or just after a complete line break | Run in parallel with separate output for each chunk |
| SIMD vector | A fixed number of consecutive bytes | Search bytes in parallel within a chunk, even across token boundaries |
| Token | Defined by the lexical rules | Smallest unit of parser input |

The scheduler queues work at chunk granularity. Individual tokens and SIMD vectors never enter the task queue.

## 2. Lexer core

The file manager owns immutable source snapshots. As in the earlier implementation, the storage unit is a byte. Positions are zero-based byte offsets from the start of the file. Ranges include the start and exclude the end. Chunks borrow the source, and the scheduler keeps the snapshot alive while tasks run.

```cpp
struct source_chunk {
    std::size_t file_offset;
    std::string_view bytes;
};

[[nodiscard]] lexed_chunk lex(source_chunk source);
```

The `lex` operation is independent of threading, file I/O, syntax trees, parsing and result publication. It writes only to its own output. The scheduler tracks the file and sequence number of each chunk. The parser skips whitespace, and the original spelling remains available in the source.

Each scanner takes the **remaining unconsumed bytes** as input. Only the outer loop advances the cursor within a chunk. Scanners leave the caller's position unchanged.

| Operation | Result |
| --- | --- |
| `scan_whitespace` | Length of the whitespace prefix and positions of line breaks within it |
| `scan_identifier` | Identifier length, after which `classify_keyword` receives the full spelling |
| `scan_integer` | Length and either the integer value or a numeric diagnostic |
| `scan_string` | Length, presence of escapes and whether the string closed |
| `scan_punctuation` | Kind and length of the longest valid operator or punctuation mark |

The first byte selects the scanner. On success, the loop commits the entire token at once. An invalid byte produces one `bad_token` and one diagnostic, then advances the cursor by one byte. Every iteration consumes at least one byte. At the end of a chunk, the lexer returns without synthesizing an EOF token. It needs no shared `position`, `start`, `kind` or `value` fields and no lexer state enum that changes with each character.

## 3. Safe chunk boundaries

Under the current lexical rules, identifiers, integers, operators and strings cannot cross a physical line break. There are no multiline comments. Whitespace can span lines, but the parser consumes no whitespace tokens. Even recovery from an unterminated string stops before the line break. Scanning can therefore start independently after a complete line break.

1. Schedule different files first. For a file that needs splitting, let `B` be the target chunk size. Starting at `k = 1`, look for the first line break in each nonoverlapping window `[kB, (k+1)B)`, clipping the last window at the end of the file.
2. Use the last byte of an LF, a standalone CR or a CRLF pair to assign the break to a window. A CR permits one byte of lookahead within the file. If CRLF straddles two windows, the window containing LF owns the break.
3. Each window with a match contributes one split point just after the break. Skip windows with no match. Keep each file boundary once. A trailing line break creates no extra empty chunk. An empty file finishes immediately.
4. Emit ranges incrementally in window order. The first chunk can start as soon as its end is known. Limit how many split points the scheduler finds in advance to avoid scanning the whole file up front or repeatedly searching the same long line.

A file containing one very long line may yield only one chunk. SIMD still applies within it. The first implementation accepts this limit on parallelism. If future lexical rules allow multiline constructs, the safety of these boundaries will need to be established again.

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

The scanner consumes each mask where it is produced. Short tokens can take the scalar path directly. Punctuation occupies at most two bytes. The current byte and one bounded lookahead suffice for the longest match. For example, `===` yields `==` followed by `=`. This avoids consuming overlapping candidates twice or recognizing operators inside strings as separate tokens.

### Strings and backslashes

The lexer follows the escape rules in the Jvav 24 draft. A backslash copies the next character literally into the string value and contributes no character of its own. A physical line break always stops the scan. Line continuation and escaping a quote by doubling it are unsupported.

| Source | Result |
| --- | --- |
| `"a\"b"` | One string with the value `a"b` |
| `"a\\"` | One string with the value `a\` |
| `"a\n"` | One string with the value `an`. The draft defines no C-style newline escape. |
| `"a""b"` | Two adjacent string tokens |

Starting after the opening quote, search for the next special byte. At a backslash, check whether another byte follows before a line break. If so, skip both bytes and resume the search. The first unskipped double quote closes the string. An odd run of backslashes before a quote therefore escapes it, while an even run lets it close the string. If a backslash occupies the last byte of a vector, check the next byte within the chunk and reload the vector from the first unconsumed position. Tasks need no shared escape state.

A CR, LF, end of file or lone trailing backslash before the closing quote produces one unterminated string diagnostic. The error token covers every byte from the opening quote up to the line break or end of file, including any trailing backslash. The whitespace scanner consumes the line break. A zero-length diagnostic at the end of the file is valid, but the scanner must never read a byte at that position.

An unescaped string borrows the source range between the quotes. When constructing a literal with escapes, the parser decodes it once and the syntax tree owns the result. Scanning and decoding follow the same escape rules.

### Other lexical conventions

- Identifiers match `[A-Za-z_][A-Za-z_0-9]*`. Keyword matching is exact and case-sensitive and runs after the full spelling has been consumed. The keyword set adds `extern` to the 16 spellings from the earlier `SyntaxFacts::GetKeywordKind`. The word `to` remains an identifier.
- The lexer retains decimal, leading-zero octal, `0b` or `0B` binary and `0x` or `0X` hexadecimal notation. A single `0` is valid. An explicit prefix must start with zero and be followed by at least one valid digit. The lexer diagnoses missing digits, digits invalid for the base and values outside the range of `uint64_t`. An invalid value must remain distinguishable from a valid zero.
- As before, octal scanning starts only when an octal digit immediately follows `0`. The literal `08` still takes the decimal path. After a digit invalid for the selected base, recovery consumes the remaining consecutive decimal digits so that `0b102` cannot split into two valid integers.
- The lexer recognizes the same operators and punctuation as the previous lexer. File length determines EOF. An embedded NUL leaves the rest of the file available for scanning. Unrecognized bytes outside strings follow the invalid-byte recovery rule.

## 5. Output and lifetime

Each `lexed_chunk` is writable only during construction. The initial implementation stores data in columns so parser lookahead needs to read only the kind column.

| Column | Representation |
| --- | --- |
| `kinds` | One 8-bit lexical kind per token, separate from AST node kinds |
| `starts`, `lengths` | Byte offsets relative to the chunk and byte lengths, usually 32 bits each |
| `integer_values` | Valid 64-bit integer values in source order |
| `line_starts` | Byte offsets after line breaks, relative to the start of the chunk |
| `diagnostics` | Diagnostic codes and source ranges in order of occurrence |

The three main columns use 9 bytes per ordinary token, excluding spare capacity, integer values and other side tables. The file offset of the chunk uses `std::size_t`. If a chunk exceeds the 32-bit range, its entire offset and length columns use a wider representation. The lexer makes this choice once on entry to the chunk. It must never truncate a long token.

Strings with escapes have a distinct internal kind. The parser sees one string kind for both forms. Invalid integers have their own error kind and take no space in the integer value column. Consuming a valid integer also advances the cursor's integer index. Error recovery uses the same operation to skip tokens. Lookahead leaves all indices unchanged.

The parser copies the kinds, file-relative ranges and literal values it needs into the syntax tree. The AST holds no pointers into temporary columns. The file takes ownership of the line index and diagnostics. Once all readers have passed a chunk, its token buffers can be recycled. The file manager can unmap a file only after all objects borrowing the source have been released.

## 6. Ordered publication and backpressure

Chunks within a file receive sequence numbers in source order. The scheduler assigns each in-flight chunk an exclusive result slot. The producer fills the entire chunk and publishes it once. The consumer can read its columns only after acquiring the published read-only result. The queue handoff provides synchronization, keeping locks out of the per-token path.

Suppose chunks finish in the order `2 → 0 → 1`. Chunk 2 stays in its slot. The parser can start when chunk 0 is published. If lookahead reaches the end of chunk 0 before chunk 1 is ready, only parsing for that file pauses. Once chunk 1 is published, the parser can consume chunks 1 and 2 in succession.

- The cursor distinguishes an available token, a wait for a specific chunk, end of file, and failure or cancellation. Across chunks, `peek(1)` can skip any number of whitespace-only chunks. Once no chunks remain, the cursor exposes a single zero-length EOF token at the file size. Repeated lookahead returns the same EOF.
- Suspending a consumer and subscribing to its result must be synchronized with publication to avoid lost wakeups. Workers can run other tasks while waiting. If a chunk fails, wake all dependent consumers, propagate the failure and reclaim later results. Lexical diagnostics are recoverable and do not require a worker to terminate the process.
- Limit the number of chunks scheduled ahead per file and the bytes of in-flight buffers per compilation. Each file requests its budget in source order. The scheduler dispatches a task only after granting its reservation. The estimate accounts for chunk size, the maximum capacity of each column and allocation growth. Storage is allocated on demand. Dispatched tasks can finish independently, and later chunks cannot take the capacity needed by the first chunk.
- For lookahead across a boundary, copy the current token and its value into the cursor. Release the old chunk before waiting for the next one. Transfer line information from whitespace-only chunks and release them immediately. The parser can make progress even when the window holds only one chunk.
- If one chunk's reservation exceeds the entire budget, stop admitting new chunks and wait for outstanding results to be released. Run the oversized chunk alone. Report a resource error if allocation fails. The budget covers only in-flight results for ordinary chunks. Source storage, the AST, persistent line indices and diagnostics are accounted for separately.
- Collect diagnostics within each chunk and deliver them in order of input file, source offset and emission order at the same offset. Parallel tasks never print diagnostics directly.

## 7. Integration

The [lexer core](../src/mamba/include/code_analysis/lexer/lexer.h) provides the synchronous operation `lex(source_chunk)`. The [pipeline](../src/mamba/include/code_analysis/lexer/pipeline.h) exposes `lex_sources(sources, consume, options)`. It borrows read-only file views and returns line indices and diagnostics in input order. Callers must keep the underlying source storage alive and unchanged until the function returns.

Calls to `consume(file_index, cursor)` for one file run sequentially but may move between workers. Callbacks for different files can overlap. The parser keeps its context per file and must never retain a cursor reference. Check `cursor.peek()` first and use `cursor.peek(1)` when lookahead is necessary. Return when input is missing. The scheduler calls the consumer again when the next chunk is ready. A callback may leave at most one token pending for lookahead and must consume through EOF on the final chunk. If the callback violates this contract or throws, the scheduler stops dispatching tasks, waits for the workers to exit and propagates the exception to the caller.

The command-line driver maps each input file through fast_io and passes read-only views of the mappings to [`analyze_sources`](../src/mamba/include/code_analysis/compilation.h). Empty files need no mapping. Read failures and lexical, syntax or binding errors produce a nonzero exit status. The driver merges diagnostics by input file and source position, with one-based line numbers and byte columns. A [language pack](diagnostics.md) determines the diagnostic language. By default, the driver runs only front-end analysis. See the [LLVM backend](llvm.md) for IR and object file options. Call [`parse_sources`](../src/mamba/include/code_analysis/parser/parser.h) directly if you need only syntax trees.

Each file has a [recursive descent parser](../src/mamba/src/code_analysis/parser/parser.cpp). When a chunk runs out, the grammar rule waiting for the next token suspends. The callback returns and releases the current chunk. Parsing resumes at the same point when the next chunk arrives. A whitespace-only chunk cannot end an expression. Only the end of the file produces EOF. Files can be parsed concurrently, while grammar rules within one file run in source order.

A [`syntax_tree`](../src/mamba/include/code_analysis/parser/syntax_tree.h) connects parent and child nodes using file-local node indices. Identifiers and unescaped strings store byte ranges into the original file. Escaped strings store the decoded result. Callers that need to recover the original spelling should retain the same source snapshot. On a syntax error, missing tokens have zero-length ranges and missing or invalid expressions retain error nodes.

The grammar follows the earlier Mamba implementation. A `for` header takes the form `for (initializer : condition : update)`. Assignment associates to the right and other binary operators associate to the left. The operand of `return` must start on the same line as the keyword. The parser checks the original bytes between the keyword and the next token, including when a line break falls on a chunk boundary.

By default, chunks target 64 KiB, each file can have up to 8 chunks in flight and the global budget for estimated in-flight column storage is 256 MiB. A chunk exceeding the budget runs alone. With GCC or Clang, the SSE2 and little-endian AArch64 NEON paths process 16 bytes at a time. Other targets and tails shorter than a vector use the scalar path.

## 8. Declarations and name lookup

After parsing a top-level member, the parser invokes [declaration binding](../src/mamba/src/code_analysis/binding/declarations.cpp) on the same worker. The callback borrows existing nodes only for the duration of the call and retains node indices between calls. Each file maintains its own scopes, symbols and unresolved calls. Other files can continue lexing and parsing.

The binder registers a function's name, registers its parameters in source order and then looks up names in its body. Recursive calls can therefore see the complete signature. The binder groups forward calls within the file by function name and resolves them when the signature becomes available. After parsing all files, the compilation context collects functions in input order and resolves outstanding calls. Functions with the same name currently produce a duplicate declaration diagnostic. Overload resolution is still unsupported.

Top-level [`extern` declarations](llvm.md#external-functions) follow the same name lookup and call checks as ordinary functions. Each function in a declaration block is a separate top-level member. Its signature becomes available as soon as the parser reads the parameters and return type. Use `context.function_syntax(id).external()` to read the ABI from the declaration. External functions have no body, so `flow_for` returns a null pointer for them.

Top-level variables are local to their file. The binder processes the initializer before introducing the new variable. Lookup proceeds outward from the current scope. Redeclaring a visible outer variable in a nested block produces a diagnostic. A variable declared in a `for` initializer is visible in the condition, update and loop body. Its scope ends with the loop.

The [`compilation_context`](../src/mamba/include/code_analysis/compilation.h) owns each file's syntax tree, symbols and diagnostics. Use `files[i].symbol_for(node)` to get a `symbol_id` from a declaration or reference in the current file, then read the target symbol with `context[id]`. For cross-file references, the ID identifies the target file. The `loop_targets` map associates each valid `break` or `continue` node index with the node ID of its innermost enclosing loop.

## 9. Semantic binding

The nodes of each top-level member occupy a contiguous range in the syntax tree, with children preceding their parents. [Semantic binding](../src/mamba/src/code_analysis/binding/semantics.cpp) processes expressions in that order, then uses the initializer's result to infer the variable's type or check an explicit type. A symbol holds `std::nullopt` while type inference is pending. If the type cannot be determined, `type_symbol::error` prevents cascading diagnostics in enclosing operations.

Once name binding finishes, semantic binding starts immediately for members that have no dependencies on unresolved calls. The binder defers members with unresolved calls in source order, along with any members that reference variables in them whose types are still pending. When the last pending call in the file finds its signature, the binder processes the deferred members before binding the new function's body. If cross-file calls remain, it processes the outstanding members file by file after collecting all function signatures.

The result of `files[i].expression_for(node)` is the node's [expression information](../src/mamba/include/code_analysis/binding/expressions.h). The fields `type`, `category` and `constant` describe the original expression. The accessors `converted_type()` and `converted_constant()` give the type and value used by the parent. In `let x: double = 1 + 2`, for example, the addition produces the `int` constant 3. Conversion to `double` takes place when initializing `x`. Variables, parameters, string literals and assignment expressions are lvalues. Parentheses preserve the enclosed expression's value category. Assignment also requires a writable target.

[Operator binding](../src/mamba/src/code_analysis/binding/operators.cpp) records operand and result types. The implementation retains the earlier signed 32-bit `int`. Implicit conversions currently allow only identity conversions and promotion from `int` to `double`. Initialization, assignment, arguments and return values share these rules. Branch and loop conditions require `bool`. This stage checks the value of each `return`. Control-flow analysis determines whether all paths return.

[Constant folding](../src/mamba/src/code_analysis/binding/constant_folding.cpp) propagates known values of read-only variables. It can fold `false && f()` but must preserve the call on the left of `f() && false`. Integer overflow, division by zero and nonfinite floating-point results leave the original operation in place. String constants have storage independent of the source. Expressions referencing the same constant share its contents. Each file's size in bytes sets a cumulative budget for concatenation results. The compiler defers concatenations that exceed the remaining budget until runtime.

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

An explicit `return` ends the current path. Only paths that reach the end of the function naturally enter `fallthrough`. For a non-`void` function, any such path produces an error at the function name. An unconditional loop without a reachable `break` produces no missing-return diagnostic. Semantic binding reports type errors in individual `return` statements.

## 11. Purity checking

Declaring a function with `pure fun` requires the compiler to check its body. A `pure` function can call an unannotated function if its implementation passes the same checks. The analysis requires no proof of termination and gives no guarantee that arithmetic will succeed.

- Parameters and locals belong to the current invocation. Parameters and local `var` bindings can be reassigned. Local `let` bindings remain read-only.
- Reading or writing a top-level `var` violates purity. A function can read a top-level `let` when its value folds to a constant at the point of use. The caller must pass any value needed from runtime state explicitly.
- An `extern` declaration supplies a calling convention but gives no evidence of purity. A reachable external call prevents the compiler from proving purity.

Once a function's control-flow graph is ready, [purity analysis](../src/mamba/src/code_analysis/binding/purity.cpp) records reachable global accesses and calls. Folded values use their constants directly, so `false && probe()` skips the right operand while `probe() && false` still requires the call to be checked. Name and type checking still cover unreachable code.

After all cross-file calls have been resolved, the analysis starts at global accesses and external calls and propagates their effects back to callers. Each function records only the first cause discovered. Mutually recursive functions can pass if no path leads to one of these operations. When a `pure` function violates its declaration, the diagnostic identifies the operation or call in that function and gives a call chain leading to the cause.

## 12. Evaluating performance

Use the single-threaded scalar path of the same implementation as the baseline. Keep diagnostics, numeric conversion and line indexing identical. Consider many small files, a single large file and very long lines separately. Measure source bytes per second, latency to the first token available for parsing, parser wait time and peak memory for in-flight results. Chunk size, scheduling window, the threshold for short strings and SIMD width all remain parameters to measure.
