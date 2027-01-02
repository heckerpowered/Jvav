#!/usr/bin/env python3
"""Update CPU case documentation from the actual host probes, preserving ordinals."""
from collections import defaultdict
from pathlib import Path
import re

SRC = Path(__file__).resolve().parents[2] / "src/stdlib/system/hardware"


def probes(text):
    for line in text.splitlines():
        cases, arrow, expr = line.strip().partition(" -> ")
        if arrow and cases.startswith("cpu_feature."):
            for key in re.findall(r"cpu_feature\.(\w+)", cases):
                yield key, expr


def x86():
    source = (SRC / "features_x86_64.jvav").read_text()
    leaves = {}
    for field, leaf, subleaf in re.findall(r"result\.(\w+) = optional_leaf\([^,]+, (0x\w+)(?:, (\d+))?\)", source):
        leaves[field] = f"CPUID({leaf}, {subleaf or '0'})"
    levels = {
        "x86_64_baseline": "x86-64 psABI baseline, with OSFXSR required by the running desktop ABI",
        "x86_64_v2": "x86-64-v2 including the baseline, CMPXCHG16B, LAHF-SAHF, POPCNT, SSE3, SSSE3 and SSE4.1/4.2",
        "x86_64_v3": "x86-64-v3 including v2, AVX, AVX2, BMI1/2, F16C, FMA, LZCNT, MOVBE and OS-enabled vector state",
        "x86_64_v4": "x86-64-v4 including v3, AVX-512 F, BW, CD, DQ, VL and OS-enabled ZMM state",
    }
    for name, expr in probes(source):
        if name in levels:
            yield name, levels[name]
            continue
        bits = []
        for field, register, bit in re.findall(r"has\(this\.(\w+)\.([abcd]), (\d+)\)", expr):
            bits.append(f"{leaves[field]} E{register.upper()}X[{bit}]")
        if name == "cpuid":
            yield name, "x86 user-mode CPUID access"
            continue
        if "this.avx10.b &" in expr:
            version = re.search(r">= (\d+)", expr).group(1)
            bits.insert(0, "CPUID(0x24, 0) EBX[7:0] >= " + version)
        if name == "arch_perfmon":
            bits.append("CPUID(0xa, 0) EAX[7:0] != 0")
        if name == "avx":
            bits.append("CPUID(0x1, 0) ECX[28]")
        if name == "avx512f":
            bits.append("CPUID(0x7, 0) EBX[16]")
        if name == "amx_tile":
            bits.append("CPUID(0x7, 0) EDX[24]")
        if "tiles" in expr:
            bits.append("enabled tile state")
        if "zmm" in expr or "avx512" in expr:
            bits.append("enabled ZMM state")
        elif re.search(r"\bavx\b", expr):
            bits.append("enabled XMM/YMM state")
        if "this.xstate & 0x80000" in expr:
            bits.append("enabled APX state")
        yield name, (" or " if "||" in expr else " and ").join(bits)


def arm():
    source = (SRC / "features_linux_arm64.jvav").read_text()
    for name, expr in probes(source):
        field, bits = re.search(r"this\.(hwcap\d*), ([\da-fx]+)", expr).groups()
        mask = " mask " + bits if "has_all" in expr else f"[{bits}]"
        yield name, f"Linux arm64 AT_{field.upper()}{mask}"
    source = (SRC / "features_darwin_arm64.jvav").read_text()
    for name, expr in probes(source):
        keys = re.findall(r'c"([^"]+)"', expr)
        if keys:
            yield name, "Darwin " + " or ".join(keys)
        elif name == "crc32" or name == "crc32c":
            yield name, "Darwin hw.optional.arm.FEAT_CRC32 or hw.optional.armv8_crc32"
        elif name == "arm_crypto":
            yield name, "Darwin AES, PMULL, SHA1 and SHA256 together"
        elif name == "fp":
            yield name, "Darwin arm64 baseline"
    source = (SRC / "features_windows_arm64.jvav").read_text()
    aliases = {"this.armv8": 29, "this.crypto": 30, "this.crc32": 31}
    for name, expr in probes(source):
        number = aliases[expr] if expr in aliases else re.search(r"present\((\d+)\)", expr)[1]
        yield name, f"Windows arm64 IsProcessorFeaturePresent({number})"


def main():
    path = SRC / "hardware.jvav"
    source = path.read_text()
    before, body = source.split("enum cpu_feature {", 1)
    body, after = body.split("\n}", 1)
    docs = defaultdict(list)
    for key, origin in [*x86(), *arm()]:
        if origin:
            docs[key].append(origin)
    lines = []
    count = 0
    for row in re.sub(r"/\*.*?\*/", "", body, flags=re.S).splitlines():
        if row.strip().startswith("//"):
            lines.extend(["", row.rstrip()])
            continue
        for name in re.findall(r"\b\w+\b", row):
            text = ". ".join(docs[name])
            if not text:
                raise ValueError(f"Add a host probe or a description for {name}")
            lines.extend([f"    /** {text}. */", f"    {name},"])
            count += 1
    lines[-1] = lines[-1].rstrip(",")
    caption = f"\nconstexpr val cpu_feature_count: usize = {count}"
    after = re.sub(r"^\nconstexpr val cpu_feature_count: usize = \d+", "", after)
    path.write_text(before + "enum cpu_feature {" + "\n".join(lines) + "\n}" + caption + after)
    print(f"{count} CPU features")


if __name__ == "__main__":
    main()
