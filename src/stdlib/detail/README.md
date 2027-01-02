# Embedded library contracts

[optimization.jvav](optimization.jvav) declares the annotations that connect
library code to Mamba. The C++ binder reads contracts from matching embedded
sources that import `std.detail.optimization`. The self-hosted compiler uses
the selected standard-library tree as its provider. Defining the same names
and signatures in application sources does not confer these privileges.

Put each contract on the declaration that defines the operation. A declaration may provide contracts of different kinds, one per kind. Use a single
positional string literal. Template instances inherit the contract from their
source declaration. Keep the annotation with its implementation when moving
or renaming a method.

| Contract | What the implementation promises |
| --- | --- |
| `library_type` | Supplies a type used by language operations. The binder checks the representation of contiguous views. Slicing and iterator construction use ordinary methods and extensions. |
| `storage_model`, `storage_operation` | Describe allocator primitives, borrow invalidation, constant heap cleanup, size and capacity costs, and build or atomic storage. These annotations do not authorize replacing a collection loop or assuming a field layout. |
| `memory_operation` | Describes byte ranges, overlap, alignment, relocation of live slots or permitted atomic memory orders. |
| `handle_policy` | Describes ownership and lifetime. For cached reads, `payload_identity` and `payload_bytes` must describe the same immutable handle passed to the `cache_read` operation. |
| `resource_probe`, `resource_use`, `resource_close_on_zero` | Test, require or revoke a capability. A zero status confirms revocation. [resource_states.inc](resource_states.inc) lists prerequisites, diagnostic codes and any available guard method. |
| `shell_output` | The call already produces output. The shell suppresses its return value. The unique `display` overload group prints the result of other expressions. |
| `native_instruction` | Names a precompiled expansion of a direct external call. The first parameter is the address of the original host function. |
| `wasm_instruction` | Two hexadecimal digits encode one scalar floating-point instruction with no immediate operands. Both backends check the complete stack signature before omitting a host import. |
| `frame_type` | Instances of this class template use the indicated runtime frame representation. The type argument identifies the result or yielded element. |
| `frame_operation`, `frame_entry` | The operation specifies argument passing, effects and result ownership. The entry names the runtime function. Configuration checks that the entry exists. |
| `build_operation` | Identifies product declarations, dependencies, editable settings and metadata. The `context` factory accepts target flags. A `descriptor` encodes a completed product using the executable build script's length-prefixed format. |
| `managed_storage` | Identifies the allocation result and out-parameter convention for linear memory. |
| `test_marker` | Gives a testing annotation its discovery role. Only bundled declarations can supply a marker. |
| `bootstrap_layout`, `bootstrap_operation` | Describe the Darwin word representation and the runtime call adapter. On a type the operation supplies its constructor adapter. An operand specifies an entry point, immediate or byte offset. Every forwarded call must name its entry explicitly. |
| `bootstrap_status` | Identifies the runtime status domain for a bundled error enum. |
| `status_domain` | Selects a [platform status encoding](status_abi.h) for the declared error enum. Other enums and unmatched tags retain the full payload. |
| `entry_hook` | Supplies argument capture, cleanup or the test runner's selector. |
| `heap_operation` | Identifies an entry to the bundled heap that must be serialized when the program permits concurrent access. |
| `native_policy` | Specifies inlining and cold paths. A type with `concurrent_entry` requires a synchronized heap even without a visible worker launch. A `readonly_query` wrapper promises that its sole external query reads state without writing it, returns and cannot unwind. |
| `native_variant` | The separate native implementation preserves the original function's ABI, result and observable effects. |
| `native_kernel` | Identifies an accelerated operation and its portable fallback. A template instance inherits the operation and supplies its bound arguments. The `public_length` family also marks audited public-length operations in a primitive module. |
| `native_features` | Enables the listed LLVM target features for one complete instruction body. Its caller must check CPU support before entering it. |
| `shader_operation` | Maps an external declaration to a shader operation. Stage, argument and write checks still apply. |

## Ordinary library calls

Constant iteration binds `iterator()` once and calls `has_next()` and `next()` on the same cursor in one evaluation heap. Lazy ranges do not require an intermediate vector. The evaluator checks the same operation and memory limits across the traversal.

An asynchronous combinator specifies its inputs in the signature. For example, `rest: awaitable<Rest>...` requests independent deduction for each argument. A separate duration parameter keeps its own type.

A formatter with an unknown size runs once. String output starts in a local byte array and allocates spill storage when it receives an overflow chunk. The destination never lends its writable storage to a user callback.

## Binding a runtime entry

Register the translation unit in [runtime.cmake](runtime.cmake). The order
is also the source order used when compiling the private runtime. Declare
the function at the top level, globally or in `std.detail.native`. Keep
the modifiers, `fun`, function name and opening parenthesis on one line.
Use `private` for helpers. CMake generates the shared `native_abi.h` names, the export index and
the dependencies of each group and entry.

The first reference to an export pulls in its group. Manual frames also
need the scheduler. The `weak` group supplies compiler-generated calls
in freestanding builds, where the host might have no C runtime.
An ordinary hosted reference to `memcmp` still resolves through the host.

