"""Check native C calls, literal storage and register operands. Only run ordinary host code."""

import argparse
import json
import os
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
    fun texts(s: view char*, u: view char16*, w: view char32*): int
    fun arguments(n: int, ...): int
    fun blend(p: mixed): mixed
    fun rotate(p: triple): triple
    fun many(a: int, b: int, c: int, d: int, e: int, p: pair, f: int): int64
    fun component(ref data: triple, index: int): ref double ensures result from data
    fun select_triple(ref data: triple, key: pair): ref triple ensures result from data
    fun update_mixed(mut ref data: mixed, value: mixed): mut ref mixed ensures result from data
}
fun main(): int {
    val x = narrow(-7, 60000)
    if (x != -127) return 1
    unsafe {
        if (texts(c"abc\n", cu"你好", cU"🙂") != 1) return 2
        if (arguments(4, x, 60000 as uint16, true, 2.5) != 1) return 3
    }
    val m = blend(mixed(3.5, 4))
    if (m.x != 4.5 || m.y != 6) return 4
    val t = rotate(triple(1.25, 2.25, 3.25))
    if (t.x != 3.25 || t.y != 1.25 || t.z != 2.25) return 5
    if (many(1,2,3,4,5,pair(6,7),8) != 36) return 6
    ref y = component(ref t, 1)
    if (y != 1.25) return 7
    ref selected = select_triple(ref t, pair(6, 7))
    if (selected.x != t.x || selected.z != t.z) return 8
    var destination = mixed(1.0, 2)
    mut ref current = update_mixed(ref destination, m)
    if (current.x != m.x || destination.y != m.y) return 9
    current = mixed(7.0, 42)
    if (destination.x != 7.0 || destination.y != 42) return 10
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
const double *component(const struct triple *data, int index) { return index ? &data->y : &data->x; }
const struct triple *select_triple(const struct triple *data, struct pair key) {
    static const struct triple fallback = {0};
    return key.a == 6 && key.b == 7 ? data : &fallback;
}
struct mixed *update_mixed(struct mixed *data, struct mixed value) {
    *data = value;
    return data;
}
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
            for name in ("component", "select_triple", "update_mixed"):
                assert "ptr @" + name + "(ptr, " in ir, (target, name)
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
    mixed = intel + "fun sample(x: uint64): uint64 { mov(rax, rcx); return x }"
    compile_source(mixed, *args)
    compile_source(mixed, *args, "--strict-asm", error="raw native instructions")
    compile_source(mixed.replace("mov(rax, rcx)", "unsafe { mov(rax, rcx) }"), *args, "--strict-asm")
    compile_source(intel + "unsafe naked fun wrong(): int { return 1 }", *args, error="complete native")
    compile_source(intel + "fun wrong(x: int) { mov(register_of(x), x) }", *args, error="writable local")
    compile_source(intel + "fun wrong(x: uint64) { mov(cr4, x) }", *args, error="privileged instruction")
    bound = intel + "unsafe inline fun write(x: uint64) { unsafe { mov(cr4, x) } }"
    for system, encoding in (("windows", "0f22e1"), ("linux", "0f22e7")):
        compile_source(bound, "--strict-asm", "-O2", "--target", "x86_64_" + system)
        assert bytes.fromhex(encoding) in (root / "test.o").read_bytes()


def check_runtime_identity(cc):
    # Hide the library's type symbols so the two images cannot share tag addresses.
    # Only the application sees the concrete implementations of Source.
    system = platform.system()
    if system not in ("Darwin", "Linux"):
        return
    for package in ("library", "shared", "consumer"):
        (root / package / "src").mkdir(parents=True)
    (root / "library/build.jvav").write_text("""import std.build
fun build(context: build_context): project = project("identity", "0.1.0")
""")
    shared = """namespace identity
struct Token<val N: double>(val value: int)
interface Source<out T, val N: int> {
    fun value(): T
    fun code(): int = N
}
class Base(val n: int) { virtual fun read(): int = n }
"""
    for package in ("library", "shared"):
        (root / package / "src/types.jvav").write_text(shared)
    (root / "library/src/receiver.jvav").write_text("""import identity
fun read_object(p: void*): int {
    unsafe {
        val item = p as object*
        if ((*item) is Token<1.0000002>) return 1
        if ((*item) is Token<1.0000001>) {
            if ((((*item) as? Token<1.0000001>)?.value ?: 0) != 42) return 3
            return ((*item) as Token<1.0000001>).value
        }
        if ((*item) is Base) return ((*item) as Base).read()
        if ((*item) is Source<int, 3>) return 4
        if ((*item) !is Source<int, 2>) return 2
        val s = (*item) as Source<int, 2>
        return s.value() + s.code()
    }
}
noexcept fun inspect(p: void*): int = (try? read_object(p)) ?: 7
""")
    (root / "consumer/src/driver.jvav").write_text("""import identity
extern "C" fun inspect(p: void*): int
class Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
struct V(val n: int) : Source<int, 2> { override fun value(): int = n }
class C(val n: int) : Source<int, 2> {
    override fun value(): int = n
    override fun code(): int = 4
}
fun main(): int {
    var a: object = Token<1.0000001>(42)
    var b: object = V(40)
    var c: object = C(38)
    var d: object = Derived(41)
    unsafe {
        val r = inspect(&a as void*)
        if (inspect(&b as void*) != r) return 5
        if (inspect(&c as void*) != r) return 6
        if (inspect(&d as void*) != r) return 8
        return r
    }
}
""")

    def run(*args):
        subprocess.run(args, cwd=root, timeout=30, check=True)

    run(compiler, "--project", "library", "-c", "-o", "receiver.o")
    if system == "Darwin":
        library = "libidentity.dylib"
        run(cc, "-dynamiclib", "receiver.o", "-Wl,-exported_symbol,_inspect", "-o", library, "-Wl,-install_name,@executable_path/" + library)
    else:
        library = "libidentity.so"
        (root / "exports").write_text("{ global: inspect; local: *; };")
        run(cc, "-shared", "receiver.o", "-Wl,--version-script=exports", "-o", library)
    for package, expected in (("identity", 42), ("different", 2)):
        dependency = {"name": package, "root": str(root / "shared"), "dependencies": []}
        (root / "plan.json").write_text(json.dumps({"version": 1, "packages": [dependency]}))
        run(compiler, "--project", "consumer", "--sources-only", "--dependency-plan", "plan.json", "-c", "-O2", "-o", "consumer.o")
        run(cc, "consumer.o", library, "-o", "inspect")
        result = subprocess.run([root / "inspect"], cwd=root, timeout=10)
        assert result.returncode == expected, (package, result.returncode)


def check_imported_references(cc):
    system = platform.system()
    if system not in ("Darwin", "Linux"):
        return
    library = "libjvav_reference_fixture." + ("dylib" if system == "Darwin" else "so")
    lookup = "DYLD_LIBRARY_PATH" if system == "Darwin" else "LD_LIBRARY_PATH"
    (root / "borrow.c").write_text("""
struct record { int value; };
const struct record *read_record(const struct record *data) { return data; }
signed char *select_byte(signed char *data) { return data; }
""")
    flags = ["-dynamiclib"] if system == "Darwin" else ["-shared", "-fPIC"]
    subprocess.run([cc, *flags, "borrow.c", "-o", library], cwd=root, check=True, timeout=30)
    source = """
struct record(var value: int)
extern "C" dynamic import? "fixture!read_record"
fun snapshot(ref data: record): ref record ensures result from data
extern "C" dynamic import "fixture!select_byte"
fun choose(mut ref data: int8): mut ref int8 ensures result from data
extern "C" dynamic import "fixture!absent"
fun missing(ref data: record): ref record ensures result from data else fallback
fun fallback(ref data: record): ref record { return ref data }

fun main(): int {
    var item = record(40)
    val before = snapshot?.(ref item) ?: return 1
    ref live = missing(ref item)
    item.value = 41
    if (live.value != 41 || before.value != 40) return 2
    var n: int8 = 0
    mut ref b = choose(ref n)
    b = 42
    return n == 42 ? 0 : 3
}
""".replace("fixture!", library + "!")
    for mode in ("-O0", "-O2"):
        compile_source(source, mode, output="borrow.o")
        libs = [] if system == "Darwin" else ["-ldl"]
        subprocess.run([cc, "borrow.o", *libs, "-o", "borrow"], cwd=root, check=True, timeout=30)
        subprocess.run([root / "borrow"], cwd=root, env={**os.environ, lookup: str(root)}, check=True, timeout=10)


def check_host():
    cc = shutil.which("cc") or shutil.which("clang")
    if not cc:
        return
    check_runtime_identity(cc)
    check_imported_references(cc)
    host = platform.machine().lower()
    if host in ("arm64", "aarch64"):
        arch, addition = "aarch64", "add(register_of(out), out, x)"
    elif host in ("amd64", "x86_64"):
        arch, addition = "x86_64", "add(register_of(out), x)"
    else:
        return
    ordinary = f"""import std.intrinsic.{arch}
fun twice(x: int): int {{
    var out: int = 0
    mov(register_of(out), x)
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
