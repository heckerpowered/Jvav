"""Build and inventory the macOS arm64 fixtures and a local OpenSSL library."""

import argparse
from collections import Counter
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

from run import GROUPS as BENCHMARKS, openssl_prefix, sha256


# Count instruction families, not total scalar instructions or data in the binary.
# llvm-objdump uses both "aese.16b" (Darwin) and "aese" (GNU) spellings.
GROUPS = {
    "AES": "aese aesd aesmc aesimc",
    "Polynomial multiply": "pmull pmull2",
    "SHA-1": "sha1c sha1h sha1m sha1p sha1su0 sha1su1",
    "SHA-256": "sha256h sha256h2 sha256su0 sha256su1",
    "SHA-512": "sha512h sha512h2 sha512su0 sha512su1",
    "SHA-3 extensions": "bcax eor3 rax1 xar",
    "SM3": "sm3partw1 sm3partw2 sm3ss1 sm3tt1a sm3tt1b sm3tt2a sm3tt2b",
    "SM4": "sm4e sm4ekey",
}
# Use exactly the timed sources, including the two password KDFs with
# managed buffers. A fixture shared by two groups is compiled once.
FIXTURES = list(dict.fromkeys(source for _, sources in BENCHMARKS.values() for source in sources))


def observe_helper(counts, op, args):
    # Count forms within the named function only. A vector store is not
    # sufficient evidence of its value or the extent of the cleared range.
    if op == "strb" and args.startswith("wzr,"):
        counts["zero_byte"] += 1
    elif op == "str" and args.startswith("xzr,"):
        counts["zero_word"] += 1
    elif op == "movi" and re.search(r"#(?:0x)?0+$", args):
        counts["zero_vector"] += 1
    elif op == "str" and re.match(r"q\d+,", args):
        counts["store_vector"] += 1
    elif op in ("eor", "orr"):
        counts[op] += 1


