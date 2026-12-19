# JVM instruction catalog

[The instruction table](instructions.tsv) covers 202 JVM opcodes from `00` to `C9`, including the `wide` prefix, plus 12 combined wide forms. [Reserved encodings](reserved.tsv) list the three instructions restricted to JVM internals by [JVMS §6.2](https://docs.oracle.com/javase/specs/jvms/se25/html/jvms-6.html#jvms-6.2). A catalog entry describes an encoding. Availability as a callable function depends on the compiler and the target.

- `opcode` lists hexadecimal bytes in stream order. For example, `C415` means `wide iload`. The wide versions of local instructions follow the JDK's pseudo-opcode naming convention. `goto_w`, `jsr_w`, `ldc_w` and `ldc2_w` have their own one-byte opcodes.
- `operands` lists the bytes following the opcode. Signed and unsigned widths are in bits. JVM operands are big-endian. `pool` refers to a constant pool index. Branch and switch offsets are relative to the start of the instruction. The switch padding aligns the first offset to a multiple of four bytes from the start of the method's code.
- `size` counts all bytes, including the opcode and any prefix. The two switch instructions and the standalone prefix have variable size.
- `kind` uses the JDK classification. Discontinued subroutine instructions have class file version restrictions.
- `pop` and `push` describe the affected stack values, with the top at the right. A dash means none. `A` and `B` are category-1 values. Each of `X` and `Y` represents two slots, either one category-2 value or two category-1 values. A repeated letter denotes the same value or group. A vertical bar lists alternatives. Field and method descriptors supply `field`, `args` and `result`. A void result occupies no slots. `modified` refers to the instruction following `wide`.

Stack summaries omit verifier constraints, exception handler entry and changes to locals. See [JVMS §6.5](https://docs.oracle.com/javase/specs/jvms/se25/html/jvms-6.html#jvms-6.5) for the individual instruction rules.

## Regenerate

From the repository root, run `python3 tools/managed_instructions/generate.py` with JDK 24 or later and the .NET 8 SDK. The checked-in table uses OpenJDK 27 [java.lang.classfile.Opcode](https://docs.oracle.com/en/java/javase/25/docs/api/java.base/java/lang/classfile/Opcode.html). The generator adds the standalone prefix and supplies operand layouts and stack summaries from the JVM specification.
