"""Compile all three AArch64 object formats and run the C caller on matching hosts."""

from collections import Counter
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile


COMPILER = Path(sys.argv[1]).resolve()
HERE = Path(__file__).resolve().parent
INTRINSIC = HERE.parents[2] / "stdlib" / "intrinsic"
SOURCES = [HERE / "native.jvav", INTRINSIC / "architecture.jvav", *sorted((INTRINSIC / "aarch64").glob("*.jvav"))]
RELOCATIONS = {
    "darwin": "ARM64_RELOC_BRANCH26",
    "linux": "R_AARCH64_CALL26",
    "windows": "IMAGE_REL_ARM64_BRANCH26",
}
CALLS = {
    "calculate": ["report"],
    "evaluate": ["factorial", "factorial", "report"],
    "exchange": [],
    "forward": ["collect"],
}


def check_calls(reader, path, system, entry):
    output = subprocess.check_output([reader, "--relocations", path], text=True, timeout=10)
    calls = [line.split() for line in output.splitlines() if RELOCATIONS[system] in line]
    assert len(calls) == len(CALLS[entry]), output
    for name, count in Counter(CALLS[entry]).items():
        symbol = "_" + name if system == "darwin" else name
        assert sum(symbol in call for call in calls) == count, output


reader = shutil.which("llvm-readobj")
cc = shutil.which("cc") or shutil.which("clang")
host = platform.system().lower()
can_run = cc and host in RELOCATIONS and platform.machine().lower() in ("aarch64", "arm64")
with tempfile.TemporaryDirectory() as directory:
    for system in RELOCATIONS:
        objects = []
        suffix = ".obj" if system == "windows" else ".o"
        for entry in CALLS:
            path = Path(directory, system + "-" + entry + suffix)
            args = [COMPILER, "--emit-machine-object", "aarch64_" + system, "--entry", entry, *SOURCES, "-o", path]
            subprocess.run(args, check=True, timeout=10)
            assert path.stat().st_size > 0, path
            objects.append(path)
            if reader:
                check_calls(reader, path, system, entry)

        if can_run and system == host:
            program = Path(directory, "native.exe" if system == "windows" else "native")
            subprocess.run([cc, "-O2", HERE / "native.c", *objects, "-o", program], check=True, timeout=30)
            subprocess.run([program], check=True, timeout=10)
            print(f"AArch64 C calls passed on {system}")

print("Generated Mach-O, ELF and COFF objects")
print("Call relocations passed" if reader else "Skipped relocation checks (llvm-readobj unavailable)")
if not can_run:
    print("Skipped C execution (requires an AArch64 host with cc or clang)")
