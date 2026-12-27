"""Compare the checked-in bindings with a matching Vulkan-Headers installation."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"


def check_registry(registry, work):
    tree = ET.parse(registry)
    names = set()
    for section in [*tree.findall("feature"), *tree.findall("extensions/extension")]:
        if "vulkan" not in section.get("supported", section.get("api", "")).split(","):
            continue
        for block in section.findall("require"):
            if "vulkan" in block.get("api", "vulkan").split(","):
                names.update(cmd.get("name") for cmd in block.findall("command")
                             if "vulkan" in cmd.get("api", "vulkan").split(","))
    signatures = (SRC / "prototypes.jvav").read_text()
    tables = "".join((SRC / f"{level}_commands.jvav").read_text() for level in ("instance", "device"))
    for description, entries in [
        ("prototype", re.findall(r"^using PFN_(vk\w+) =", signatures, re.M)),
        ("dispatch slot", re.findall(r"var (vk\w+): PFN_\1\b", tables)),
        ("lookup", re.findall(r'&table\.(vk\w+).*?ProcAddr\(\w+, c"\1"\)', tables)),
    ]:
        if set(entries) != names or len(entries) != len(names):
            raise AssertionError(f"{description} mismatch: {len(entries)} vs {len(names)}, {sorted(names ^ set(entries))[:10]}")

    # Regenerate in isolation so a failed check never changes package sources.
    shutil.copy(ROOT / "generate.py", work)
    (work / "src").mkdir()
    for name in ("vulkan.jvav", "properties.jvav"):
        shutil.copy(SRC / name, work / "src")
    subprocess.run([sys.executable, work / "generate.py", registry], check=True)
    for source in (work / "src").glob("*.jvav"):
        if source.read_bytes() != (SRC / source.name).read_bytes():
            raise AssertionError(f"stale bindings: {source.name}")
    print(f"{len(names)} commands with matching slots and lookups, regeneration clean", flush=True)


def check_layouts(compiler, include, work):
    cc = [os.environ.get("CC", "cc"), "-std=c11", "-I", include]
    header = "#include <vulkan/vulkan_core.h>\n"
    expanded = subprocess.check_output([*cc, "-E", "-P", "-x", "c", "-"], input=header, text=True)
    native = set(re.findall(r"typedef (?:struct|union) ((?:Vk|StdVideo)\w+)\s*\{", expanded))
    sources = sorted(p for p in SRC.glob("*.jvav") if not p.name.endswith("_tests.jvav"))
    bindings = "\n".join(p.read_text() for p in sources)
    records = dict(re.findall(r"^(?:struct|union) ((?:Vk|StdVideo)\w+) \{\n(.*?)^\}", bindings, re.M | re.S))
    missing = native - records.keys()
    if missing or not native:
        raise AssertionError(f"missing native records: {sorted(missing)}")

    c = [header, "#include <stddef.h>", "#include <stdio.h>", "int main(void) {"]
    jvav = ["import std.io", "import vulkan", "fun number(x: usize) { println(x) }"]
    keys = []
    calls = []
    offsets = 0
    for name in sorted(native):
        keys.extend([name + ".size", name + ".alignment"])
        c.append(f'printf("%zu\\n%zu\\n", sizeof({name}), _Alignof({name}));')
        # Bitfields have no C offsetof. Check the storage layout as a whole.
        calls.extend([f"number(sizeof({name}))", f"number(alignof({name}))"])
        if " at bits" in records[name]:
            continue
        calls.append(f"for constexpr (field in typeof({name}).fields) number(field.offset)")
        for field in re.findall(r"^    var (\w+):", records[name], re.M):
            keys.append(name + "." + field)
            c.append(f'printf("%zu\\n", offsetof({name}, {field}));')
            offsets += 1
    c.append("return 0; }")
    # Keep the generated functions small even for a large SDK.
    for start in range(0, len(calls), 96):
        jvav.append(f"fun records_{start}() {{")
        jvav.extend("    " + call for call in calls[start:start + 96])
        jvav.append("}")
    jvav.append("fun main() {")
    jvav.extend(f"    records_{start}()" for start in range(0, len(calls), 96))
    jvav.append("}")
    (work / "layout.c").write_text("\n".join(c))
    (work / "layout.jvav").write_text("\n".join(jvav))
    subprocess.run([*cc, work / "layout.c", "-o", work / "native"], check=True)
    subprocess.run([compiler, work / "layout.jvav", *sources, "-o", work / "jvav"], check=True)
    expected = subprocess.check_output([work / "native"], text=True).splitlines()
    actual = subprocess.check_output([work / "jvav"], text=True).splitlines()
    if len(actual) != len(keys) or len(expected) != len(keys):
        raise AssertionError(f"layout count: expected {len(keys)}, C {len(expected)}, Jvav {len(actual)}")
    errors = [f"{key}: C {a}, Jvav {b}" for key, a, b in zip(keys, expected, actual) if a != b]
    if errors:
        raise AssertionError("\n".join(errors))
    print(f"{len(native)} native record sizes and alignments, {offsets} field offsets matched")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("registry", type=Path)
    parser.add_argument("include", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        check_registry(args.registry.resolve(), Path(directory))
        check_layouts(args.compiler.resolve(), args.include.resolve(), Path(directory))
