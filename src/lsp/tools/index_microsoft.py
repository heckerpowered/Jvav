"""Build the offline Microsoft reference from local copies of the official GitHub ZIPs.

Download https://codeload.github.com/MicrosoftDocs/<repository>/zip/<revision>
for each revision below. Supply the ZIPs in the same order.
Only documentation is imported. The binding and its ABI always come from Jvav.
"""
from collections import Counter
import gzip
from html import unescape
import json
from pathlib import Path
import re
import struct
import sys
import zipfile
import zlib

from compile_system_documentation import read_catalog

SOURCES = (
    ("sdk-api", "656e9656bfaef34dd29cd7ee9e1146aec17e924c", "win32/api"),
    ("windows-driver-docs-ddi", "7515063cea4c9e98db6a92986c5b4ddb0463fd16", "windows-hardware/drivers/ddi"),
    ("Console-Docs", "5c46b8d1579738ee9a6a442eb0b120f318470569", "console"),
    ("win32", "bc82a65f74ef2c4f2f44a3d7db5f7cfebfdc3583", "win32"),
    ("windows-driver-docs", "c779498a4d68206f49527dabb499ebb5b8e429f2", "windows-hardware/drivers"),
)
STDLIB = Path(__file__).resolve().parents[2] / "stdlib"
DATA = STDLIB / "system/windows/reference"
SECTION = re.compile(r"^#{2,3}[ \t]+-([\w-]+)(.*)$", re.M)
TAG = re.compile(r"</?([a-zA-Z]+)\b[^>]*>")
URL = re.compile(r"!?\[([^\]\n]*)\]\(([^)\n]*)\)")
FORMATTING = {"br": "\n", "p": "\n\n", "li": "\n- ", "dt": " ", "td": " ", "th": " ", "tr": "\n\n", "b": "**", "strong": "**", "code": "`", "i": "*", "em": "*"}


def link(match):
    label, url = match.groups()
    if match[0].startswith("!"):
        return label
    if url.startswith("/") and not url.startswith("//"):
        url = "https://learn.microsoft.com" + url
    return f"[{label}]({url})" if url.startswith("https://") else label


def markdown(value):
    # The editor does not render the SDK's HTML tables. Keep the cells in
    # reading order and do not make a hover fetch images or execute commands.
    value = re.sub(r"<!--.*?-->", "", value, flags=re.S)
    value = TAG.sub(lambda m: FORMATTING.get(m[1].lower(), ""), value)
    value = URL.sub(link, unescape(value)).replace("![", "\\![").replace("<", "&lt;")
    value = re.sub(r"[ \t]+\n", "\n", value)
    return re.sub(r"\n{3,}", "\n\n", value).strip()


def parse(text, path):
    meta, sep, body = text[4:].partition("\n---")
    uid = re.search(r"^UID:\s*([A-Z]+):[^.\n]+\.([^\n]+)", meta, re.M)
    if not sep or not uid:
        return
    kind, name = uid[1], uid[2].strip()
    page = {"path": path, "parameters": [], "fields": {}}
    parts = SECTION.split(body)
    for section, label, value in zip(parts[1::3], parts[2::3], parts[3::3]):
        if section in ("description", "returns", "remarks"):
            page[section] = markdown(value)
        elif section in ("param", "field"):
            token = re.split(r"[\s:\[]", label.strip().strip("`"))[0]
            if section == "param":
                page["parameters"].append([token, markdown(value)])
            elif token:
                page["fields"][token] = markdown(value)
    if not page.get("description"):
        summary = re.search(r"^description: (.+)", meta, re.M)
        if summary:
            page["description"] = markdown(summary[1])
    if not any(page.get(k) for k in ("description", "parameters", "fields", "returns", "remarks")):
        return
    libraries = re.findall(r"^(?:req\.dll:| *-)\s*([\w.-]+\.(?:dll|exe|sys|drv))\b", meta, re.M | re.I)
    title = re.search(r"^title: (\w+)", meta, re.M)
    aliases = {name, name.lstrip("_")}
    if title and title[1].lower().lstrip("_") == name.lower().removeprefix("tag").lstrip("_"):
        aliases.add(title[1])
    if name.startswith("tag"):
        aliases.add(name[3:])
    # Only generic articles that explicitly list the variants may stand in
    # for A/W exports. Dedicated articles take precedence below.
    variants = re.search(r"^api_name:\s*\n((?: *- [^\n]+\n?)+)", meta, re.M)
    if variants:
        for alias in re.findall(r"^ *- (\w+) *$", variants[1], re.M):
            if alias in (name + "A", name + "W"):
                aliases.add(alias)
    return kind, aliases, libraries, page


