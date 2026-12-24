"""Exercise product settings with an LLVM-enabled Mamba, Lakers and llvm-objdump."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


BUILD = """import std.build
fun build(context: build_context): project {
    val kernel = executable("kernel")
    kernel.target = x86_64
    kernel.environment = freestanding
    kernel.red_zone = false
    kernel.simd = false
    kernel.code_model = kernel_model
    return kernel
}
"""

SOURCE = """#if !target.freestanding || target.hosted || !target.provider
#error "wrong runtime"
#endif
#if target.x86_64
[export] fun x86(): int = 1
#else
[export] fun arm(): int = 2
#endif

[export] fun buffer(index: int): int {
    var items: int[16] = {}
    items[index & 15] = index
    return items[1]
}

[export("_start")] private fun boot() {
    while (true) {}
}
"""


def verify(compiler, lakers, directory):
    env = dict(os.environ, JVAV_COMPILER=str(compiler))

    def run(*args):
        return subprocess.check_output(args, cwd=directory, env=env, text=True).strip()

    def build(*args):
        return Path(run(lakers, "build", "--release", *args))

    script = directory / "build.jvav"
    script.write_text(BUILD)
    (directory / "src").mkdir()
    main = directory / "src/main.jvav"
    main.write_text(SOURCE)
    metadata = json.loads(run(lakers, "metadata", "--json"))
    assert metadata["native"] == dict(target="x86_64_freestanding", redZone=False, simd=False, codeModel="kernel")
    binary = build()
    elf = binary.read_bytes()
    assert elf[:4] == b"\x7fELF" and elf[18:20] == b"\x3e\0"
    assert int.from_bytes(elf[24:32], "little") != 0
    asm = run("llvm-objdump", "-d", "--no-show-raw-insn", binary)
    assert "<x86>" in asm and "<_start>" in asm and not re.search(r"%[xyz]mm", asm)
    ir = build("--emit", "llvm").read_text()
    assert '!"Code Model", i32 2' in ir and "noredzone" in ir and "noimplicitfloat" in ir
    assert build("--emit", "llvm").read_text() == ir

    # Rebuild the same product after changing just one switch at a time.
    script.write_text(BUILD.replace("red_zone = false", "red_zone = true"))
    ir = build("--emit", "llvm").read_text()
    assert "noredzone" not in ir and "noimplicitfloat" in ir
    script.write_text(BUILD.replace("simd = false", "simd = true"))
    ir = build("--emit", "llvm").read_text()
    assert "noredzone" in ir and "noimplicitfloat" not in ir

    arm = BUILD.replace("x86_64", "aarch64")
    script.write_text(arm)
    result = subprocess.run([lakers, "build", "--release"], cwd=directory, env=env, capture_output=True)
    assert result.returncode > 0 and binary.read_bytes() == elf
    script.write_text(arm.replace("kernel_model", "small_model"))
    image = build()
    assert image.read_bytes()[18:20] == b"\xb7\0"
    asm = run("llvm-objdump", "-d", "--no-show-raw-insn", image)
    assert "<arm>" in asm and "<_start>" in asm
    instructions = "\n".join(line for line in asm.splitlines() if re.match(r"^\s*[0-9a-f]+:", line))
    assert instructions and not re.search(r"\b[qdsv]\d+\b", instructions), instructions
    main.write_text("fun add(x: double, y: double): double = x + y\n")
    for arch in ("x86_64", "aarch64"):
        result = subprocess.run([compiler, "--locale", "en", "-c", "--target", arch + "_freestanding", "--no-simd", main], cwd=directory, capture_output=True)
        assert result.returncode > 0 and b"SIMD disabled" in result.stderr, result

    script.write_text('import std.build\nconsteval fun build(context: build_context): library = library("old")\n')
    metadata = json.loads(run(lakers, "metadata", "--json"))
    assert metadata["name"] == "old" and "native" not in metadata

    script.write_text("""import std.build
fun build(context: build_context) {
    context.library("board") {
        target = aarch64
        environment = freestanding
        simd = false
    }
    context.executable("pc") {
        target = x86_64
        environment = freestanding
        red_zone = false
        code_model = kernel_model
    }
}
""")
    for product in ("board", "pc"):
        sources = directory / product / "src"
        sources.mkdir(parents=True)
        (sources / "main.jvav").write_text(SOURCE)
    board = json.loads(run(lakers, "metadata", "--json", "--product", "board"))
    pc = json.loads(run(lakers, "metadata", "--json", "--product", "pc"))
    assert board["native"] == dict(target="aarch64_freestanding", redZone=True, simd=False, codeModel="")
    assert pc["native"] == dict(target="x86_64_freestanding", redZone=False, simd=True, codeModel="kernel")


if __name__ == "__main__":
    if len(sys.argv) != 3 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba path/to/lakers, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(tmp))
