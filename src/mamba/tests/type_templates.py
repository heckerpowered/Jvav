"""Exercise type aliases and distinct templates across translation units."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


def verify(compiler, root):
    def check(*sources, error=None, llvm=False):
        paths = []
        for index, source in enumerate(sources):
            path = root / f"unit{index}.jvav"
            path.write_text(source + "\n", encoding="utf-8")
            paths.append(path)
        output = root / "module.ll"
        options = ["--emit-llvm", "-o", output] if llvm else []
        result = subprocess.run([compiler, "--locale", "en", *options, *paths], capture_output=True, text=True, timeout=60)
        log = result.stdout + result.stderr
        assert result.returncode == (1 if error else 0), (sources, log)
        if error:
            assert error in log and "std::get" not in log, (sources, log)
        if llvm:
            return output.read_text(encoding="utf-8")

    ports = """distinct port<T> = uint16
using io_port<T> = port<T>
using serial = io_port<uint8>
"""
    declarations = "namespace hardware\n" + ports
    user = """import hardware
fun width(p: port<uint8>): int = 8
fun width(p: port<uint32>): int = 32
fun raw<T>(p: port<T>): uint16 = p as uint16
fun make<T>(x: uint16): io_port<T> = port<T>(x)
fun read(p: serial): uint16 = raw(p)
fun first(): int = width(io_port<uint8>(0x3f8))
fun second(): int = width(make<uint32>(0x3f8))
"""
    check(declarations, user)
    ir = check(user, declarations, llvm=True)
    assert len(re.findall(r"^define .*@[^\n(]*width[^\n(]*\(i16\b", ir, re.M)) == 2, ir

    check("""struct box<T>(val item: T)
using wrap<T> = box<T>
using ptr<T>=T*
using op<T> = (T) -> T
using buffer<T, val N: int> = T[N]
fun make(): box<int> = wrap<int>(4)
fun invoke(cb: op<int>): int = cb(42)
fun take<T>(p: ptr<T>): T* = p
fun forward(p: int*): int* = take(p)
fun local() { var bytes: buffer<uint8, 4> = {} }
""")
    check("import std.collections\nusing list<T> = vector<T>\nfun empty(): vector<int> = list<int>()", llvm=True)
    check("using slot<T> = T* view\nfun bad(x: int*) { var p: slot<int> = x; p = null }", error="read-only")
    check("using slot<T> = T* view\nstruct box<T> { var p: slot<T> }\nfun bad(a: mut box<int>) { a.p = null }", error="read-only")
    check("""distinct address<T = int> = uintptr
distinct reg<val N: int> = uint32
distinct number<T> = T
fun make(): address<int> = address(3)
fun slot(): reg<4> = reg<4>(0)
fun value(): number<uint8> = number<uint8>(2)
""")
    check("""using cell<T> = T
using cell<bool> = uint8
distinct code<T> = uint32
distinct code<bool> = uint8
fun get(v: cell<bool>): uint8 = v
fun raw(v: code<bool>): uint8 = v as uint8
""")
    check(ports + "fun wrong(): port<int> = port<bool>(1)", error="incompatible nominal types")
    check(ports + "fun wrong() { val x: serial = io_port<uint32>(1) }", error="incompatible nominal types")
    check(ports + "using id<T> = T\nfun wrong(): id<port<int>> = port<bool>(1)", error="incompatible nominal types")
    check(ports + "fun wrong() = port<int, bool>(1)", error="port<T>")
    check(ports + "fun pick(p: serial) {}\nfun pick(p: port<uint8>) {}", error="duplicate declaration")
    check("using id<T> = T\nfun pick(x: id<int>) {}\nfun pick(x: int) {}", error="duplicate declaration")
    check("distinct reg<val N: int> = uint32\nfun bad(): reg<1> = reg<2>(1)", error="incompatible nominal types")
    check("distinct tag<T> = T\nfun bad(x: tag<bool>) {}", error="distinct requires")
    check("using small<T> = T[0..9]\nfun bad(): small<int> = 12", error="range small<int>")
    check("using a<T> = b<T>\nusing b<T> = a<T>\nfun bad(x: a<int>) {}", error="a<int>")


if __name__ == "__main__":
    if len(sys.argv) != 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba, with assertions enabled")
    with tempfile.TemporaryDirectory() as directory:
        verify(Path(sys.argv[1]).resolve(), Path(directory))