def desktop(text, path):
    meta, _, body = text[4:].partition("\n---")
    names = re.search(r"^api_name:\s*\n((?: *- [^\n]+\n)+)", meta, re.M)
    if not names:
        return
    aliases = set(re.findall(r"^ *- ([\w.]+) *$", names[1], re.M))
    if not aliases:
        return
    libraries = re.findall(r"^ *- ([\w.-]+\.(?:dll|exe|sys|drv))\b", meta, re.M | re.I)
    page = {"path": path, "fields": {}, "parameters": []}
    sections = re.split(r"^## +(.+?) *$", body, flags=re.M)
    description = re.sub(r"^\s*# [^\n]+", "", sections[0]).partition("```")[0].strip()
    if not description:
        summary = re.search("^description: (.+)", meta, re.M)
        if not summary:
            return
        description = summary[1]
    page["description"] = markdown(description)
    for section, value in zip(sections[1::2], sections[2::2]):
        label = section.strip().lower()
        if label in ("return value", "remarks"):
            page["returns" if label == "return value" else "remarks"] = markdown(value)
        elif label in ("parameters", "members"):
            parts = re.split(r"^(?:### +)?[*`]{1,2}([\w\\]+)[*`]{1,2} *(?:\\?\[[^\n]*\])? *$", value, flags=re.M)
            for name, prose in zip(parts[1::2], parts[2::2]):
                name = name.replace("\\", "")
                if label == "members":
                    page["fields"][name] = markdown(prose)
                else:
                    page["parameters"].append([name, markdown(prose)])
    return ("NF" if libraries or "## Parameters" in body else "NS"), aliases, libraries, page


def translate(value, phrases):
    # Match entire passages only. A partial match must not remove exceptions,
    # special return values or the remainder of a table.
    normalized = " ".join(value.replace("**", "").replace("\\_", "_").split())
    prefix = "Type: HRESULT "
    if normalized.startswith(prefix):
        translated = phrases.get(normalized[len(prefix):])
        return "类型为 `HRESULT`。" + translated if translated else ""
    return phrases.get(normalized, "")


def localize(page, translations, notes, prefix, names, bindings):
    fields = {}
    localized = {}
    for section in ("description", "returns", "remarks"):
        value = translate(page.get(section, ""), translations["phrases"])
        if value:
            localized[section] = value
    for key, content in [*page["fields"].items(), *page["parameters"]]:
        value = translate(content, translations["phrases"])
        if key and value:
            fields[key] = value

    # Retain the full SDK passage after a shorter Jvav summary. Match
    # compatibility labels only when the two declarations agree in arity.
    for alias in sorted(names):
        key = prefix + alias
        for section, suffix in (("description", ""), ("returns", "@return"), ("remarks", "@note")):
            note = notes.get(key + suffix)
            if note and section not in localized:
                localized[section] = (note[1] + "\n\n" + page.get(section, "")).strip()
        labels = bindings.get(alias, ())
        for i, (name, value) in enumerate(page["parameters"]):
            if not name or name in fields:
                continue
            label = labels[i] if len(labels) == len(page["parameters"]) else name
            note = notes.get(key + "." + label) or notes.get(key + "." + name)
            if note:
                fields[name] = (note[1] + "\n\n" + value).strip()
    override = translations["articles"].get(page["path"], {})
    fields.update(override.get("fields", {}))
    for key in ("description", "returns", "remarks"):
        if key in override:
            localized[key] = override[key]

    # Reuse a prepared translation only for the exact SDK passage it was
    # derived from. Preserve curated summaries and replace their English tail.
    def supplement(target, key, source):
        if not key or not source:
            return
        previous = target.get(key, "")
        if previous and not previous.endswith("\n\n" + source):
            return
        translated = translations["machine"].get(source)
        if translated:
            target[key] = previous.removesuffix(source) + translated
            localized["machineTranslated"] = True

    for key in ("description", "returns", "remarks"):
        supplement(localized, key, page.get(key))
    for key, content in [*page["fields"].items(), *page["parameters"]]:
        supplement(fields, key, content)
    if fields:
        localized["fields"] = fields
    if localized:
        page["zh-CN"] = localized
    return localized


