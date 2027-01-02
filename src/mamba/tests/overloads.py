"""Exercise ordinary overload resolution. Add --emit-llvm to check distinct linkage."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


compiler = Path(sys.argv[1]).resolve()


def check(*sources, error=None, options=(), status=0):
    paths = []
    for i, text in enumerate(sources):
        path = root / f"source{i}.jvav"
        path.write_text(text + "\n", encoding="utf-8")
        paths.append(path)
    result = subprocess.run([compiler, "--locale", "en", *options, *paths], capture_output=True, text=True, timeout=30)
    output = result.stdout + result.stderr
    assert result.returncode == (1 if error else status), (result.returncode, sources, output)
    if error:
        assert error in output, (error, sources, output)
    return output


def emit(text):
    path = root / "test.ll"
    check(text, options=["--emit-llvm", "-o", path])
    return path.read_text(encoding="utf-8")


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    enums = """enum Kind { camera, can }
enum Mode { camera, manual }
fun select(k: Kind): int = 1
fun select(m: Mode): int = 2
"""
    check(enums + """
fun current(): Kind = .camera
fun accept(k: Kind): bool = k == .can
fun demo(): int {
    var k: Kind = .camera
    k = .can
    if (accept(.can)) return select(.manual)
    return select(k: .camera)
}""")
    check(enums + "fun demo() = select(.camera)", error="Cannot determine the enum type")
    check(enums + "fun demo() = .camera", error="Cannot determine the enum type")
    check(enums + "fun demo(): Kind = .manual", error="has no member 'manual'")
    optional_receiver = enums + """
struct Adapter {
    fun support(feature: Kind): bool? = feature == .camera
    fun choose(k: Kind): int = 1
    fun choose(m: Mode): int = 2
}
fun Adapter.accept(feature: Kind): bool = feature == .can
fun first(): Adapter? = null
"""
    check(optional_receiver + """
fun test(): bool = first().support(.camera) ?: false
fun safe(): bool = first()?.support(feature: .can) ?: false
fun extension(a: Adapter?): bool = a.accept(.can)
fun chosen(a: Adapter?): int = a.choose(.manual)
struct Callbacks { val apply: (Kind) -> bool }
fun invoke(c: Callbacks?): bool = c.apply(.camera)
""")
    check(optional_receiver + "fun demo(a: Adapter?): int = a.choose(.camera)", error="Cannot determine the enum type")
    check(optional_receiver + "fun demo(a: Adapter?): bool? = a.support(.manual)", error="has no member 'manual'")

    # Both forward and apparently resolved calls must see all declarations.
    narrow = "fun pick(x: int) = true"
    wide = "fun pick(x: int64) = 42"
    calls = """fun narrow(): bool = pick(1)
fun wide(x: int64): int = pick(x)
fun zero(): double = pick()
fun pick() = 0.5"""
    check(f"{wide}\n{calls}\n{narrow}")
    check(f"{narrow}\n{calls}\n{wide}")
    check(f"{calls}\n{wide}\n{narrow}")
    check("namespace app\nimport lib\n" + calls.replace("fun pick() = 0.5", ""),
          "namespace lib\n" + wide, "namespace lib\n" + narrow + "\nfun pick() = 0.5")
    check("namespace app\nfun use(): bool = lib.pick(3)", "namespace lib\n" + wide, "namespace lib\n" + narrow)
    check("namespace app\nimport left\nimport right\nfun use() = pick(1)", "namespace left\n" + narrow,
          "namespace right\n" + wide, error="ambiguous name 'pick'")
    check(f"private {wide}\nprivate {narrow}\nfun use(): bool = pick(1)", "fun pick(x: int) = 3\nfun other(): int = pick(1)")

    check("""using count = int
distinct distance = int
fun describe(n: count) = false
fun describe(n: distance) = 42
fun ordinary(n: int): bool = describe(n)
fun nominal(n: distance): int = describe(n)
fun literal(n: uint8) = false
fun literal(b: bool) = 3
fun fits(): bool = literal(255)
fun widen(n: int64) = 1
fun widen(n: double) = false
fun prefer_integer(n: int): int = widen(n)
fun untyped(a) = a
fun untyped(a: int) = true
fun exact(): bool = untyped(2)
fun fallback(): double = untyped(2.5)
fun explicit<T>(a: T) = a
fun explicit(a: int) = false
fun specialize(): int = explicit<int>(3)
fun shadow(pick: (int) -> int) = pick(3)
""")
    check("fun literal(a: uint8) = 1\nfun literal(b: bool) = 2\nfun use() = literal(256)", error="no matching overload")
    check("fun f(x: int) = f(true)\nfun f(x: bool) = 1\nfun run(): int = f(0)")
    check("constexpr fun f(x: int) = 1\nconstexpr fun f(b: bool) = false\nconstexpr val a: int = f(1)\nconstexpr val b: bool = f(true)")

    defaults = """fun add(x: int, y: int = x + 1) = x + y
fun add(x: int64, y: int64 = x + 2) = x + y
fun calc(x: int64) = add(3) + add(x)
fun named(x: int64) = add(y: x, x: 4)
fun prefer(x: int) = true
fun prefer(x: int, extra: int = 2) = x + extra
fun fewest_defaults(): bool = prefer(3)
fun change(x: int, active: bool) = 2
fun change(active: bool, x: int64) = true
fun by_name(): int = change(active: true, x: 3)
"""
    check(defaults)
    conflicts = """fun mix(a: int, b: int64) = 1
