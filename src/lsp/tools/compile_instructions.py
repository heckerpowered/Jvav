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


def managed_parameters(row):
    name = row["mnemonic"]
    layout = row.get("operands", "-")
    if layout == "-":
        return "()"
    if name == "wide":
        return "(opcode, slot, ...)"
    if name == "tableswitch":
        return "(default_label, low, labels...)"
    if name == "lookupswitch":
        return "(default_label, key, label, ...)"
    if name == "switch":
        return "(labels...)"
    if name == "multianewarray":
        return "(type, dimensions)"
    if layout.startswith("offset:"):
        return "(label)"
    if layout.startswith("pool:"):
        if name.startswith("invoke"):
            return "(method)"
        if row["kind"] == "FIELD_ACCESS":
            return "(field)"
        return "(value)" if name.startswith("ldc") else "(type)"
    return "(" + ", ".join(field.split(":")[0] for field in layout.split()) + ")"


def native_parameters(target, forms):
    # Show only forms whose operand boundaries are explicit. A complex
    # decorator or an implicit register is still visible in the full preview.
    signatures = {}
    for row in forms:
        text = row["assembly"]
        if row["kind"] == "MnemonicAlias" or not text or text == "-":
            continue
        if target == "x86_64":
            text = re.sub(r"\{[^{}]*\|([^{}]*)\}", r"\1", text)
        opcode, _, operands = text.partition(" ")
        if not operands and opcode != row["mnemonic"] and "{" not in opcode:
            continue
        operands = re.sub(r"\[[^\[\]]+\]!?", "$address", operands)
        if operands and not re.fullmatch(r"\$\w+(,\s*\$\w+)*", operands):
            continue
        for pair in re.findall(r"SeqPairClassOperand:(\$\w+)", row["inputs"]):
            operands = operands.replace(pair, f"{pair}1, {pair}2")
        signature = "(" + operands.replace("$", "") + ")"
        # Keep short, baseline forms ahead of optional CPU extensions.
        order = (row["predicates"] != "-", signature.count(","), len(signature))
        if signature not in signatures or order < signatures[signature]:
            signatures[signature] = order
    return sorted(signatures, key=signatures.get)[:6] or ["(...)"]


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
        if "opcode" in forms[0]:
            parameters = [managed_parameters(forms[0])]
        else:
            parameters = native_parameters(target, forms)
        yield prefix + identifier, target + " " + mnemonic, describe(forms), alias, parameters


def string_views(values):
    # String-view literals carry their lengths, so constexpr evaluation never
    # needs to scan every character in the instruction catalog.
    return ", ".join(f"{json.dumps(value)}sv" for value in values)


if __name__ == "__main__":
    with Path(sys.argv[1]).open("w", encoding="utf-8") as output:
        for *entry, parameters in sorted(entries(map(Path, sys.argv[2:]))):
            fields = string_views(entry)
            signatures = string_views(parameters)
            output.write(f"    {{ {fields}, false, {{ {signatures} }} }},\n")
