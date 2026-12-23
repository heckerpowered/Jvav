"""Direct instruction statements using the bundled Jvav encoder, including LLVM-free builds."""

import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile


COMPILER = Path(sys.argv[1]).resolve()
ARM = Path(__file__).resolve().parents[3] / "stdlib/intrinsic/aarch64"
IMPORT = "import std.intrinsic.aarch64\n"


def compile_source(source, *options, error=None, locale="en", target="aarch64"):
    with tempfile.TemporaryDirectory() as directory:
        Path(directory, "main.jvav").write_text(source, encoding="utf-8")
        command = [COMPILER, "--locale", locale, "--emit-machine", target, "main.jvav", *options, "-o", "-"]
        result = subprocess.run(command, env=dict(os.environ, PATH=""), cwd=directory, capture_output=True, timeout=15)
        if error:
            message = result.stderr.decode()
            assert result.returncode == 1 and not result.stdout, result
            assert error in message and "main.jvav:" in message, message
        else:
            assert result.returncode == 0, result.stderr.decode()
        return result.stdout


def function(body):
    return IMPORT + "fun main(left: int64, right: int64): int64 {\n" + body + "\n}\n"


def encoding(body, words, *options):
    result = compile_source(function(body), *options)
    assert result == bytes.fromhex(words), (body, result.hex(), words)


encoding("add(x0, x0, x1); ret()", "0000018b c0035fd6")
encoding("add(\nx0, /* ignored */ x0, x1, lsl(3))\nret()", "000c018b c0035fd6")
encoding("cmp(x0, x1); b_ge(done); mov(x0, x1); label(done); ret()", "1f0001eb 4a000054 e00301aa c0035fd6")
encoding("b_eq(done); mov(x0, x1); label(done); ret()", "40000054 e00301aa c0035fd6")
encoding("label(again); sub(x0, x0, 1); cbnz(x0, again); ret()", "000400d1 e0ffffb5 c0035fd6")
encoding("mov(x16, x0); mov(x0, x16); ret()", "f00300aa e00310aa c0035fd6")
for immediate in ("08", "010", "0b1000", "0X8"):
    encoding(f"mov(x0, {immediate}); ret()", "000180d2 c0035fd6")
encoding("ldr(x0, [x0, 8]); ret()", "000440f9 c0035fd6")
encoding("ldr(x0, [fp, 010]); ret()", "a00740f9 c0035fd6")
encoding("cbz(x0, right); label(right); ret()", "200000b4 c0035fd6")
encoding("mov(x0, xzr); mov(w0, wzr); ret()", "e0031faa e0031f2a c0035fd6")
encoding("sub(sp, sp, 16); str(x30, [sp, 8]); ldr(x0, [sp, 8]); add(sp, sp, 16); ret()", "ff4300d1 fe0700f9 e00740f9 ff430091 c0035fd6")
encoding("mov(x0, sp); mov(sp, x0); ret(x29)", "e0030091 1f000091 a0035fd6")
encoding("br(lr)", "c0031fd6")
encoding("dmb(ish); isb(); ret()", "bf3b03d5 df3f03d5 c0035fd6")
encoding("mrs(x10, fpcr); msr(fpcr, x10); ret()", "0a443bd5 0a441bd5 c0035fd6")
encoding("and(w4, w3, 0x0f0f0f0f); and(x9, x9, 0xfffffffffeffffff); ret()", "64cc0012 29f96792 c0035fd6")
encoding("orr(w7, w1, 0x80000007); orr(x7, x5, 0xffff0000ffff0000); ret()", "270c0132 a73c10b2 c0035fd6")
encoding("casp(x0, x1, x2, x3, [x4]); ret()", "827c2048 c0035fd6", "--cpu-feature", "lse")

# A change to an explicit copy of the architecture must affect direct forms.
with tempfile.TemporaryDirectory() as folder:
    custom = Path(folder, "arm")
    shutil.copytree(ARM, custom)
    integer = custom / "integer.jvav"
    integer.write_text(integer.read_text().replace("0x8b000000", "0xcb000000"))
    encoding("add(x0, x0, x1); ret()", "000001cb c0035fd6", *sorted(custom.glob("*.jvav")))

