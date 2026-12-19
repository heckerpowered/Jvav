"""Build the LSP reference index from the standard library catalogs."""
import csv
import json
import re
import sys
from collections import defaultdict
from pathlib import Path


def describe(forms):
    first = forms[0]
    if "opcode" in first:
        if "operands" not in first:
            return f"Reserved encoding 0x{first['opcode']}"
        return (f"Opcode 0x{first['opcode']}   Size {first['size']} bytes\n"
                f"Operands: {first['operands']}\nStack: {first['pop']} -> {first['push']}")
    notes = dict.fromkeys(row["note"] for row in forms if row["note"] != "-")
    examples = []
    for row in forms:
        if row["kind"] == "MnemonicAlias":
            text = "Alias of " + row["alias"]
        else:
            text = f"{row['assembly']}  {row['inputs']}  {row['outputs']}"
            if row["uses"] not in ["-", "[]"]:
                text += "  uses " + row["uses"]
            if row["defs"] not in ["-", "[]"]:
                text += "  defines " + row["defs"]
            if row["predicates"] != "-":
                text += "  [" + row["predicates"] + "]"
        if text not in examples:
            examples.append(text)
    preview = list(notes)[:4] + examples[:4]
    if len(examples) > 4:
        preview.append(f"{len(forms)} records in instructions.tsv")
    return "\n".join(preview)


def entries(paths):
    grouped = defaultdict(list)
    for path in paths:
        with path.open(encoding="utf-8", newline="") as stream:
            for row in csv.DictReader(stream, delimiter="\t"):
                grouped[path.parent.name, row["mnemonic"]].append(row)
    for (target, mnemonic), forms in grouped.items():
        identifier = re.sub("[^a-z0-9_]", "_", mnemonic.lower())
        prefix = "__" + target + "_"
        alias = ""
        if target == "x86_64" and mnemonic in {"vmlaunch", "vmresume", "vmrun"}:
            alias = "vmenter"
        yield prefix + identifier, target + " " + mnemonic, describe(forms), alias


if __name__ == "__main__":
    with Path(sys.argv[1]).open("w", encoding="utf-8") as output:
        for entry in sorted(entries(map(Path, sys.argv[2:]))):
            output.write("    { " + ", ".join(map(json.dumps, entry)) + " },\n")
