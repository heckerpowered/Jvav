"""Read opcode metadata from a local JDK and .NET SDK. No network access is needed."""

import csv
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
INTRINSICS = HERE.parents[1] / "src" / "stdlib" / "intrinsic"
HEADER = ("mnemonic", "opcode", "operands", "size", "kind")
RESERVED_HEADER = ("mnemonic", "opcode")


def write_table(path, header, rows):
    if len({row[0] for row in rows}) != len(rows) or len({row[1] for row in rows}) != len(rows):
        raise ValueError(f"duplicate mnemonic or encoding in {path}")
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
        writer.writerow(header)
        writer.writerows(sorted(rows, key=lambda row: bytes.fromhex(row[1])))


# JVMS 6.5. Opcode.sizeIfFixed() includes the opcode itself, including wide.
JVM_OPERANDS = {
    "bipush": "value:i8",
    "sipush": "value:i16",
    "ldc": "pool:u8",
    "iinc": "local:u8 delta:i8",
    "iinc_w": "local:u16 delta:i16",
    "tableswitch": "padding default:i32 low:i32 high:i32 targets:i32[high-low+1]",
    "lookupswitch": "padding default:i32 count:i32 pairs:(i32,i32)[count]",
    "invokeinterface": "pool:u16 count:u8 zero:u8",
    "invokedynamic": "pool:u16 zero:u16",
    "newarray": "atype:u8",
    "multianewarray": "pool:u16 dimensions:u8",
}


def jvm_operands(name, size, kind):
    if name in JVM_OPERANDS:
        return JVM_OPERANDS[name]
    if size == 1:
        return "-"
    if kind in ("LOAD", "STORE", "DISCONTINUED_RET"):
        return "local:u16" if size == 4 else "local:u8"
    if kind in ("BRANCH", "DISCONTINUED_JSR"):
        return "offset:i32" if size == 5 else "offset:i16"
    if size == 3 and kind in ("CONSTANT", "FIELD_ACCESS", "INVOKE", "NEW_OBJECT", "NEW_REF_ARRAY", "TYPE_CHECK"):
        return "pool:u16"
    raise ValueError(f"unrecognized JVM operand format for {name}")


# Values run from the deepest affected value to the top of the operand stack.
# A and B hold one category-1 value. X and Y hold a group of two slots each.
JVM_STACK = {
    "bipush": ("-", "int"),
    "sipush": ("-", "int"),
    "ldc": ("-", "int|float|ref"),
    "ldc_w": ("-", "int|float|ref"),
    "ldc2_w": ("-", "long|double"),
    "pop": ("A", "-"),
    "pop2": ("X", "-"),
    "dup": ("A", "A A"),
    "dup_x1": ("B A", "A B A"),
    "dup_x2": ("X A", "A X A"),
    "dup2": ("X", "X X"),
    "dup2_x1": ("A X", "X A X"),
    "dup2_x2": ("Y X", "X Y X"),
    "swap": ("B A", "A B"),
    "arraylength": ("ref", "int"),
    "ifnull": ("ref", "-"),
    "ifnonnull": ("ref", "-"),
    "goto": ("-", "-"),
    "goto_w": ("-", "-"),
    "return": ("-", "-"),
    "getstatic": ("-", "field"),
    "putstatic": ("field", "-"),
    "getfield": ("ref", "field"),
    "putfield": ("ref field", "-"),
    "invokestatic": ("args", "result"),
    "invokedynamic": ("args", "result"),
    "new": ("-", "uninitialized"),
    "newarray": ("int", "ref"),
    "anewarray": ("int", "ref"),
    "multianewarray": ("int[dimensions]", "ref"),
    "athrow": ("ref", "-"),
    "checkcast": ("ref", "ref"),
    "instanceof": ("ref", "int"),
}
JVM_TYPES = {"a": "ref", "i": "int", "l": "long", "f": "float", "d": "double", "b": "int", "s": "int", "c": "int"}


