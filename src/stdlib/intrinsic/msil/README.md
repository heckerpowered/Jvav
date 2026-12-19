# MSIL instruction catalog

[The instruction table](instructions.tsv) contains 219 CIL encodings. The .NET 8 SDK supplies 218 through [System.Reflection.Emit.OpCodes](https://github.com/dotnet/runtime/blob/v8.0.0/src/libraries/System.Private.CoreLib/src/System/Reflection/Emit/OpCodes.cs). The `no.` prefix at `FE19` comes from [ECMA-335, sixth edition, III.2.2](https://ecma-international.org/wp-content/uploads/ECMA-335_6th_edition_june_2012.pdf#page=344). A catalog entry describes an encoding. Availability as a callable function depends on the compiler and the target.

- `mnemonic` uses the SDK spelling. Aliases with the same opcode share a row.
- `opcode` lists hexadecimal bytes in stream order. `FE01` represents the two bytes of `ceq`. The eight [reserved entries](reserved.tsv) use the SDK's internal prefix names. In particular, `FE` introduces a two-byte opcode.
- `operands` describes bytes after the opcode. Signed integer, unsigned integer and floating-point widths are in bits. Multibyte operands are little-endian. Branch offsets are relative to the following instruction. All offsets of a switch share the origin immediately after its jump table.
- `size` counts the entire instruction in bytes, including the opcode. A prefix occupies its own row. The instruction following it contributes separately to the method size.
- `kind`, `operand_type`, `flow`, `pop` and `push` preserve the SDK's opcode metadata. Stack descriptions name the abstract types consumed and produced. `Varpop` and `Varpush` depend on a signature. Transfer rules such as the stack clearing performed by `leave` require the full instruction semantics in [ECMA-335, Partition III](https://ecma-international.org/publications-and-standards/standards/ecma-335/). The `no.` row uses prefix metadata with a dash for the absent SDK operand type.

## Regenerate

From the repository root, run `python3 tools/managed_instructions/generate.py` with JDK 24 or later and the .NET 8 SDK. The checked-in table uses SDK 8.0.203 and runtime 8.0.3. The extractor cross-checks every public nonreserved opcode against `System.Reflection.Metadata.ILOpCode`. The generator builds the extractor in a temporary directory with package sources disabled.
