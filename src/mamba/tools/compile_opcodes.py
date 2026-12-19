"""Build the statement vocabulary and encoding constraints from the library tables."""

import csv
import json
import re
import sys
from pathlib import Path


# Instruction names must be legal Jvav identifiers even in statement position.
KEYWORDS = {"break", "return", "throw"}
COLUMNS = ("opcode", "operands", "kind", "operand_type", "flow", "pop", "push")
CONDITIONS = "eq ne hs cs lo cc mi pl vs vc hi ls ge lt gt le al nv".split()


def spellings(target, mnemonic):
    yield mnemonic
    if target == "aarch64" and mnemonic in ("b.cond", "bc.cond"):
        for condition in CONDITIONS:
            yield mnemonic.replace("cond", condition)


def write_registers(output, path):
    names = {}
    with path.open(encoding="utf-8", newline="") as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            for pattern in row["names"].split():
                indices = range(int(row["first"]), int(row["last"]) + 1) if "{}" in pattern else (0,)
                for index in indices:
                    name = pattern.format(index)
                    if name in names:
                        raise ValueError(f"duplicate register {name} in {path}")
                    names[name] = row["role"]
    output.write(f"static const assembly_register {path.parent.name}_registers[] = {{\n")
    for name, role in sorted(names.items()):
        output.write("    { " + json.dumps(name) + ", " + json.dumps(role) + " },\n")
    output.write("};\n")


def reference_only(path):
    restrictions = {}
    with path.open(encoding="utf-8", newline="") as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            for mnemonic in row["mnemonics"].split():
                key = row["target"], mnemonic
                if key in restrictions or not re.fullmatch("[a-z_]+", row["reason"]):
                    raise ValueError(f"invalid restriction for {key}")
                restrictions[key] = row["reason"]
    return restrictions


def write_target(output, path, restrictions):
    target = path.parent.name
    names = {}
    predicates = {}
    with path.open(encoding="utf-8", newline="") as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            for mnemonic in spellings(target, row["mnemonic"]):
                name = re.sub("[^a-z0-9_]", "_", mnemonic.lower())
                if name in KEYWORDS:
                    name += "_"
                fields = [name, mnemonic]
                if "opcode" in row:
                    fields.extend(row.get(key, "") for key in COLUMNS)
                if names.setdefault(name, fields) != fields:
                    raise ValueError(f"conflicting {target} instruction name: {name}")
            if row["kind"] in {"instruction", "codegen"} and row["predicates"] != "-":
                predicates[row["record"]] = row["predicates"]

    output.write(f"static const assembly_opcode {target}_opcodes[] = {{\n")
    for name in sorted(names):
        fields = list(map(json.dumps, names[name]))
        reason = restrictions.pop((target, names[name][1]), None)
        fields.insert(2, "msg::instruction_" + reason if reason else "{}")
        arguments = ", ".join(fields)
        output.write("    { instruction_set::" + target + ", " + arguments + " },\n")
    output.write("};\n")
    if predicates:
        output.write(f"static const encoding_constraint {target}_constraints[] = {{\n")
        for record, constraint in sorted(predicates.items()):
            output.write("    { " + json.dumps(record) + ", " + json.dumps(constraint) + " },\n")
        output.write("};\n")


if __name__ == "__main__":
    restrictions = reference_only(Path(sys.argv[2]))
    with Path(sys.argv[1]).open("w", encoding="utf-8") as index:
        for source in sys.argv[3:]:
            path = Path(source)
            if path.name == "registers.tsv":
                write_registers(index, path)
            else:
                write_target(index, path, restrictions)
        if restrictions:
            raise ValueError(f"restrictions for unknown instructions: {list(restrictions)}")