def jvm_stack(name, kind):
    if name in JVM_STACK:
        return JVM_STACK[name]
    if kind in ("NOP", "INCREMENT", "DISCONTINUED_RET"):
        return "-", "-"
    if kind in ("CONSTANT", "LOAD"):
        return "-", JVM_TYPES[name[0]]
    if kind in ("STORE", "RETURN"):
        if name.startswith("astore"):
            return "ref|returnAddress", "-"
        return JVM_TYPES[name[0]], "-"
    if kind == "ARRAY_LOAD":
        return "ref int", JVM_TYPES[name[0]]
    if kind == "ARRAY_STORE":
        return "ref int " + JVM_TYPES[name[0]], "-"
    if kind == "CONVERT":
        return JVM_TYPES[name[0]], JVM_TYPES[name[2]]
    if kind == "OPERATOR":
        value = JVM_TYPES[name[0]]
        if name.endswith("neg"):
            return value, value
        if name.endswith(("shl", "shr")):
            return value + " int", value
        return value + " " + value, "int" if "cmp" in name else value
    if kind == "DISCONTINUED_JSR":
        return "-", "returnAddress"
    if kind in ("BRANCH", "TABLE_SWITCH", "LOOKUP_SWITCH"):
        if name.startswith("if_acmp"):
            return "ref ref", "-"
        return "int int" if name.startswith("if_icmp") else "int", "-"
    if kind == "INVOKE":
        return "ref args", "result"
    if kind == "MONITOR":
        return "ref", "-"
    raise ValueError(f"unrecognized JVM stack transition for {name}")


def jvm_catalog():
    raw = subprocess.check_output(["java", str(HERE / "Jvm.java")], text=True)
    rows = [("wide", "C4", "modified_opcode operands", "variable", "PREFIX", "modified", "modified")]
    for line in raw.splitlines():
        name, opcode, width, kind = line.split("\t")
        operands = jvm_operands(name, int(width), kind)
        rows.append((name, opcode, operands, "variable" if width == "-1" else width, kind, *jvm_stack(name, kind)))
    if {int(row[1], 16) for row in rows if len(row[1]) == 2} != set(range(202)):
        raise ValueError("expected all JVMS opcodes from 00 through C9")
    if len(rows) != 214:
        raise ValueError("expected 12 wide encodings in addition to the base opcodes")
    write_table(INTRINSICS / "jvm/instructions.tsv", HEADER + ("pop", "push"), rows)
    write_table(INTRINSICS / "jvm/reserved.tsv", RESERVED_HEADER, [("breakpoint", "CA"), ("impdep1", "FE"), ("impdep2", "FF")])


MSIL_OPERANDS = {
    "InlineNone": ("-", 0),
    "InlineBrTarget": ("offset:i32", 4),
    "ShortInlineBrTarget": ("offset:i8", 1),
    "InlineVar": ("slot:u16", 2),
    "ShortInlineVar": ("slot:u8", 1),
    "InlineI": ("value:i32", 4),
    "InlineI8": ("value:i64", 8),
    "ShortInlineI": ("value:i8", 1),
    "InlineR": ("value:f64", 8),
    "ShortInlineR": ("value:f32", 4),
    "InlineField": ("field:u32", 4),
    "InlineMethod": ("method:u32", 4),
    "InlineSig": ("signature:u32", 4),
    "InlineString": ("string:u32", 4),
    "InlineTok": ("token:u32", 4),
    "InlineType": ("type:u32", 4),
    "InlineSwitch": ("count:u32 offsets:i32[count]", None),
}


def msil_metadata():
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        shutil.copy(HERE / "Msil.cs", work)
        (work / "NuGet.Config").write_text("<configuration><packageSources><clear /></packageSources></configuration>")
        (work / "Read.csproj").write_text(
            '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType>'
            '<TargetFramework>net8.0</TargetFramework></PropertyGroup></Project>'
        )
        env = dict(os.environ, DOTNET_CLI_HOME=directory, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
        subprocess.run(["dotnet", "build", "Read.csproj", "-p:UseSharedCompilation=false"], cwd=work, env=env, check=True)
        return subprocess.check_output(["dotnet", "bin/Debug/net8.0/Read.dll"], cwd=work, env=env, text=True)


def msil_catalog():
    # ECMA-335 III.2.2 defines no. independently of the Reflection.Emit API.
    rows = [("no.", "FE19", "flags:u8", 3, "Prefix", "-", "Meta", "Pop0", "Push0")]
    reserved = []
    for line in msil_metadata().splitlines():
        name, opcode, operand, kind, flow, pop, push = line.split("\t")
        if kind == "Nternal":
            reserved.append((name, opcode))
            continue
        operands, width = MSIL_OPERANDS[operand]
        if name == "unaligned.":
            operands = "alignment:u8"
        size = "variable" if width is None else len(bytes.fromhex(opcode)) + width
        rows.append((name, opcode, operands, size, kind, operand, flow, pop, push))
    if len(rows) != 219 or len(reserved) != 8:
        raise ValueError("unexpected .NET 8 opcode count")
    write_table(INTRINSICS / "msil/instructions.tsv", HEADER + ("operand_type", "flow", "pop", "push"), rows)
    write_table(INTRINSICS / "msil/reserved.tsv", RESERVED_HEADER, reserved)


if __name__ == "__main__":
    jvm_catalog()
    msil_catalog()
