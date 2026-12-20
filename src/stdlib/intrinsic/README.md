# Instructions

Import `std.intrinsic` and call `thread_fence(order)` to issue a portable fence. Import `std.atomic` to use `memory_order` by name. Mamba includes [intrinsic.jvav](intrinsic.jvav) and [atomic.jvav](../atomic/atomic.jvav) automatically. Both the intrinsic and the public atomic wrapper use `forceinline`. A constant order can therefore select the instruction at the original call site. A dynamic order is evaluated once.

## Instruction statements

Import the target namespace and write the mnemonic as a statement. The examples below add two arguments. Save each in its own file.

```jvav
import std.intrinsic.aarch64

fun sum(a: int64, b: int64): int64 {
    add(x0, x0, x1)
    ret()
}
```

```jvav
import std.intrinsic.x86_64

fun sum(a: int64, b: int64): int64 {
    mov(rax, rdi)
    add(rax, rsi)
    ret()
}
```

These native bodies receive arguments in their ABI registers and return directly to the caller. The x86-64 example uses the System V ABI. For Windows x64, replace `rdi` and `rsi` with `rcx` and `rdx`. Preserve callee-saved registers and restore the stack before returning. Use a fixed scalar signature. A function that implements its own return cannot be `forceinline`.

```jvav
import std.intrinsic.jvm

fun sum(a: int, b: int): int {
    iload(a)
    iload(b)
    iadd()
    ireturn()
}
```

```jvav
import std.intrinsic.msil

fun sum(a: int, b: int): int {
    ldarg_0()
    ldarg_1()
    add()
    ret()
}
```

| File | Command |
| --- | --- |
| `Aarch64Sum.jvav` | `build/project -c --target aarch64_darwin Aarch64Sum.jvav -o sum.o` |
| `X64Sum.jvav` | `build/project -c --target x86_64_linux X64Sum.jvav -o sum.o` |
| `JvmSum.jvav` | `build/project --emit-jvm JvmSum.jvav -o JvmSum.class` |
| `IlSum.jvav` | `build/project --emit-msil IlSum.jvav -o IlSum.dll` |

For native objects, [the LLVM backend](../../../docs/llvm.md) checks encodings for the selected architecture. Pass `--cpu-feature` once per extension, for example `--cpu-feature sve`. The [Jvav AArch64 encoder](aarch64/) supports a smaller set of forms defined in the library. To use it without LLVM, run `build/project --emit-machine-object aarch64_darwin --entry sum Aarch64Sum.jvav -o sum.o`.

### Operands and control flow

- Use lower case and replace periods with underscores. Write `b_ge(done)` for `b.ge`, `ldc_i4(42)` for `ldc.i4` and `return_()`, `break_()` or `throw_()` for mnemonics that coincide with keywords.
- Write immediate values as Jvav numbers. Use `ldr(x0, [x1, 8])` and `add(x0, x0, x1, lsl(3))` on AArch64. The x86-64 forms use the destination first, as in `mov(rax, qword([rdi + rsi * 8]))`.
- A sequence consists of adjacent instructions for one target. A branch can use a forward or backward label in the same sequence. For example, `cmp(x0, x1); b_ge(done); mov(x0, x1); label(done); ret()` returns the larger signed argument.
- Ordinary functions can mix Jvav statements with native sequences that access registers, memory and local labels. Keep instructions that share physical registers together. The compiler can reuse those registers between sequences. Restore the stack pointer before resuming ordinary code. Use `return` for a normal function return. A raw `ret()` bypasses the generated epilogue.
- JVM and MSIL sequences may reference visible slots by name or number. The operand stack starts empty, must have compatible states at branch joins and must be empty when returning to ordinary code. See the [managed examples](../../mamba/tests/managed/instructions.py) for switches, local stores and method calls.
- The compiler rejects [reference-only entries](reference_only.tsv) with the reason. Use a concrete condition such as `je(done)` in place of `jcc`. The editor lists available spellings after import. Hover shows the target operands.