fun mix(a: int64, b: int) = 2
fun mix(a: int64, b: int64) = 3
"""
    ambiguous = check(conflicts + "fun bad() = mix(1, 2)", error="ambiguous call to 'mix'")
    assert ambiguous.count("Candidate overload:") == 2 and "mix(a: int64, b: int64)" not in ambiguous, ambiguous
    mismatch = check(conflicts + "fun bad() = mix(false, 2)", error="no matching overload for 'mix'")
    assert mismatch.count("Candidate overload:") == 3, mismatch
    check(conflicts + "fun bad() = mix()", error="no matching overload")
    check(conflicts + "fun bad() = mix(a: 1, c: 2)", error="no matching overload")
    check("fun pick(a: int64) = true\nfun pick(a: int) requires a > 0 = 2\nfun use() = pick(0)",
          error="cannot prove precondition of pick")
    for duplicate in ("fun pick(other: int): int = 1", "fun pick(x: int = 1) = 2",
                      "fun pick(x: int) requires x > 0 = 2", "using alias = int\nfun pick(x: alias) = 3",
                      "using bounded = int[0..9]\nfun pick(x: bounded) = 4"):
        check(narrow + "\n" + duplicate, error="duplicate declaration of 'pick'")
    check(narrow, narrow, error="duplicate declaration")
    private = check(f"private {narrow}\nprivate {narrow}", error="duplicate declaration of 'pick'")
    assert "$private" not in private, private
    check('extern "C" fun pick(x: bool): int\n' + narrow, error="duplicate declaration")
    check("fun main(): int = 0\nfun main(x: int): int = x", error="duplicate declaration")

    callbacks = """fun op(x: int) = x + 1
fun op(x: bool) = !x
fun apply(f: (int) -> int, x: int) = f(x)
fun apply(f: (bool) -> bool, x: bool) = f(x)
fun compute(): int = apply(op, 7)
fun flag(): bool = apply(op, false)
fun inline_fn(): int = apply({ n -> n + 2 }, 7)
fun callback(): (bool) -> bool = op
fun stored(): int {
    val fn: (int) -> int = op
    return fn(2)
}
"""
    check(callbacks)
    check("""fun use(): bool = apply(op)
fun op(x: int) = x + 1
fun op(b: bool) = !b
fun apply(f: (int) -> int) = true
fun apply(f: (int) -> bool) = 42
""")
    check(callbacks + "fun bad() = op", error="cannot resolve overloaded function")
    check(callbacks + "fun bad(): (double) -> double = op", error="no overload of 'op' matches")
    check("""fun op(x: int) = x + 1
fun op(x: bool) = !x
fun apply<T>(f: (T) -> T, v: T) = f(v)
fun run(): bool = apply(op, false)
""")
    check("""fun apply(f: (int) -> int) = f(1)
fun apply(f: (bool) -> bool) = f(false)
fun bad() = apply({ x -> x })
""", error="ambiguous call to 'apply'")
    check("""interface converter {
    fun read(v: bool): bool
}
struct box : converter {
    val n: int
    fun read(i: int): int = this.n + i
    override fun read(v: bool): bool = v
    fun apply(f: (int) -> int, x: int) = f(x)
    fun apply(f: (bool) -> bool, x: bool) = f(x)
    static fun make(x: int) = 1
    static fun make(x: bool) = true
}
fun int.plus(x: int) = this + x
fun int.plus(x: bool) = !x
fun member(b: box): bool = b.read(true)
fun run(b: box): int = b.apply({ x -> x + 2 }, 1)
fun factory(): bool = box.make(true)
fun extension(x: int): int = x.plus(3)
""")

    a = "fun inc(n: int) = n + 1"
    b = "fun inc(n: int64) = n + 2"
    analysis = check(f"{a}\n{b}", options=["--analyze", "inc"])
    assert "Analysis of inc(int)" in analysis and "Analysis of inc(int64)" in analysis, analysis
    compared = check(f"{a}\n{b}", f"{b}\n{a}", options=["--compare", "inc"])
    assert compared.count("equivalent  ") == 2, compared
    check(f"{a}\n{b}", f"{b}\n{a.replace('+ 1', '+ 2')}", options=["--compare", "inc"], status=2)

    if "--emit-llvm" in sys.argv:
        symbols = []
        for program in (f"{wide}\n{calls}\n{narrow}", f"{narrow}\n{calls}\n{wide}"):
            ir = emit(program)
            targets = re.findall(r'define [^\n]* @"?(pick[^"(]*)"?\(', ir)
            assert len(targets) == len(set(targets)) == 3, targets
            symbols.append(sorted(targets))
            for name, width in (("narrow", "i32"), ("wide", "i64")):
                body = re.search(rf"define [^\n]* @{name}\(.*?\n}}", ir, re.S)[0]
                assert re.search(rf'call [^\n]* @"?pick[^ (]*\({width} ', body), body
        assert symbols[0] == symbols[1], symbols
        assert len(re.findall(r'define internal [^\n]+add[^"]+\$default', emit(defaults))) == 2
        emit(callbacks)
