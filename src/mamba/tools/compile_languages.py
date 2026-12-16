"""Compile UTF-8 translations to Mamba language packs and optional C++ resources."""

import argparse
import hashlib
import json
import re
import struct
from pathlib import Path


def unique_entries(pairs):
    entries = {}
    for name, text in pairs:
        if not re.fullmatch(r"[a-z][a-z0-9_]*", name) or name in entries:
            raise ValueError(f"invalid or duplicate message key {name!r}")
        if not isinstance(text, str) or not text or "\0" in text:
            raise ValueError(f"invalid translation for {name}")
        entries[name] = text
    return entries


def read_catalog(path):
    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique_entries)


def compile_message(name, text):
    # Each slot occurs once. The final literal has no following slot.
    parts = re.split(r"\$([1-9][0-9]*)", text)
    slots = [int(n) for n in parts[1::2]]
    if sorted(slots) != list(range(1, len(slots) + 1)) or len(slots) > 255:
        raise ValueError(f"{name} must use each argument from $1 through its last argument once")
    result = bytearray()
    for literal, slot in zip(parts[::2], slots + [0]):
        data = literal.encode("utf-8")
        if "$" in literal or len(data) > 65535:
            raise ValueError(f"invalid placeholder or oversized literal in {name}")
        result.extend(struct.pack("<HB", len(data), slot))
        result.extend(data)
    return slots, result


def compile_pack(entries, schema):
    if entries.keys() != schema.keys():
        raise ValueError(f"missing or unknown messages: {sorted(entries.keys() ^ schema.keys())}")
    payload = bytearray()
    for name, arity in schema.items():
        slots, record = compile_message(name, entries[name])
        if len(slots) != arity:
            raise ValueError(f"{name} expects {arity} arguments")
        payload.extend(record)
    return payload


def cpp_bytes(data):
    rows = (data[i:i + 24] for i in range(0, len(data), 24))
    return "\n".join('    "' + "".join(f"\\x{byte:02x}" for byte in row) + '"' for row in rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("catalogs", nargs="+", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--embed", action="store_true")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    reference = read_catalog(Path(__file__).resolve().parents[1] / "locales/en.json")
    schema = {name: len(compile_message(name, text)[0]) for name, text in sorted(reference.items())}
    signature = "".join(f"{name}:{arity}\n" for name, arity in schema.items()).encode("ascii")
    header = b"MLPK\x01" + hashlib.sha256(signature).digest()[:16]

    packs = {}
    for path in args.catalogs:
        packs[path.stem] = header + compile_pack(read_catalog(path), schema)
        (args.output / path.with_suffix(".mlang").name).write_bytes(packs[path.stem])

    if not args.embed:
        return

    declarations = ["#pragma once", "#include <mamba/language_pack.h>", "", "namespace mamba::msg {"]
    offset = 0
    for name, arity in schema.items():
        declarations.append(f"    inline constexpr message_id<{arity}> {name}{{{offset}}};")
        offset += arity + 1
    declarations.append("} // namespace mamba::msg\n")
    (args.output / "messages.h").write_text("\n".join(declarations), encoding="ascii")

    arities = ", ".join(map(str, schema.values()))
    resources = [f"constexpr unsigned char arities[] = {{{arities}}};"]
    for name, data in (("pack_header", header), ("english_pack", packs["en"]), ("chinese_pack", packs["zh-CN"])):
        resources.append(f"constexpr char {name}[] =\n{cpp_bytes(data)};")
    (args.output / "builtin_packs.inc").write_text("\n".join(resources) + "\n", encoding="ascii")


if __name__ == "__main__":
    main()