### Native function bodies and register operands

Declare a complete, hand-written native body with `unsafe naked fun`. It must implement the ABI itself, including the final control transfer. Existing unmarked complete instruction bodies remain valid in compatibility mode. Recognized privileged operations outside an unsafe context produce a warning. Pass `--strict-asm` to require raw native sequences to be inside `unsafe { ... }` or to form the complete body of an `unsafe` function. This option does not validate hardware state or catch processor faults.

For ordinary functions on the LLVM backend, use `register_of(name)` to request a register for a local integer or a by-value parameter. The compiler selects a register for this instruction and writes the result back to a writable local. The selected register can differ from the one used to pass the argument at function entry. This keeps `add(a, b)` available for ordinary function calls.

```jvav
import std.intrinsic.x86_64

fun twice(value: int): int {
    var result: int = 0
    mov(register_of(result), register_of(value))
    add(register_of(result), value)
    return result
}
```

Each bound instruction stands alone. All bound integers must have the same width, either 32 or 64 bits. Both architectures support `mov`. On x86-64, `add`, `sub`, `and`, `or` and `xor` read and replace the destination. AArch64 uses three operands for `add`, `sub`, `and`, `orr` and `eor`, for example `add(register_of(result), value, value)`. A transfer between a 64-bit value and an x86-64 control register (`cr0`, `cr2`, `cr3`, `cr4` or `cr8`) requires an explicit `unsafe` block. The control register disambiguates the instruction, so `mov(result, cr4)` can omit `register_of`.

The [native ABI checks](../../mamba/tests/machine/native_abi.py) compile privileged examples without running them. The host checks run ordinary arithmetic and C calls only.

The [direct encoding checks](../../mamba/tests/machine/direct.py) also run without LLVM. The [LLVM checks](../../mamba/tests/machine/llvm_instructions.py) cover both processors and three object formats. The [managed coverage checks](../../mamba/tests/managed/instructions_coverage.py) exercise every row of both opcode tables.

## Experimental machine architectures

The [contract file](architecture.jvav) declares the shared root and the members of each model. Target files define storage, instruction selection and instruction encodings. Mamba executes those definitions at compile time, allocates registers, resolves branches and writes the result. Both `--emit-machine` and `--emit-machine-object` work with `MAMBA_ENABLE_LLVM=OFF`. See §25 of the [working draft](../../../docs/draft/J0001R1.pdf) for member and instruction semantics.

### Native AArch64 objects

Save the following code as `main.jvav`. Ordinary arithmetic uses the selected architecture. Import its namespace to call an instruction directly.

```jvav
import std.intrinsic.aarch64

fun mix(a: uint64, b: uint64): uint64 = a + (b << 3)

fun main(): int {
    var x: uint64 = 2
    for (var i = 0; i < 5; i += 1) {
        x = add(x, 1)
    }
    return (int)mix(x, 5)
}
```

On an Arm Mac, compile, link and run the example from a source checkout. The exit status is 47.

```sh
build/project --emit-machine-object aarch64_darwin main.jvav -o main.o
cc main.o -o example
./example
echo $?
```

| Target | Object format | Link target |
| --- | --- | --- |
| `aarch64_darwin` | Mach-O 64 | macOS arm64 |
| `aarch64_linux` | ELF64 | Linux AArch64 |
| `aarch64_windows` | COFF | Windows ARM64 |

The default entry is `main`. Use `--entry calculate` to export a different function. Qualify the entry if it belongs to a namespace. The object includes reachable local functions and call relocations. Link it with the definitions of any external functions it uses. For a complete program, compile [hello.jvav](../../mamba/tests/machine/hello.jvav) in place of `main.jvav` above. Its standard output uses the target's [system streams](../README.md#system-streams-and-integer-formatting). The [I/O checks](../../mamba/tests/machine/io.py) also exercise startup, input and buffering.

