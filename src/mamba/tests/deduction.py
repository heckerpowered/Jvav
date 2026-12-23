"""Run with the compiler path and optionally --emit-llvm to check result lowering."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


compiler = Path(sys.argv[1]).resolve()


def compile_sources(*files, diagnostic=None, ir=None):
    paths = []
    for i, text in enumerate(files):
        path = root / f"case{i}.jvav"
        path.write_text(text + "\n", encoding="utf-8")
        paths.append(path)
    options = ["--emit-llvm", "-o", ir] if ir else []
    run = subprocess.run([compiler, "--locale", "en", *options, *paths], capture_output=True, text=True, timeout=30)
    output = run.stdout + run.stderr
    if diagnostic is None:
        assert run.returncode == 0, (files, output)
    else:
        assert run.returncode == 1 and diagnostic in output, (files, run.returncode, output)
    return output


program = """
fun run(): int = foo(42, "abc", false) + one() + mixed(b: 3, a: 4)
fun sink() {}
fun ping() = sink()
fun explicit_void(): void = ping()
fun foo(a, b, c) { return 1 }
fun one() = 1
fun mixed(a, b: int) = a + b
fun first(a, b) = a
fun rec(n: int) {
    if (n <= 1) return 1
    return n * rec(n - 1)
}
fun held(): bool = first(false, 5)
fun value(): int = first(b: "x", a: 42)
fun common(s: bool, a: uint32, b: int) {
    if (s) return a
    return b
}
fun reversed(s: bool, a: uint32, b: int) {
    if (s) return b
    return a
}
fun widened(s: bool, a: uint32, b: int): bitint(33) = common(s, a, b) + reversed(s, a, b)
fun floating(i: int, a: uint32, b: int, c: double) {
    if (i == 1) return a
    if (i == 2) return b
    return c
}
fun earliest(i: int, a: uint32, b: int, c: double) {
    if (i == 1) return c
    if (i == 2) return a
    return b
}
fun calc(x) = square(id(x)) + square(x)
fun id(x) = x
fun square(x) = x * x
fun use(): int = calc(3) + rec(4)
fun last<T>(a, b: T) = b
fun known(): int = last<int>("any", 42)
fun apply(f: (int) -> int) = f(3)
fun address() = apply(inc)
fun inc(x: int) = x + 1
constexpr fun when_true(v) = v
fun choose(x) {
    val n = inc(x)
    if constexpr (when_true(true)) return n
    else return "unused"
}
fun selected(): int = choose(2)
constexpr fun predicate(x): bool = x
fun select_value(x) {
    if constexpr (predicate(true)) return x
    else return "unused"
}
fun selected_value(): int = select_value(3)
"""


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    ir = root / "test.ll" if "--emit-llvm" in sys.argv else None
    compile_sources(program, ir=ir)
    if ir:
        result = ir.read_text()
        for name in ("common", "reversed"):
            assert f"define i33 @{name}(" in result
        for name in ("floating", "earliest"):
            assert f"define double @{name}(" in result
        for wrapper, callee in (("ping", "sink"), ("explicit_void", "ping")):
            body = re.search(rf"define void @{wrapper}\(\).*?\n}}", result, re.S)[0]
            assert body.count(f"call void @{callee}(") == 1 and "ret void" in body, body

    user = "namespace a\nimport b\nfun use(): int = answer() + 1"
    middle = "namespace b\nimport c\nfun answer() = seed"
    origin = "namespace c\nconstexpr val seed = start()\nconstexpr fun start() = 7"
    compile_sources(user, middle, origin)
    compile_sources(origin, middle, user)
    compile_sources("namespace a\nimport b\nfun test(): bool = first(b: 1, a: true)", "namespace b\nfun first(a, b) = a")

    output = compile_sources('fun f(c: bool) { if (c) return 1\n return "no" }', diagnostic="cannot deduce a common return type")
    assert "this return has type int" in output, output
    compile_sources("fun f(c: bool) { if (c) return\n return 1 }", diagnostic="cannot deduce a common return type")
    compile_sources("fun f(x: int64, c: bool) { if (c) return x\n return 1.0 }", diagnostic="cannot prove the int64 value is exactly representable")
    compile_sources("fun f(x: int64) { if (x >= 0 && x <= 9007199254740992) return x\n return 1.0 }\nfun use(): double = f(42)")
    compile_sources("distinct depth = int\nfun f(c: bool, x: depth) { if (c) return x\n return 1 }", diagnostic="cannot deduce a common return type")
    compile_sources("fun f(c: bool) { if (c) return 1 }", diagnostic="not all paths")
    compile_sources("fun loop(x) = loop(x)\nfun use() = loop(1)", diagnostic="recursive call")
    compile_sources("fun a() = b()\nfun b() = a()", diagnostic="recursive call")
    compile_sources("fun bad(): void = 1", diagnostic="a void function cannot return a value")
    compile_sources("fun bad(): bool = 1", diagnostic="expected bool for the return value")
    compile_sources('extern "C" fun add(x): int', diagnostic="expected ':' after the parameter name")
