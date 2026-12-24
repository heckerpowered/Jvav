"""Run with an LLVM-enabled Mamba targeting x86-64 ELF."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


def verify(compiler, directory):
    def compile_source(text, *, error=None, mode="--emit-llvm", level="-O0"):
        source = directory / "symbols.jvav"
        source.write_text(text + "\n", encoding="utf-8")
        output = directory / ("symbols.ll" if mode == "--emit-llvm" else "Symbols.class")
        target = ["--target", "x86_64_linux", level] if mode == "--emit-llvm" else []
        result = subprocess.run([compiler, "--locale", "en", *target, mode, source, "-o", output], text=True, capture_output=True)
        if error:
            assert result.returncode > 0 and error in result.stderr, (text, result)
            return
        assert result.returncode == 0, (text, result.stderr)
        return output.read_text(encoding="utf-8")

    program = """[section(".meta"), keep]
private val signature: uint8[4] = {74, 86, 65, 86}
[keep]
[section(".init.text")]
private fun start(): int = 7
[section(".unused")]
private fun unused(): int = 3
[export("boot_count")]
private var count: uint32 = 42
[export]
fun read_count(): uint32 = count
"""
    for level in ("-O0", "-O2"):
        ir = compile_source(program, level=level)
        assert re.search(r'internal .*\[4 x i8\] c"JVAV".*section ".meta"', ir), ir
        assert re.search(r'define internal .*section ".init.text"', ir), ir
        assert re.search(r'@boot_count = .*global i32 42', ir), ir
        assert re.search(r'define .*@read_count\(', ir), ir
        assert re.search(r'@llvm.used = appending global \[4 x ptr\]', ir), ir
        if level == "-O2":
            assert '".unused"' not in ir, ir

    mixed = compile_source("""extern "C" fun next_value(): int
[export] var dynamic: int = next_value()
[keep, section(".meta")] val signature: uint8[4] = {74, 86, 65, 86}
[export] var counter: int = 13
counter = 42
[export] var values: int[3] = {1, next_value(), 2}
""")
    assert 'c"JVAV", section ".meta"' in mixed, mixed
    assert re.search(r'@counter = .*global i32 13', mixed), mixed
    assert "store i32 42, ptr @counter" in mixed, mixed
    assert mixed.count("call i32 @next_value()") == 2, mixed
    assert re.search(r'@values = .*global \[3 x i32\] zeroinitializer', mixed), mixed

    shadowed = compile_source("annotation struct keep()\n[keep] fun ordinary(): int = 0")
    assert "@llvm.used" not in shadowed, shadowed
    for attr in ("section", "section(3)", 'section("")', "keep(1)", 'export("")', 'export("a", "b")'):
        compile_source(f"[{attr}] fun f(): int = 0", error="nonempty UTF-8 string literal")
    compile_source("[keep, keep] fun f(): int = 0", error="duplicate native symbol attribute")
    compile_source("[keep] struct item(val x: int)", error="top-level runtime")
    compile_source("[keep] fun identity<T>(x: T): T = x", error="top-level runtime")
    compile_source("[keep] consteval fun f(): int = 1", error="top-level runtime")
    compile_source('[keep] extern "C" fun imported(): int', error="top-level runtime")
    compile_source('[export("same")] fun f(): int = 0\n[export("same")] var x = 1', error="conflicts with another symbol")
    compile_source("[keep] fun f(): int = 0", mode="--emit-jvm", error="native LLVM backend")


if __name__ == "__main__":
    if len(sys.argv) != 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp))
