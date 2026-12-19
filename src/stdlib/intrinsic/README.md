# Instructions

Import `std.intrinsic` and call `thread_fence(order)` to issue a portable fence. Pass [intrinsic.jvav](intrinsic.jvav) and [atomic.jvav](../atomic/atomic.jvav) to the compiler. Both the intrinsic and the public atomic wrapper use `forceinline`. A constant order can therefore select the instruction at the original call site. A dynamic order is evaluated once.

## Reference catalogs

| Target | Data | Operand information |
| --- | --- | --- |
| AArch64 | [Assembly forms](aarch64/instructions.tsv) | Register classes, immediate classes, implicit registers, system aliases and target predicates |
| x86-64 | [Assembly forms](x86_64/instructions.tsv) | Assembly variants, operand classes, constraints, implicit registers and target predicates |
| JVM | [Instructions](jvm/instructions.tsv) · [Reading the table](jvm/README.md) | Encodings, operands, variable lengths and stack transitions |
| MSIL | [Instructions](msil/instructions.tsv) · [Reading the table](msil/README.md) | Encodings, operands, flow control and evaluation stack behavior |

Mamba reserves names beginning with `__`. Only `__fence` currently has a callable instruction contract. The language server indexes the tables at build time. A completion marked “reference only” has no callable declaration. Searching `__vmenter` finds [Intel VMX](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html) `vmlaunch` and `vmresume`, and [AMD SVM](https://www.amd.com/en/search/documentation/hub.html) `vmrun`. The search term has no encoding of its own. The index includes privileged instructions regardless of the machine running the editor.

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