def build(archives):
    translations = json.loads((DATA / "zh-CN.json").read_text(encoding="utf-8"))
    with gzip.open(DATA / "zh-CN.machine.json.gz", "rt", encoding="utf-8") as source:
        translations["machine"] = json.load(source)
    notes = read_catalog(STDLIB / "locales/zh-CN.json", [DATA / "windows.tsv", DATA / "wdk.tsv"])
    bindings = {}
    for file in DATA.parent.glob("*.jvav"):
        for name, params in re.findall(r"^    fun (\w+)\((.*)\)", file.read_text(encoding="utf-8"), re.M):
            bindings[name] = re.findall(r"(?:^|, )([\w]+):", params)
    translated = set()
    remaining = set(translations["articles"])
    # An unqualified key is usable only if it identifies a single article.
    keys, variants, counts, blocks = {}, {}, Counter(), bytearray()
    block, records = bytearray(), []

    def flush():
        if block:
            data = zlib.compress(block, 6)[2:-4]
            records.append((len(blocks), len(data), len(block)))
            blocks.extend(data)
            block.clear()

    def bind(key, record):
        previous = keys.setdefault(key, record)
        if previous != record:
            keys[key] = None

    for archive, (repo, revision, route) in zip(archives, SOURCES):
        group = "wdk" if repo.startswith("windows-driver-docs") else "sdk"
        with zipfile.ZipFile(archive) as source:
            if source.comment.decode() != revision:
                raise ValueError(f"Expected {repo} at {revision}")
            for filename in sorted(source.namelist()):
                if not filename.endswith(".md"):
                    continue
                if repo in ("sdk-api", "windows-driver-docs-ddi"):
                    relative = filename.partition("/content/")[2]
                    if not re.fullmatch(r"[\w.-]+/n\w-[^/]+\.md", relative):
                        continue
                    parser = parse
                else:
                    folder = {"Console-Docs": "/docs/", "win32": "/desktop-src/", "windows-driver-docs": "/windows-driver-docs-pr/"}
                    relative = filename.partition(folder[repo])[2]
                    if not relative:
                        continue
                    parser = desktop
                header = relative.split("/")[0]
                path = route + "/" + relative[:-3]
                text = source.read(filename).decode("utf-8-sig", errors="replace").replace("\r", "")
                parsed = parser(text, path)
                if parser == desktop:
                    if not parsed:
                        continue
                    category = "fn" if parsed[0] == "NF" else "type"
                    if any(f"{group}/{category}/{alias}" in keys for alias in parsed[1]):
                        continue
                if not parsed:
                    counts[group, "unparsed"] += 1
                    continue
                kind, aliases, libraries, page = parsed
                prefix = "wdk/" if group == "wdk" else "windows/"
                localized = localize(page, translations, notes, prefix, aliases if kind == "NF" else (), bindings)
                remaining.discard(path)
                raw = json.dumps(page, ensure_ascii=False, separators=(",", ":")).encode()
                if len(block) + len(raw) > 65536:
                    flush()
                record = (len(records), len(block), len(raw))
                if localized:
                    translated.add(record)
                block.extend(raw)
                counts[group, kind] += 1
                scope = "fn" if kind in ("NF", "NC") else "type"
                for alias in aliases:
                    if alias[-1:] in ("A", "W") and alias[:-1] in aliases and parser == parse:
                        variants[f"{group}/{scope}/{alias}"] = record
                        variants[f"{group}/{scope}/{header}/{alias}"] = record
                        for lib in libraries:
                            variants["dll/" + lib.lower() + "/" + alias] = record
                        continue
                    base = f"{group}/{scope}/"
                    bind(base + alias, record)
                    bind(base + header + "/" + alias, record)
                    if header == "psapi" and scope == "fn":
                        bind(base + header + "/K32" + alias, record)
                    if kind == "NF":
                        for lib in libraries:
                            bind("dll/" + lib.lower() + "/" + alias, record)
                if kind == "NE":
                    for member in page["fields"]:
                        bind(f"{group}/constant/{header}/{member}", record)
                        bind(f"{group}/constant/{member}", record)
    flush()
    for key, record in variants.items():
        keys.setdefault(key, record)
    # Split the directory as well as the articles. A cold lookup should not
    # inflate a directory containing hundreds of thousands of aliases.
    buckets = [bytearray() for _ in range(4096)]
    entries = set()
    for key, record in sorted(keys.items()):
        if record:
            entries.add(record)
            chunk, start, size = record
            index = buckets[zlib.crc32(key.encode()) % len(buckets)]
            index.extend(("%s\t%d %d %d %d %d\n" % (key, *records[chunk], start, size)).encode())
    if remaining:
        raise ValueError(f"Missing source articles for translations: {sorted(remaining)}")
    with (DATA / "microsoft.jvd").open("wb") as output:
        output.write(b"JVD1")
        for bucket in buckets:
            data = zlib.compress(bucket, 6)[2:-4]
            output.write(struct.pack("<III", len(blocks), len(data), len(bucket)))
            blocks.extend(data)
        output.write(blocks)
    print(counts, len(entries), "addressable articles,", len(entries & translated), "with Chinese text")
    for group, folder in (("sdk", "headers"), ("wdk", "wdk")):
        total, found = 0, 0
        missing = []
        for file in (DATA.parent / folder).glob("*.jvav"):
            for name in re.findall(r"^    fun (\w+)\(", file.read_text(encoding="utf8"), re.M):
                total += 1
                if any(keys.get(f"{g}/fn/{h}{name}") for g in (group, "wdk" if group == "sdk" else "sdk") for h in (file.stem + "/", "")):
                    found += 1
                else:
                    missing.append(name)
        print(group, found, "/", total, "function declarations. Missing examples:", missing[:15])


if __name__ == "__main__":
    if len(sys.argv) != len(SOURCES) + 1:
        sys.exit("Usage: index_microsoft.py sdk.zip wdk.zip console.zip win32.zip drivers.zip")
    build(sys.argv[1:])
