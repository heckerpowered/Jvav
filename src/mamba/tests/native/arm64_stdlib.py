"""Check ARM64 target baselines and optional hardware paths using LLVM tools."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


SOURCE = """import std.concurrency.atomic
import std.io.compression.detail
import std.memory

var word = atomic<uint64>(0)

noalloc fun add(delta: uint64): uint64 = word.fetch_add(delta)
noalloc fun replace(old: uint64, value: uint64): uint64 = word.compare_exchange(old, value)
noalloc fun checksums(bytes: span<view byte>): uint32 = update_crc(0xffffffff, bytes) ^ update_adler(1, bytes)
"""


def inspect(compiler, target, *options):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "arm64.jvav"
        obj = source.with_suffix(".o")
        source.write_text(SOURCE)
        subprocess.run([compiler, "--locale", "en", "-O3", "-c", "--target", target, *options, source, "-o", obj], check=True)
        undefined = subprocess.check_output(["llvm-nm", "-u", obj], text=True)
        assert "__aarch64_" not in undefined, undefined
        code = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", obj], text=True)
        return set(re.findall(r"^\s*[0-9a-f]+:\s+(\w+)", code, re.M)), undefined


def verify(compiler):
    for platform in ("freestanding", "uefi", "linux", "windows"):
        ops, imports = inspect(compiler, "aarch64_" + platform)
        assert {"ldaxr", "stlxr"} <= ops and not {"ldaddal", "casal"} & ops, (platform, ops)
        if platform == "linux":
            assert {"crc32x", "udot"} <= ops and "getauxval" in imports, (ops, imports)
        else:
            assert not {"crc32x", "udot"} & ops, (platform, ops)

    ops, _ = inspect(compiler, "aarch64_darwin")
    assert {"ldaddal", "casal", "crc32x", "udot"} <= ops, ops
    ops, imports = inspect(compiler, "aarch64_linux", "--no-simd")
    assert not {"ldaddal", "casal", "crc32x", "udot"} & ops and "getauxval" not in imports, ops
    ops, _ = inspect(compiler, "aarch64_freestanding", "--cpu-feature", "lse")
    assert {"ldaddal", "casal"} <= ops, ops


if __name__ == "__main__":
    verify(sys.argv[1])
