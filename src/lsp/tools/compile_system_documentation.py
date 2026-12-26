"""Compile bilingual API notes. The LSP obtains the actual signatures from Mamba."""
import json
import re
import sys
from pathlib import Path


def read_catalog(translations, sources):
    entries = {}
    for source in sources:
        for line, row in enumerate(source.read_text(encoding="utf-8").splitlines(), 1):
            if not row.strip() or row.startswith("#"):
                continue
            keys, english, chinese = row.split("\t")
            if not keys.strip() or not english.strip() or not chinese.strip():
                raise ValueError(f"{source}:{line}: missing documentation")
            for key in keys.split():
                name = source.stem + "/" + key
                if name in entries:
                    raise ValueError(f"{source}:{line}: duplicate key {key}")
                entries[name] = english, chinese

    # The compatibility modules also ship in the generated Win32 namespaces.
    # Prefer explicit reference entries, otherwise reuse their existing comments.
    localized = json.loads(translations.read_text(encoding="utf-8"))["documentation"]
    for module in (translations.parents[1] / "system/windows").glob("*.jvav"):
        for english, name in re.findall(r"/\*\* ([^\n]+?) \*/\s+fun (\w+)\(", module.read_text(encoding="utf-8")):
            if english in localized:
                entries.setdefault("windows/" + name, (english, localized[english]))

    return entries


def compile_catalog(output, translations, sources):
    entries = read_catalog(translations, sources)
    with output.open("w", encoding="utf-8") as stream:
        for key, pair in sorted(entries.items()):
            fields = ", ".join(json.dumps(text, ensure_ascii=False) + "sv" for text in (key, *pair))
            stream.write("{ " + fields + " },\n")


if __name__ == "__main__":
    compile_catalog(Path(sys.argv[1]), Path(sys.argv[2]), map(Path, sys.argv[3:]))