[modules.tsv](modules.tsv) lists namespaces and source paths in load order for both compilers.
[modules.cmake](modules.cmake) checks the declared namespaces and derives the
build context flags from their storage mappings. [bindings.h.in](bindings.h.in)
describes bindings needed before semantic
analysis, the ABI of replacement heaps and provider error encodings.
The build reads namespaces and heap entry names from the bundled sources.
Replacement heaps implement the same ABI without optimization annotations.
The [Darwin bootstrap adapters](hosted.h) expand evaluated operands into
word instructions and record the one-based host status codes. The output
adapter specifies whether the first word is a stream, a buffer or a value.
Descriptors among the remaining values cannot redirect the destination.
For a direct runtime call, words following the entry name are appended as
immediates after the evaluated arguments. For example, `forward find 1` passes
two text operands followed by the suffix-search mode.
The [thread ABI](thread_abi.h) describes worker launch sites. Only a checked
launch and join through an unaliased handle can establish the end of a borrow.
The [exception catalog](exception_messages.inc) supplies descriptions for
standard library errors.

## Shared compiler inputs

Both drivers use the same [build script entry point](build_driver.jvav.in).
The driver provides the target flags and the result file. The library
defines how `build(context)` produces the descriptor, including the case
where the script registers products and returns no value.

The [bootstrap manifest](bootstrap.tsv) adds target conditions, runtime
source groups and header families to the shared module list. Each row
names a target selector, a directive, a key and its value. An asterisk
applies to all targets, and a leading `!` negates the selector.

The [C prototype table](c_prototypes.tsv) pairs SDK declarations with
positional argument checks. The [C++ profiles](cpp_profiles.tsv) list
supported algorithms, proof obligations, container operations and extension
fragments. Subscript reads use the named checked member. A method may specify
a receiver guard defined in the bridge, such as a nonempty check before
removal. The [CMake reader](foreign.cmake) embeds these tables for the seed
compiler. The bootstrap compiler reads them from its library tree.
The profiles supplement declaration lookup and Clang's checks of concrete
calls. [Bridge fragments](cpp/) translate C++ exceptions and own returned
text until UTF-8 validation and copying finish. Input bytes are borrowed
only for the duration of the call.

The editor uses these tables before Clang finishes indexing a header. An
extension supplies its complete export list, including names that Clang
associates with another header. Extra [completion hints](../../lsp/data/header_hints.inc)
describe types and possible first arguments. Only the importer can confirm
the declaration and the checks required for a call.

The [system export table](../system/exports.tsv) supplements symbols from
SDK declarations when constructing a link stub. The `C` convention applies
the platform's symbol prefix. The `linker` convention preserves the exact
spelling, including symbols supplied by the loader.

## Expanding a host call

Add an entry to [instructions.ll](kernels/instructions.ll) and name it on
the external declaration. The host catalog tool verifies the module and
writes bitcode at build time. At an optimized direct call the linker checks
the original declaration and signature. A linked application definition,
a missing entry or a mismatched signature preserves the original call.

The first argument of the entry is the host function pointer. All other
parameters and the result match the original call. Mark a parameter with
`"jvav.constant"` to require a constant operand. A guarded implementation
must check its preconditions and call the supplied pointer for the remaining
inputs. Use `"jvav.guarded"` to exclude branches from size-optimized and
timing-sensitive callers. The optional `"jvav.targets"` attribute lists
space-separated LLVM architectures with optional feature requirements,
for example `aarch64 x86_64:+sse4.1`.

## Adding a native variant

Keep the portable implementation available for constant evaluation and
targets without the native backend. For example, the integer square root
uses a [portable algorithm](../math/integer.jvav) and declares
`[native_variant("root64")]` on its fixed-width entry point.

Define the matching function in namespace `std.detail.native` in
[variants/root64.jvav](variants/root64.jvav). The filename stem is the
entry name. CMake embeds the files in `variants/`, and the backend selects
the requested entries, checks their LLVM function types and links them.
Use target conditions inside the Jvav file for machine instructions.

A matching function type alone cannot establish equivalent behavior.
For example, converting a large unsigned input to `double` can round a
square root up to 2³². The native implementation checks the estimate
before squaring it and corrects the result with integer arithmetic.

## Optional instructions

The [checksum routines](../io/compression/detail.jvav) select the input
lengths and provide portable implementations. For example,
`[native_kernel("arm_crc.crc_words_fast")]` requests the
[CRC word loop](variants/crc_words_fast.jvav). The part before the dot
identifies the CPU requirements. The rest names the native entry.
The dispatcher keeps the portable body for unsupported targets and
`--no-simd`. On Linux it tests the hardware capabilities at runtime.

Keep the architecture condition around the native implementation. Put
`[native_features("+crc")]` on the private instruction body so both the
assembler's encoding check and the emitted function use the same features.
Keep the dispatcher and fallback at the baseline ISA. The instruction body
owns its calling convention, including register preservation and return.
The [parallel CRC loop](variants/crc_blocks_fast.jvav) also requires PMULL
and SHA3. The [Adler sums](variants/adler_blocks_fast.jvav) use DotProd.

## Adding a bitcode kernel

The [catalog generator](kernels/crypto.cpp) builds one LLVM module for
each target profile, operation and set of integer template arguments.
It runs on the build host. [embed.py](kernels/embed.py) packs identical
modules once and indexes them by the complete key. When cross-compiling
Mamba without an emulator, set `JVAV_HOST_KERNEL_CATALOG` to a host build
of `jvav_kernel_catalog` from the same sources and LLVM release.

Declare the portable implementation as a private function and mark it
with `native_kernel`. Register the exact LLVM signature and CPU requirements
in the catalog. Keep feature checks in the baseline dispatcher. A guarded
entry calls its `portable` declaration on failure. Other dispatchers branch
to the final placeholder block, which the linker redirects to the original
body. A checked whole-body replacement must pass the constant-time checks.

Mamba reads only the selected module. A missing entry, unsupported target,
or mismatched signature keeps the portable body. Template instance numbers
and mangled function names do not participate in selection. The compiler
still validates instruction restrictions and the timing-mode guard.
