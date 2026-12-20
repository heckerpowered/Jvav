"""Build the LSP reference index from the standard library catalogs."""
import csv
import json
import re
import sys
from collections import defaultdict
from pathlib import Path


def describe(forms, translations):
    def render(pattern, **fields):
        return translations.get(pattern, pattern).format(**fields)

    first = forms[0]
    if "opcode" in first:
        if "operands" not in first:
            return render("Reserved encoding 0x{opcode}", **first)
        return render("Opcode 0x{opcode}   Size {size} bytes\n"
                      "Operands: {operands}\nStack: {pop} -> {push}", **first)

    notes = dict.fromkeys(row["note"] for row in forms if row["note"] != "-")
    preview = []
    for note in list(notes)[:4]:
        if note.startswith("LLVM features: "):
            preview.append(render("LLVM features: {features}", features=note.partition(": ")[2]))
        else:
            preview.append(translations.get(note, note))
    examples = []
    for row in forms:
        if row["kind"] == "MnemonicAlias":
            text = render("Alias of {alias}", **row)
        else:
            fields = (row["assembly"], row["inputs"], row["outputs"])
            text = "  ".join(field for field in fields if field not in {"-", "(ins)", "(outs)"})
            if row["uses"] not in ["-", "[]"]:
                text += "  " + render("uses {uses}", **row)
            if row["defs"] not in ["-", "[]"]:
                text += "  " + render("defines {defs}", **row)
            if row["predicates"] != "-":
                text += "  [" + row["predicates"] + "]"
        if text and text not in examples and not (notes and text == first["mnemonic"]):
            examples.append(text)
    preview.extend(examples[:4])
    if len(examples) > 4:
        preview.append(render("{count} records in instructions.tsv", count=len(forms)))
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


def usage_text(guide, translations):
    if not guide:
        return ""
    summary = guide["summary"]
    remarks = guide["remarks"]
    return (translations.get(summary, summary) + "\n\n```jvav\n" + guide["example"] +
            "\n```\n\n" + translations.get(remarks, remarks))


def entries(paths, translations, guides):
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
        guide = guides.get(target + " " + mnemonic)
        if guide and "parameters" in guide:
            parameters = guide["parameters"]
        elif "opcode" in forms[0]:
            parameters = [managed_parameters(forms[0])]
        else:
            parameters = native_parameters(target, forms)
        english = describe(forms, {})
        chinese = describe(forms, translations)
        yield (prefix + identifier, target + " " + mnemonic, english, alias, parameters,
               chinese if chinese != english else "", usage_text(guide, {}), usage_text(guide, translations))


def string_views(values):
    # String-view literals carry their lengths, so constexpr evaluation never
    # needs to scan every character in the instruction catalog.
    return ", ".join(f"{json.dumps(value)}sv" for value in values)


def unique_translations(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"Duplicate translation key: {key!r}")
        result[key] = value
    return result


if __name__ == "__main__":
    instructions, documentation, locale, usage, *paths = map(Path, sys.argv[1:])
    translations = json.loads(locale.read_text(encoding="utf-8"), object_pairs_hook=unique_translations)
    guides = json.loads(usage.read_text(encoding="utf-8"), object_pairs_hook=unique_translations)
    with instructions.open("w", encoding="utf-8") as output:
        for *entry, parameters, chinese, guide, chinese_guide in sorted(entries(paths, translations["instructions"], guides)):
            fields = string_views(entry)
            signatures = string_views(parameters)
            docs = string_views([chinese, guide, chinese_guide])
            output.write(f"    {{ {fields}, false, {{ {signatures} }}, {docs} }},\n")

    with documentation.open("w", encoding="utf-8") as output:
        for english, chinese in sorted(translations["documentation"].items()):
            output.write(f"    {{ {string_views([english, chinese])} }},\n")
