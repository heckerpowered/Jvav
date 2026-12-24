"""Standalone ELF layout checks for an LLVM-enabled Mamba, Lakers and llvm-nm."""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


BUILD = """import std.build
import std.build.link

fun build(context: build_context): project {
    val kernel = executable("kernel")
    kernel.target = x86_64
    kernel.environment = freestanding
    kernel.red_zone = false
    kernel.simd = false
    kernel.code_model = kernel_model
    kernel.layout {
        entry = "boot_entry"
        address = 0xffffffff80000000
        load_address = 0x200000
        segment("code", read: true, execute: true) {
            section(".text", align: 4096) {
                keep(".boot")
                include(".text", ".text.*")
            }
        }
        segment("constants") {
            section(".rodata", align: 4096) { keep(".meta") }
        }
        segment("data", write: true) {
            section(".data", align: 4096) { include(".data", ".data.*", ".got", ".got.*") }
            section(".bss", align: 4096, noload: true) {
                symbol("bss_start")
                include(".bss", ".bss.*")
                symbol("bss_end")
            }
            section(".stack", align: 4096, noload: true) {
                symbol("stack_bottom")
                reserve(64 * 1024)
                symbol("stack_top")
            }
        }
        discard_sections(".comment", ".note.*", ".drop")
    }
    return kernel
}
"""

SOURCE = """import std.link
[section(".boot"), export("boot_entry")] private fun boot() { while (true) {} }
[section(".meta")] private val marker: uint8[4] = {74, 86, 65, 86}
[export] var counter: uint32 = 42
[export] var zero: uint32 = 0
[export] fun stack_size(): uintptr = symbol_address("stack_top") - symbol_address("stack_bottom")
[export] fun entry_address(): uintptr = symbol_address("boot_entry")
[section(".drop"), keep] private val removed: uint8[4] = {68, 82, 79, 80}
"""

EXTERNAL = """ENTRY(boot_entry)
INCLUDE addresses.ld
SECTIONS {
    .text base : { *(.boot) *(.text .text.*) }
    .rodata : { KEEP(*(.meta)) *(.eh_frame) }
    .data : { *(.data .data.* .got .got.*) }
    .stack (NOLOAD) : { stack_bottom = .; . += 65536; stack_top = .; }
    /DISCARD/ : { *(.drop) }
}
"""