The [calling convention](aarch64/abi.jvav) supports fixed argument lists of `int32`, `uint32`, `int64`, `uint64` and `double`. Functions may also return `void`. Each frame has up to 256 eight-byte slots. The frame record, local slots and outgoing argument area together must fit in 4,080 bytes. Objects contain no unwind information. Local arrays support one-dimensional scalar literals, length and checked indexing within the function.

The compiler includes the [AArch64 sources](aarch64/). To try a modified target without rebuilding Mamba, pass all the `.jvav` files from your copy of the target namespace. The explicit namespace replaces the bundled one.

```sh
build/project --emit-machine-object aarch64_darwin main.jvav src/stdlib/intrinsic/aarch64/*.jvav -o main.o
```

For example, the [selection rule for addition](aarch64/aarch64.jvav) recognizes the shift in `mix` and requests a shifted-register `add`. Removing this case lets the shift and addition select separate instructions. The [integer instruction bodies](aarch64/integer.jvav) encode the assigned registers in each word.

### Raw machine images

Pass the contract file alongside [tiny8](tiny8/tiny8.jvav) or [stack32](stack32/stack32.jvav).

Save the following code as `app.jvav`.

```jvav
fun calculate(a: int, b: int, c: int): int {
    val x = a + b
    return (x + c) + (x + a)
}
```

From a source checkout with a build in `build`, run

```sh
build/project --emit-machine tiny8 --entry calculate app.jvav src/stdlib/intrinsic/architecture.jvav src/stdlib/intrinsic/tiny8/tiny8.jvav -o calculate.bin
build/project --emit-machine stack32 --entry calculate app.jvav src/stdlib/intrinsic/architecture.jvav src/stdlib/intrinsic/stack32/stack32.jvav -o stack.bin
```

The image contains the selected entry point as little-endian words, padded to whole bytes. The loader supplies the frame and starts at the first word. There is no header or relocation table.

A register target supplies an allocation array for each supported component width. Arguments occupy consecutive frame slots, least significant component first. The result follows the last argument. Remaining slots hold local and spilled values. The `tiny8` example uses eight-bit registers and 256 eight-bit slots. Its addition and subtraction propagate the carry or borrow between components.

A stack target uses 32-bit `int` locals, starting with its arguments. The operand stack and local array each default to 256 entries and support up to 65,536. Both models use program words of 1 to 32 bits.

### AArch64 integer instructions

Save this function as `app64.jvav`.

```jvav
fun calculate(a: uint64, b: uint64): uint64 = a + (b << 3)
```

```sh
build/project --emit-machine aarch64 --entry calculate app64.jvav -o calculate64.bin
```

The caller passes a pointer to the 256-slot frame in `x16` and a return address in `x30`. In this example the two inputs occupy slots 0 and 1 and the result goes in slot 2. Reserve `x0` through `x15`, `x17` and the condition flags as scratch state. Floating-point and vector code also requires the corresponding scratch registers and execution state.

### Choosing an instruction sequence

During instruction selection or encoding, `target.choose(count: int): int` draws a uniform index in `[0, count)` at compile time. The count must be positive. A count of one always gives zero. Save the result in a local when several steps must use the same choice. The compiler diagnoses a choice during a target property query or a branch fixup.

List only alternatives that work for the current operands and CPU features. The architecture author is responsible for preserving the result, register constraints and observable effects. Each evaluation makes a new draw, so builds using this operation can differ. The [Carnival example](../../../examples/aarch64-carnival/) applies this to an order total while keeping the business logic independent of the target.

### Target features and verification

An architecture member or instruction can query `target.supports(cpu_feature.sve)`. Pass `--cpu-feature sve` to enable that feature. Repeat the option for each feature. The initial set is empty and independent of the host CPU. Feature names come from the target's own enumeration, such as [AArch64](aarch64/cpu_feature.jvav) or [x86-64](x86_64/cpu_feature.jvav). An enum entry alone provides no instruction encoding.