# Value calls retain their typed operands, including shadowed physical names.
maximum = compile_source(function("cmp(left, right); return csel(left, right, 12)"))
assert maximum == compile_source(IMPORT + "fun main(x0: int64, x1: int64): int64 { cmp(x0, x1); return csel(x0, x1, 12) }")
compile_source(function("val a = {left, right}; cmp(a[0], a[1]); return csel(left, right, 12)"))
compile_source(function("isb(); return left + right"))
mixed = compile_source(function("cmp(x0, x1); b_ge(done); mov(x0, x1); label(done); return left"))
assert bytes.fromhex("1f0001eb 4a000054 e00301aa") in mixed, mixed.hex()
status = compile_source(function("unsafe { mrs(x9, fpsr); orr(x9, x9, 2); msr(fpsr, x9); isb() }; return left"), "--strict-asm")
assert bytes.fromhex("29443bd5 29017fb2 29441bd5 df3f03d5") in status, status.hex()
compile_source(IMPORT + "fun main(a: uint64, b: uint64): uint64 { return orr(a, b) }")
assert compile_source(IMPORT + "noreturn fun main() { label(loop); b(loop) }") == bytes.fromhex("00000014")
for body, error in (
    ("add(x0, w0, x1); ret()", "cannot encode"),
    ("add(xzr, x0, 1); ret()", "cannot encode"),
    ("ldr(x0, [xzr]); ret()", "cannot encode"),
    ("ldr(x0, [x0, 3]); ret()", "assertion failed"),
    ("orr(x9, x9, 5); ret()", "assertion failed"),
    ("orr(w9, w9, 0xffffffff); ret()", "assertion failed"),
    ("label(x0); ret()", "invalid label"),
    ("label(again); label(again); ret()", "invalid label"),
    ("b(missing); ret()", "invalid label"),
    ("casp(x0, x1, x2, x3, [x4]); ret()", "assertion failed"),
    ("add(x0,,x1); ret()", "operand list"),
):
    compile_source(function(body), error=error)
compile_source(IMPORT + "pure fun main() { nop() }", error="target instruction")
compile_source(IMPORT + "forceinline fun main() { ret() }", error="forceinline")
compile_source(IMPORT + "fun main(s: string): string { ret() }", error="scalar signature")
compile_source(IMPORT + "noreturn fun main() { ret() }", error="noreturn")
compile_source(function("b(missing); ret()"), error="标签", locale="zh-CN")
compile_source("import std.intrinsic.jvm\nfun main() { return_() }", error="does not match target")
compile_source("import std.intrinsic.aarch64\nimport std.intrinsic.x86_64\nfun main() { nop() }", error="multiple imported")
compile_source("fun main() { ret() }", error="undeclared function")
print("Direct encodings, custom declarations, ordinary value calls and diagnostics passed")

system = platform.system().lower()
cc = shutil.which("cc") or shutil.which("clang")
if system in ("darwin", "linux", "windows") and platform.machine().lower() in ("arm64", "aarch64") and cc:
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        src, obj, program = root / "wrap.jvav", root / "wrap.o", root / "wrap.exe"
        src.write_text(IMPORT + """
inline fun greater(a: int64, b: int64): int64 {
    cmp(x0, x1)
    b_ge(done)
    mov(x0, x1)
    label(done)
    ret()
}
fun keep(left: int64, right: int64): int64 {
    mov(x0, x1)
    mov(x1, 0)
    mov(x16, 0)
    return left - right
}
fun main(): int {
    isb()
    if (keep(greater(13, 5), 5) != 8) return 3
    if (greater(-7, 3) != 3) return 1
    if (greater(5, 1) != 5) return 2
    return 0
}
""")
        subprocess.run([COMPILER, "--emit-machine-object", "aarch64_" + system, src, "-o", obj], check=True, timeout=15)
        subprocess.run([cc, obj, "-o", program], check=True, timeout=30)
        subprocess.run([program], timeout=10, check=True)
        print("Native callers and branches passed on", system)