def verify(compiler, lakers, directory):
    env = dict(os.environ, JVAV_COMPILER=str(compiler))

    def run(*args, error=None):
        result = subprocess.run(args, cwd=directory, env=env, text=True, capture_output=True)
        if error is not None:
            assert result.returncode > 0 and error in result.stderr, result
        else:
            assert result.returncode == 0, result.stderr
        return result.stdout.strip()

    def build():
        return Path(run(lakers, "build", "--release"))

    def entry(path):
        return struct.unpack_from("<Q", path.read_bytes(), 24)[0]

    def load_segments(image):
        offset = struct.unpack_from("<Q", image, 32)[0]
        size, count = struct.unpack_from("<HH", image, 54)
        headers = [struct.unpack_from("<II6Q", image, offset + size * i) for i in range(count)]
        return [header for header in headers if header[0] == 1]

    def check(path, machine, base):
        image = path.read_bytes()
        assert image[:6] == b"\x7fELF\x02\x01"
        assert struct.unpack_from("<H", image, 18)[0] == machine
        assert entry(path) == base
        loads = load_segments(image)
        assert [header[1] for header in loads] == [5, 4, 6], loads
        for i, (_, _, _, virtual, physical, _, _, _) in enumerate(loads):
            assert virtual == base + i * 4096 and physical == 0x200000 + i * 4096, loads
        assert image[loads[1][2]:loads[1][2] + 4] == b"JVAV" and b"DROP" not in image
        assert loads[2][5] < 4096 and loads[2][6] == 0x12000
        symbols = {name: int(value, 16) for value, kind, name in (line.split() for line in run("llvm-nm", "--defined-only", path).splitlines())}
        assert symbols["boot_entry"] == base and "_start" not in symbols
        assert symbols["bss_start"] == symbols["zero"] == base + 0x3000
        assert symbols["bss_end"] == symbols["zero"] + 4
        assert symbols["stack_bottom"] == base + 0x4000 and symbols["stack_top"] == base + 0x14000

    script = directory / "build.jvav"
    script.write_text(BUILD)
    (directory / "src").mkdir()
    source = directory / "src/main.jvav"
    source.write_text(SOURCE)
    metadata = json.loads(run(lakers, "metadata", "--json", "--release"))
    assert "KEEP(*(.meta))" in metadata["native"]["layout"]
    check(build(), 62, 0xffffffff80000000)
    direct = directory / "kernel.elf"
    run(compiler, "--project", directory, "--release", "-O2", "-o", direct)
    check(direct, 62, 0xffffffff80000000)
    arm = BUILD.replace("x86_64", "aarch64").replace("kernel_model", "small_model")
    script.write_text(arm)
    check(build(), 183, 0xffffffff80000000)
    script.write_text(arm.replace("80000000", "81000000"))
    check(build(), 183, 0xffffffff81000000)

    # Automatic program headers and explicit addresses on an individual section.
    script.write_text("""import std.build
import std.build.link
fun build(context: build_context) {
    context.application("kernel") {
        target = x86_64
        environment = freestanding
        layout {
            entry = "boot_entry"
            address = 0x400000
            section(".text", align: 4096) {
                keep(".boot")
                include(".text", ".text.*")
            }
            section(".rodata", align: 4096) { include(".rodata", ".rodata.*", ".eh_frame") }
            section(".data", align: 4096) { include(".data", ".data.*", ".got", ".got.*") }
            align(4096)
            symbol("begin_reservation")
            section(".stack", address: 0x408000, load_address: 0x808000, noload: true) {
                symbol("stack_bottom")
                reserve(65536)
                symbol("stack_top")
            }
            discard_sections(".drop")
        }
    }
}
""")
    image = build().read_bytes()
    assert struct.unpack_from("<Q", image, 24)[0] == 0x400000
    loads = load_segments(image)
    assert [header[1] for header in loads[:3]] == [5, 4, 6], loads
    assert any(h[1] == 6 and h[3:5] == (0x408000, 0x808000) for h in loads)

    # The same product can switch to a relative external script. Both its
    # own contents and those of an included file can change independently.
    prefix = BUILD.split("    kernel.layout")[0].replace("kernel_model", "small_model")
    script.write_text(prefix + '    kernel.linker_script = "scripts/kernel.ld"\n    return kernel\n}\n')
    (directory / "scripts").mkdir()
    linker = directory / "scripts/kernel.ld"
    included = directory / "scripts/addresses.ld"
    included.write_text("base = 0x300000;\n")
    linker.write_text(EXTERNAL)
    assert entry(build()) == 0x300000
    included.write_text("base = 0x400000;\n")
    assert entry(build()) == 0x400000
    linker.write_text(EXTERNAL.replace(".text base", ".text 0x500000"))
    binary = build()
    assert entry(binary) == 0x500000
    previous = binary.read_bytes()
    linker.write_text(EXTERNAL.replace("boot_entry", "missing_entry"))
    run(lakers, "build", "--release", error="missing_entry")
    assert binary.read_bytes() == previous

    for invalid, message in [
        (BUILD.replace("align: 4096", "align: 3"), "power of two"),
        (BUILD.replace("execute: true", "write: true, execute: true"), "writable executable"),
        (BUILD.replace('symbol("bss_end")', 'symbol("bss_start")'), "duplicate symbol"),
        (BUILD.replace('keep(".meta")', 'keep(".meta)")'), "invalid input section"),
        (BUILD.replace("    return kernel", '    kernel.linker_script = "scripts/kernel.ld"\n    return kernel'), "layout / linker_script"),
    ]:
        script.write_text(invalid)
        run(lakers, "build", "--release", error=message)

    run(compiler, "--locale", "en", "--target", "x86_64_linux", "--linker-script", linker, source, "-o", direct, error="layout")
    run(compiler, "--locale", "en", "--target", "x86_64_freestanding", "--linker-script", "absent.ld", source, "-o", direct, error="absent.ld")
    source.write_text('import std.link\n[export] fun bad(): uintptr = symbol_address("")\n')
    run(compiler, "--locale", "en", "--target", "x86_64_freestanding", "-c", source, "-o", direct, error="constant linker symbol")

    # Without a layout the existing external _start contract remains in effect.
    script.write_text(prefix + "    return kernel\n}\n")
    source.write_text('[export("_start")] private fun boot() { while (true) {} }\n')
    assert entry(build()) != 0


if __name__ == "__main__":
    if len(sys.argv) != 3 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba path/to/lakers, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(tmp))