The [instruction checks](../../mamba/tests/machine/instructions.py) compile the examples and check diagnostics. On an AArch64 Mac or Linux host with a C compiler, they also link and run the scalar, atomic and NEON cases. Pass `--lse` only on a CPU with LSE. The optional SVE and SME checks use Clang, `ld.lld` and an AArch64 system emulator with those features.

```sh
python3 src/mamba/tests/machine/instructions.py build/project
python3 src/mamba/tests/machine/instructions.py build/project --lse --emulator /path/to/qemu-system-aarch64
```

## Reference catalogs

| Target | Data | Operand information |
| --- | --- | --- |
| AArch64 | [Assembly forms](aarch64/instructions.tsv) | Register classes, immediate classes, implicit registers, system aliases and target predicates |
| x86-64 | [Assembly forms](x86_64/instructions.tsv) | Assembly variants, operand classes, constraints, implicit registers and target predicates |
| JVM | [Instructions](jvm/instructions.tsv) · [Reading the table](jvm/README.md) | Encodings, operands, variable lengths and stack transitions |
| MSIL | [Instructions](msil/instructions.tsv) · [Reading the table](msil/README.md) | Encodings, operands, flow control and evaluation stack behavior |

Mamba reserves names beginning with `__`. The language server provides signatures and documentation for `__assume` and its memory predicates, the compatibility form `__assume_bounds`, `__exchange_acquire`, `__fastfail`, `__fence`, `__store_release`, `__syscall3` and `__syscall6`.

The language server indexes the tables at build time. A completion marked “reference only” has no callable declaration. Searching `__vmenter` finds [Intel VMX](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html) `vmlaunch` and `vmresume`, and [AMD SVM](https://www.amd.com/en/search/documentation/hub.html) `vmrun`. The search term has no encoding of its own. The index includes privileged instructions regardless of the machine running the editor.

## Native data

The native tables are derived from LLVM 23.1.1 [AArch64](https://github.com/llvm/llvm-project/tree/llvmorg-23.1.1/llvm/lib/Target/AArch64) and [X86](https://github.com/llvm/llvm-project/tree/llvmorg-23.1.1/llvm/lib/Target/X86) TableGen records under the [LLVM license](LLVM-LICENSE.txt). The generator groups spellings, adds system aliases and annotations, and omits pseudo-instructions, records without an assembly spelling, directives and forms explicitly restricted to 16- or 32-bit mode. An instruction can have many forms. Counts include aliases and parser- or code-generator-specific forms. The scope is the selected LLVM release and its target descriptions. An architecture manual can specify additional spellings, hardware conditions or implicit effects.

* `mnemonic` is the lookup key. For example, conditional forms may use `jcc` or `b.cond`. `record` identifies the source definition in this version of LLVM.
* `assembly` retains the TableGen template. A dollar sign names an operand. Braces can hold dialect alternatives or decorators. For example, `add{q} {$src2, $src1|$src1, $src2}` shows AT&T and Intel syntax.
* `inputs` and `outputs` list the LLVM operand classes. `uses` and `defs` list implicit registers from the record. `constraints` covers relationships such as tied operands. For an instruction alias, `alias` shows the target operand mapping. A mnemonic alias redirects to another spelling.
* `predicates` preserves LLVM selection conditions, including feature and mode checks. `note` highlights extensions such as SVE, AVX-512, VMX and SVM. An empty predicate list makes no guarantee about CPU support, privileges or execution state. Consult the architecture specification before relying on an encoding.

### Regeneration

Use a matching LLVM source tree and `llvm-tblgen` executable. From the repository root, run the following command with the path to the LLVM subdirectory.

```sh
python3 tools/native_instructions/generate.py /path/to/llvm-project/llvm
```

The [JVM](jvm/README.md#regenerate) and [MSIL](msil/README.md#regenerate) tables use their respective platform tools. Building the language server reads the checked-in TSV files and requires neither platform SDK nor TableGen.
