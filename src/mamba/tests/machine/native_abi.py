"""Check native C calls, literal storage and register operands. Only run ordinary host code."""

import argparse
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile


def compile_source(source, *options, output="test.o", error=None):
    path = root / "test.jvav"
    path.write_text(source, encoding="utf-8")
    dest = root / output
    mode = "--emit-llvm" if dest.suffix == ".ll" else "-c"
    result = subprocess.run([compiler, "--locale", "en", mode, *options, path, "-o", dest],
                            capture_output=True, text=True, timeout=30)
    if error:
        assert result.returncode == 1 and error in result.stderr, result
    else:
        assert result.returncode == 0, result
    return result.stderr


program = r"""
struct mixed {
    val x: double
    val y: int
}
struct triple {
    val x: double
    val y: double
    val z: double
}
struct pair {
    val a: int64
    val b: int64
}
extern "C" {
    fun narrow(x: int8, y: uint16): int8
    fun texts(s: const char*, u: const char16*, w: const char32*): int
    fun arguments(n: int, ...): int
    fun blend(p: mixed): mixed
    fun rotate(p: triple): triple
    fun many(a: int, b: int, c: int, d: int, e: int, p: pair, f: int): int64
}
fun main(): int {
    val x = narrow(-7, 60000)
    if (x != -127) return 1
    unsafe {
        if (texts(c"abc\n", cu"你好", cU"🙂") != 1) return 2
        if (arguments(4, x, (uint16)60000, true, 2.5) != 1) return 3
    }
    val m = blend(mixed(3.5, 4))
    if (m.x != 4.5 || m.y != 6) return 4
    val t = rotate(triple(1.25, 2.25, 3.25))
    if (t.x != 3.25 || t.y != 1.25 || t.z != 2.25) return 5
    if (many(1,2,3,4,5,pair(6,7),8) != 36) return 6
    return 0
}
"""

native = r"""
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
int8_t narrow(int8_t x, uint16_t y) { return x == -7 && y == 60000 ? -127 : 1; }
int texts(const char *s, const uint16_t *u, const uint32_t *w) {
    return !strcmp(s, "abc\n") && u[0] == 0x4f60 && u[1] == 0x597d && !u[2] &&
           w[0] == 0x1f642 && !w[1];
}
int arguments(int n, ...) {
    va_list args;
    va_start(args, n);
    int ok = n == 4 && va_arg(args, int) == -127 && va_arg(args, int) == 60000 &&
             va_arg(args, int) == 1 && va_arg(args, double) == 2.5;
    va_end(args);
    return ok;
}
struct mixed { double x; int y; };
struct triple { double x, y, z; };
struct pair { int64_t a, b; };
struct mixed blend(struct mixed p) { return (struct mixed){p.x + 1, p.y + 2}; }
struct triple rotate(struct triple p) { return (struct triple){p.z, p.x, p.y}; }
int64_t many(int a, int b, int c, int d, int e, struct pair p, int f) {
    return a + b + c + d + e + p.a + p.b + f;
}
"""


def check_abi():
    for arch in ("aarch64", "x86_64"):
        for system in ("linux", "darwin", "windows"):
            target = arch + "_" + system
            compile_source(program, "--target", target, output="abi.ll")
            ir = (root / "abi.ll").read_text()
            assert "private unnamed_addr constant" in ir and "@arguments(i32, ...)" in ir, target
            if arch == "aarch64":
                assert "@rotate([3 x double]" in ir, target
            elif system == "windows":
                assert "void @blend(ptr sret(" in ir, target
            else:
                assert "@blend(double, i32)" in ir and "byval({ i64, i64 })" in ir, target
            compile_source(program, "-O2", "--target", target)
    imported = 'extern "system" import "kernel32.dll!GetCurrentThreadId" fun tid(): uint32'
    compile_source(imported + "\nfun main(): uint32 { return tid() }", "--target", "x86_64_windows")
    assert b"__imp_GetCurrentThreadId" in (root / "test.o").read_bytes()
    for library in ("host.exe", "host.sys", "host.lib"):
        source = imported.replace("kernel32.dll", library) + "\nfun main(): uint32 { return tid() }"
        compile_source(source, "--target", "x86_64_windows")
        image = (root / "test.o").read_bytes()
        assert b"/DEFAULTLIB:host.lib" in image
        assert (b"__imp_GetCurrentThreadId" in image) == (library != "host.lib")


def check_assembly():
    intel = "import std.intrinsic.x86_64\n"
    raw = intel + "fun sample(): uint64 { mov(rax, cr4); ret() }"
    args = ("--target", "x86_64_linux")
    assert "warning: privileged instruction" in compile_source(raw, *args)
    compile_source(raw, *args, "--strict-asm", error="privileged instruction")
    compile_source(raw.replace("cr4", "rcx"), *args, "--strict-asm", error="raw native instructions")
    compile_source(raw.replace("fun", "unsafe naked fun"), *args, "--strict-asm")
    compile_source(intel + "unsafe naked fun wrong(): int { return 1 }", *args, error="complete native")
    compile_source(intel + "fun wrong(x: int) { mov(reg(x), x) }", *args, error="writable local")
    compile_source(intel + "fun wrong(x: uint64) { mov(cr4, x) }", *args, error="privileged instruction")
    bound = intel + "unsafe inline fun write(x: uint64) { unsafe { mov(cr4, x) } }"
    for system, encoding in (("windows", "0f22e1"), ("linux", "0f22e7")):
        compile_source(bound, "--strict-asm", "-O2", "--target", "x86_64_" + system)
        assert bytes.fromhex(encoding) in (root / "test.o").read_bytes()


def check_host():
    cc = shutil.which("cc") or shutil.which("clang")
    if not cc:
        return
    host = platform.machine().lower()
    if host in ("arm64", "aarch64"):
        arch, addition = "aarch64", "add(reg(out), out, x)"
    elif host in ("amd64", "x86_64"):
        arch, addition = "x86_64", "add(reg(out), x)"
    else:
        return
    ordinary = f"""import std.intrinsic.{arch}
fun twice(x: int): int {{
    var out: int = 0
    mov(reg(out), x)
    {addition}
    return out
}}
fun main(): int {{ return twice(21) - 42 }}
"""
    (root / "native.c").write_text(native)
    for source in (ordinary, program):
        compile_source(source, "--strict-asm", "-O2", output="host.o")
        executable = root / "host.exe"
        subprocess.run([cc, root / "native.c", root / "host.o", "-o", executable], check=True, timeout=30)
        subprocess.run([executable], check=True, timeout=10)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
compiler = parser.parse_args().compiler.resolve()
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    check_abi()
    check_assembly()
    compile_source('extern "C" fun f(n: int, ...): int\nfun main(): int { return f(2, 1, 2) }',
                   error="explicit unsafe")
    compile_source(r'val s = c"x\0y"', error="embedded zero")
    compile_source("fun f() { val s = c\"a\"; unsafe { s[0] = 'x' } }", error="read-only")
    check_host()