def inventory(tool, library, check_guards):
    counts = Counter()
    guards = Counter()
    helpers = {}
    current = None
    symbol = re.compile(r"^[0-9a-f]+ <_?([^>]+)>:$")
    helper = re.compile(r"std\.cryptography\.primitives\.(?:secure_zero|clear_blocks\$private\d+(?:\.hw)?|constant_time_equal|rsa_arithmetic\.rsa_workspace\$\$deinit)|OPENSSL_cleanse|CRYPTO_memcmp")
    steps = []
    deps = subprocess.check_output(["otool", "-L", library], text=True).splitlines()[2:]
    architecture = None
    instruction = re.compile(r"\s*[0-9a-f]+:\s+(\S+)\s*(.*)")
    with subprocess.Popen([tool, "--no-show-raw-insn", "-d", library], stdout=subprocess.PIPE, text=True) as proc:
        for line in proc.stdout:
            if "file format" in line:
                architecture = line.split("file format")[-1].strip()
            match = instruction.fullmatch(line.rstrip())
            if not match:
                label = symbol.fullmatch(line.strip())
                if label:
                    name = label[1]
                    current = helpers.setdefault(name, Counter()) if helper.fullmatch(name) else None
                steps.clear()
                continue
            opcode, args = match.groups()
            op = opcode.split(".")[0]
            counts[op] += 1
            if current is not None:
                observe_helper(current, op, args)
            if op == "mrs" and args.endswith(", DIT"):
                counts["save"] += 1
                steps = [(op, args)]
            elif steps:
                steps.append((op, args))
            if op == "msr" and args.startswith("DIT, #"):
                counts["enable"] += 1
            if op == "msr" and args.startswith("DIT, x"):
                counts["restore"] += 1
                if check_guards:
                    # LLVM may spill the saved register, pass arguments on the
                    # stack and reload a struct result. Check the sequence here.
                    # The IR verifier checks that restore consumes the saved value.
                    sequence = [(op, arg) for op, arg in steps if op not in ("add", "sub", "str", "ldr", "stp", "ldp", "mov")]
                    if [step[0] for step in sequence] != ["mrs", "msr", "dsb", "isb", "bl", "msr"]:
                        raise ValueError("expected the complete Jvav DIT guard")
                    if (sequence[1][1] not in ("DIT, #1", "DIT, #0x1")
                            or sequence[2][1] != "nsh" or ".dispatch.hw>" not in sequence[4][1]):
                        raise ValueError("unexpected Jvav DIT guard operands")
                    target = re.search(r"<_?std\.cryptography\.primitives\.([a-z0-9_]+)\.([^>]+)\.dispatch\.hw>", sequence[4][1])
                    if not target:
                        raise ValueError(f"unexpected DIT target {sequence[4][1]}")
                    guards[target[1]] += 1
                steps.clear()
        if proc.wait():
            raise ValueError(f"cannot disassemble {library}")
    if architecture != "mach-o arm64":
        raise ValueError(f"expected a thin arm64 Mach-O library, got {architecture!r}")
    families = {name: sum(counts[op] for op in group.split()) for name, group in GROUPS.items()}
    return {
        "library": str(library), "sha256": sha256(library), "bytes": library.stat().st_size,
        "dependencies": [d.strip() for d in deps], "families": families,
        "helper_instructions": {name: dict(data) for name, data in sorted(helpers.items())},
        "dit": {operation: counts[operation] for operation in ("save", "enable", "restore")},
        "checked_guards_by_module": dict(sorted(guards.items())) if check_guards else None,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--openssl-prefix", type=Path, default=openssl_prefix())
    parser.add_argument("--objdump", default=shutil.which("llvm-objdump"))
    args = parser.parse_args()
    if sys.platform != "darwin" or not args.openssl_prefix or not args.objdump:
        parser.error("requires macOS arm64, LLVM objdump and an OpenSSL installation")
    compiler = args.compiler.resolve()
    folder = args.output.resolve()
    folder.mkdir(parents=True)
    commands = []
    rows = {}
    for name, flags in [("Jvav", []), ("Jvav portable", ["--no-simd"])]:
        stem = "portable" if flags else "accelerated"
        obj = folder / (stem + ".o")
        library = obj.with_suffix(".dylib")
        for cmd in ([compiler, "-O2", *flags, "-c", *FIXTURES, "-o", obj], ["cc", "-dynamiclib", obj, "-o", library]):
            subprocess.run(cmd, check=True)
            commands.append(shlex.join(map(str, cmd)))
        row = inventory(args.objdump, library, check_guards=True)
        if any("libcrypto" in item or "libssl" in item for item in row["dependencies"]):
            raise ValueError("unexpected OpenSSL dependency in Jvav fixture")
        dit = set(row["dit"].values())
        if flags:
            if dit != {0} or any(row["families"].values()):
                raise ValueError("expected the generic fallback in --no-simd build")
        elif len(dit) != 1 or 0 in dit or not all(row["families"][key] for key in list(GROUPS)[:6]):
            raise ValueError("missing expected dispatch or DIT guard")
        if sum(row["checked_guards_by_module"].values()) != row["dit"]["restore"]:
            raise ValueError("incomplete DIT inventory")
        rows[name] = row
    openssl = (args.openssl_prefix / "lib/libcrypto.dylib").resolve()
    rows["OpenSSL"] = inventory(args.objdump, openssl, check_guards=False)
    report = {
        "compiler": str(compiler), "compiler_sha256": sha256(compiler), "commands": commands,
        "objdump": subprocess.check_output([args.objdump, "--version"], text=True).splitlines()[0],
        "libraries": rows,
    }
    (folder / "inventory.json").write_text(json.dumps(report, indent=2) + "\n")
    lines = ["# ARM64 instruction inventory", "",
             "Counts are static sites in the fixture libraries and the full libcrypto image. "
             "They do not count runtime executions or measure security. Some instruction families have multiple uses.",
             "", "| Family | Jvav | Jvav portable | OpenSSL |", "| --- | ---: | ---: | ---: |"]
    for group in GROUPS:
        lines.append("| " + group + " | " + " | ".join(str(item["families"][group]) for item in rows.values()) + " |")
    lines += ["", "Jvav DIT sequences with save, enable, barriers, direct call and restore verified in order",
              "at " + str(rows["Jvav"]["dit"]["restore"]) + " static sites. The portable build uses no DIT guards.",
              "The OpenSSL column covers the installed library only. Whether a runtime or caller enables DIT is outside this check.",
              "", "| Jvav module | Checked DIT call sites |", "| --- | ---: |"]
    for module, count in rows["Jvav"]["checked_guards_by_module"].items():
        lines.append(f"| `{module}` | {count} |")
    lines += ["", "## Explicit clearing and equality helpers", "",
              "Each row counts instruction sites within the named function. A missing symbol or an inlined copy has no row. "
              "The two vector columns count zero initialization and stores independently. Counts alone cannot show "
              "which bytes are overwritten or whether comparisons take data-independent time.", "",
              "| Library | Symbol | STRB WZR | STR XZR | MOVI zero | STR Q | EOR | ORR |",
              "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
    for name, row in rows.items():
        for symbol, data in row["helper_instructions"].items():
            if not data:
                continue
            counts = [str(data.get(op, 0)) for op in ("zero_byte", "zero_word", "zero_vector", "store_vector", "eor", "orr")]
            lines.append(f"| {name} | `{symbol}` | " + " | ".join(counts) + " |")
    lines += ["", "See [build commands, dependencies and hashes](inventory.json)."]
    (folder / "inventory.md").write_text("\n".join(lines) + "\n")
    print(folder / "inventory.md")


if __name__ == "__main__":
    main()
