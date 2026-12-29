"""Targeted compiler regressions for contracts, witnesses and behavioral equivalence."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


compiler = Path(sys.argv[1]).resolve()


def compile_source(*arguments, status=0, locale="en"):
    run = subprocess.run([compiler, "--locale", locale, *arguments], capture_output=True, text=True, timeout=30)
    text = run.stdout + run.stderr
    assert run.returncode == status, (arguments, run.returncode, text)
    return text


def source(name, text):
    path = root / (name + ".jvav")
    path.write_text(text + "\n", encoding="utf-8")
    return path


def compare(before, after, status, name="f", shared=()):
    old, new = source("before", before), source("after", after)
    text = compile_source("--compare", name, old, new, *shared, status=status)
    assert text.startswith({0: "equivalent", 2: "different", 3: "unknown"}[status]), text
    assert ("counterexample" in text) == (status == 2), text
    return text


def analyze(name, path):
    return compile_source("--analyze", name, path)


def equivalence():
    parity = "fun f(x: int): bool = x % 2 == 0"
    private = "namespace billing\nprivate fun f(x: int): int = x"
    assert "$private" not in compare(private, private + " + 1", 2)
    assert "$private" not in analyze("billing.f", source("local", private))
    compare("namespace billing\n" + parity, "namespace tools\n" + parity, 3)
    compare(parity, "fun f(x: int): bool = (x & 1) == 0", 0)
    difference = compare("fun f(x: int): bool = x % 2 == 1", "fun f(x: int): bool = (x & 1) == 1", 2)
    # Check the returned model against the language's truncation toward zero.
    x = int(re.search(r"x = (-?\d+)", difference)[1])
    assert x < 0 and x & 1 and "before = false, after = true" in difference, difference
    narrowed = compare(parity, "fun f(x: int): bool requires x >= 0 = (x & 1) == 0", 2)
    assert "before = accepted, after = rejected" in narrowed, narrowed
    compare("using Age = int[0..]\nfun f(x: Age): int = x", "fun f(x: int): int requires x >= 0 = x", 0)
    compare("fun f(x: int64): int64 = x / -1", "fun f(x: int64): int64 = -x", 0)
    compare("fun f(x: int): int = (x + 1) - 1", "fun f(x: int): int = x", 0)
    compare("fun f(x: int): int = x << -1", "fun f(x: int): int = x << 31", 0)
    compare("fun f(x: int): int = x >> 1", "fun f(x: int): int = x / 2", 2)
    compare("fun f(x: int): bool = x != 0 && 8 / x > 1",
            "fun f(x: int): bool { if (x == 0) return false\n return 8 / x > 1 }", 0)
    shared = source("shared", "fun twice(x: int): int = x + x")
    compare("fun f(x: int): int = twice(x)", "fun f(x: int): int = x * 2", 0, shared=[shared])
    # A shared helper cannot stand in for a missing definition in the selected files.
    empty = source("empty", "")
    compile_source("--compare", "twice", empty, empty, shared, status=1)
    compare("fun helper(x: int): int = x\nfun f(x: int): int = helper(x)",
            "fun helper(x: int): int = x + 1\nfun f(x: int): int = helper(x)", 2)
    compare("fun f(x: int): int = x", "fun f(y: int): int = y", 3)
    compare("fun f(x: double): double = x", "fun f(x: double): double = x", 3)
    compare("fun f(x: int): int = x", "fun f(x: int): int { while (x == 0) {}\n return x }", 3)
    compare("fun f(x: int): int = x", "fun f(x: int): int = x / (x + 1)", 3)
    compare("fun f(x: int): int = x", "var g = 0\nfun f(x: int): int { g = x\n return x }", 3)
    # Restricting both arguments lets exact evaluation reach a non-boundary witness.
    score = "using Score = int[0..100]\nfun f(x: Score, y: Score): int "
    compare(score + "= x * y", score + "= y * x", 0)
    difference = compare(score + "= x * y", score + "{ if (x == 3 && y == 7) return 20\n return x * y }", 2)
    assert "x = 3, y = 7" in difference and "before = 21, after = 20" in difference, difference
    # Agreement at every replayed boundary cannot establish equivalence.
    compare("fun f(x: int, y: int): int = x * y",
            "fun f(x: int, y: int): int { if (x == 3 && y == 7) return 20\n return x * y }", 3)


def preconditions():
    plain = source("plain", """fun divide(a: int, b: int): int = a / b
private fun remainder(a: int, b: int): int = a % b
fun forward(a: int, b: int): int = remainder(a, b)
fun guarded(a: int, b: int): int requires true {
    if (b == 0) return 0
    return a / b
}""")
    assert not compile_source(plain)
    for name in ("divide", "remainder"):
        text = compile_source("--analyze", name, plain, status=3)
        assert "requires b" not in text and "Some admitted inputs" in text, text

    invalid = source("all", "fun divide(a: int, b: int): int requires true = a / b")
    text = compile_source(invalid, status=1)
    assert "claims to accept every permitted input" in text and "counterexample for divide(a = 0, b = 0)" in text, text
    text = compile_source(invalid, status=1, locale="zh-CN")
    assert "声称接受所有允许的输入，但找到了反例" in text and "此处的除数为 0" in text, text

    # An unsupported argument prevents a concrete replay. Do not claim a witness.
    unknown = source("unknown", "fun divide(a: int, b: int, extra: double): int requires true = a / b")
    text = compile_source(unknown, status=1)
    assert "requires true" in text and "counterexample" not in text, text
    known = source("zero", "fun divide(a: int): int = a / 0")
    text = compile_source(known, status=1)
    assert "zero divisor" in text and "claims to accept" not in text, text
    explicit = source("explicit", """private fun divide(a: int, b: int): int requires b != 0 = a / b
fun rejected(a: int, b: int): int = divide(a, b)""")
    text = compile_source(explicit, status=1)
    assert "cannot prove precondition of divide (requires b != 0)" in text and "claims to accept" not in text, text


def branch_diagnostics():
    nested = """fun check(fee: int): int {
    if (fee == 0) {
        if (fee > 9900) {
            fee
            return 1
        }
    }
    return 0
}"""
    path = source("never", nested)
    text = compile_source(path)
    assert text.count("warning:") == 2 and "condition is always false" in text and "unreachable code" in text, text
    text = compile_source(path, locale="zh-CN")
    assert "此条件恒为假" in text and text.count("不可达的代码") == 1, text
    text = compile_source(source("always", nested.replace("fee > 9900", "fee < 9900")))
    assert text.count("warning:") == 1 and "condition is always true" in text, text
    short_circuit = source("short_circuit", """fun check(fee: int): int {
    if (fee == 0 && fee > 9900) return 1
    return 0
}""")
    text = compile_source(short_circuit)
    assert text.count("warning:") == 2 and "condition is always false" in text and "unreachable code" in text, text
    # Widening preserves the input type's limits for branch analysis.
    widened = source("widened", """fun check(x: int): int64 {
    val dx: int64 = x
    if (dx < -2147483648) return 0
    return dx
}""")
    text = compile_source(widened)
    assert text.count("warning:") == 2 and "condition is always false" in text and "unreachable code" in text, text
    # The first trip sees i == 0. Later trips can take the other path.
    loop = source("loop", """fun count(n: int): int {
    var i = 0
    while (i < n) {
        if (i == 0) i = 1
        else i = i + 1
    }
    return i
}""")
    assert not compile_source(loop)


def integer_limits():
    limits = source("integer_limits", """using Count = int64[int.min_value..int32.max_value]
fun low(): int = int.min_value
fun high(): uint64 = uint64.max_value
fun tiny(): int8 = int8.min_value
fun floor64(): int64 = int64.min_value
fun count(x: int): Count = x
fun bounded(x: int): int64 ensures result >= int.min_value && result <= int32.max_value = x
fun narrow(x: int64): int requires x >= int32.min_value && x <= int.max_value = x as int
fun fallback(x: int = int.min_value): int = x
constexpr fun identity(x: int): int = x
fun checked(x: int): int ensures result <= identity(int.max_value) = x
fun constants() {
    constexpr val minimum = int.min_value
    constexpr val maximum = uint64.max_value
}""")
    assert not compile_source(limits)
    for name, value in (("low", -(2**31)), ("high", 2**64 - 1), ("tiny", -128), ("floor64", -(2**63))):
        report = analyze(name, limits)
        assert f"ensures result == {value}" in report, report
    compare("fun f(): int = int.min_value", "fun f(): int = -2147483648", 0)
    assert "read-only" in compile_source(source("write_limit", "fun f() { int.max_value = 0 }"), status=1)
    assert "has no member" in compile_source(source("instance_limit", "fun f(x: int): int = x.min_value"), status=1)


def contracts():
    average = source("average", """fun average(a: int, b: int): int
    requires a >= 0 && b >= 0
    ensures result >= 0
{
    return (a + b) / 2
}""")
    text = compile_source(average, status=1)
    witness = re.search(r"counterexample for average\(a = (\d+), b = (\d+)\)", text)
    assert witness, text
    a, b = map(int, witness.groups())
    wrapped = (a + b) - 2**32
    assert 0 <= a < 2**31 and 0 <= b < 2**31 and -(2**31) <= wrapped <= -2, text
    assert f"{a} + {b} wraps to {wrapped}" in text and f"result = {-((-wrapped) // 2)}" in text, text
    assert compile_source(average, status=1) == text
    assert "反例" in compile_source(average, status=1, locale="zh-CN")
    assert "average.jvav:3:13: note: result =" in text, text
    split = "a / 2 + b / 2 + (a % 2 + b % 2) / 2"
    compile_source(source("corrected", average.read_text().replace("(a + b) / 2", split)))
    path = source("path", """fun fee(total: int): int {
    if (total >= 9900) return 0
    return 800
}
fun threshold(total: int): int requires total >= 0 ensures result >= 9901 {
    if (fee(total) == 0) return total
    return 9901
}""")
    text = compile_source(path, status=1)
    assert "threshold(total = 9900)" in text and "fee returned 0" in text, text
    assert "condition evaluates to true" in text and "result = 9900 violates" in text, text
    invalid = source("invalid", """using Percent = int[0..100]
fun discount(a: Percent, b: Percent): Percent requires b <= a = a - b
fun bad(a: int): Percent = a + 1
fun divide(a: int, b: int): int requires true = a / b
fun positive(x: int): int requires x > 0 = x
fun denied(x: int): int requires true = positive(x)
fun product(x: int, y: int): int ensures result >= 0 = x * y""")
    text = compile_source(invalid, status=1)
    assert "outside Percent" in text and "discount" not in text, text
    assert "b = 0" in text and "divisor evaluates to 0" in text, text
    assert "counterexample for denied(x = 0)" in text and "do not satisfy requires x > 0" in text, text
    assert "counterexample for product" in text and "violates ensures" in text, text
    money = source("money", """fun remaining(total: int, used: int): int
    requires total >= 0 && used >= 0 && used <= total = total - used
fun midpoint(a: int, b: int): int
    requires a >= 0 && a <= b
    ensures result >= a && result <= b = a + (b - a) / 2
fun fee(total: int): int {
    if (total >= 9900) return 0
    return 800
}
fun reward(total: int): int requires total >= 9900 = total
private fun offer(total: int): int {
    if (fee(total) == 0) return reward(total)
    return 0
}
fun use(total: int): int requires true = offer(total)
fun free(total: int): int ensures result >= 9900 {
    if (fee(total) == 0) return total
    return 9900
}""")
    text = analyze("remaining", money)
    assert "result + used == total" in text and "result <= total" in text and "result >= 0" in text, text
    assert "-2147483647" not in text, text
    text = analyze("fee", money)
    assert "result == 0 || result == 800" in text and "(result == 0) == (total >= 9900)" in text, text
    assert "result <= 800" not in text, text
    text = analyze("midpoint", money)
    assert "No arithmetic operation wraps" in text, text
    unsigned = source("unsigned", "fun bound(x: uint64): uint64 ensures result <= 18446744073709551614 = x")
    assert "18446744073709551615" in compile_source(unsigned, status=1)


def polynomial_identities():
    for integer in ("int", "int64", "uint64"):
        header = f"fun f(x: {integer}, y: {integer}): {integer} = "
        compare(header + "(x + y) * (x - y)", header + "x * x - y * y", 0)
    header = "fun f(x: int): int = "
    compare(header + "(x + 1) * (x + 1)", header + "x * x + 2 * x + 1", 0)
    # These input bits exceed the decision diagram's capacity. The
    # unconstrained identity must be discharged before building the diagram.
    many = ", ".join(f"x{i}: int64" for i in range(9))
    large = f"fun f({many}): int64 = "
    compare(large + "x0 * (x1 + x2)", large + "x0 * x1 + x0 * x2", 0)
    compare(header + "(x + 1) * (x + 1)", header + "x * x + 2 * x", 2)
    compare(header + "x * 65536 * 65536", header + "0", 0)
    # An int addition can wrap before it is widened.
    wide = "fun f(x: int): int64 = "
    compare(wide + "x + 1", wide + "x as int64 + 1", 2)
    compare(header + "x", "fun f(x: int): int requires x >= 0 = x", 2)


def polynomial_analysis():
    # Expanding the common factor alone would produce 16384 monomials.
    params = ", ".join(f"x{i}: int64" for i in range(16))
    common = " * ".join(f"(x{i} + 1)" for i in range(14))
    f = f"fun f({params}): int64"
    compare(f + f" = ({common}) * x14 + x15 * ({common})", f + f" = ({common}) * (x14 + x15)", 0)
    compare(f + f" {{\n    val p = {common}\n    var r = p * x14\n    r += p * x15\n    return r\n}}",
            f + f" = ({common}) * (x14 + x15)", 0)
    compare("fun f(x: int): int {\n    var r = x\n    r += 1\n    return r\n}", "fun f(x: int): int = x", 2)
    power = """fun f(a: int, b: int, c: int, d: int): int {
    val p = a + b + c + d
    val q = p * p
    val r = q * q
    val s = r * r
    return s * s
}"""
    report = analyze("f", source("power", power))
    assert "result ≡ (a + b + c + d)¹⁶ (mod 2^32)" in report, report
    distance = """fun distance_squared(x: int, y: int): int64 {
    val dx: int64 = x
    val dy: int64 = y
    return dx * dx + dy * dy
}"""
    report = analyze("distance_squared", source("distance", distance))
    assert "result ≡ x * x + y * y (mod 2^64)" in report and "result >= 0" not in report, report
    assert "x = -2147483648, y = -2147483648" in report and "wraps to -9223372036854775808" in report, report
    bad = distance.replace(" {", " ensures result >= 0 {")
    text = compile_source(source("bad_distance", bad), status=1)
    assert "result = -9223372036854775808 violates ensures result >= 0" in text, text
    bounds = "requires x >= -1000000 && x <= 1000000 && y >= -1000000 && y <= 1000000"
    bounded = distance.replace(" {", f" {bounds} {{")
    helper = "constexpr fun twice_product(x: int, y: int): int64 = 2 * x as int64 * y\n"
    for condition in ("result >= twice_product(x, y)", "twice_product(x, y) <= result"):
        compile_source(source("bounded", helper + bounded.replace(" {", f" ensures {condition} {{")))
    expanded = bounded.replace("    return dx * dx + dy * dy", """    var r = dx * dx
    r -= 2 * dx * dy
    r += dy * dy
    return r""")
    report = analyze("distance_squared", source("expanded", expanded))
    assert "result == x * x - 2 * x * y + y * y" in report and "result >= 0" in report, report
    assert "result >= -" not in report, report
    positive = bounded.replace(">= -1000000", ">= 2")
    report = analyze("distance_squared", source("positive", positive))
    assert "result >= 8" in report and "result >= 0" not in report, report
    asserted = expanded.replace(" {", " ensures result >= 0 {")
    compile_source(source("sos", asserted))
    shifted = asserted.replace("result >= 0", "result > 0").replace("return r", "return r - 2 * dx + 2 * dy + 2")
    compile_source(source("shifted", shifted))
    wrong = asserted.replace("2 * dx", "3 * dx")
    assert "counterexample" in compile_source(source("indefinite", wrong), status=1)


def contract_calls():
    average = """import std.math
fun average(a: int, b: int): int
    requires a >= 0 && b >= 0
    ensures result >= min(a, b) && result <= max(a, b)
{
    return (a + b) / 2
}"""
    text = compile_source(source("average_bounds", average), status=1)
    assert "wraps" in text and "violates ensures result >= min(a, b)" in text, text
    fixed = average.replace("(a + b) / 2", "((a as int64 + b) / 2) as int")
    # Over 512 input bits also exclude bit search for the two bounds.
    # Nine parameters disable the old boundary sampler as well.
    extra = "".join(f", p{i}: int64" for i in range(7))
    algebra = fixed.replace("b: int)", "b: int" + extra + ")")
    compile_source(source("algebra", algebra))
    compile_source(source("signed", algebra.replace("requires a >= 0 && b >= 0", "")))
    custom_lower = """constexpr fun lower(x: int, y: int): int {
    if (y <= x) return y
    return x
}"""
    compile_source(source("reversed", algebra.replace("import std.math", custom_lower).replace(
        "result >= min(a, b) && result <= max(a, b)", "lower(a, b) <= result")))
    wrong = compile_source(source("wrong_divisor", fixed.replace("/ 2", "/ 3")), status=1)
    assert "violates ensures result >= min(a, b)" in wrong, wrong
    overflow = compile_source(source("crossing", average.replace("b: int)", "b: int" + extra + ")")), status=1)
    assert "a = 1073741824, b = 1073741824" in overflow and "wraps" in overflow, overflow
    # A wrap alone cannot refute a true postcondition.
    compile_source(source("legal_wrap", "fun f(x: int): int ensures result >= -2147483648 = x + 1"))
    text = analyze("average", source("safe_bounds", fixed))
    assert "ensures result >= min(a, b)" in text and "ensures result <= max(a, b)" in text, text
    missing = compile_source(source("missing", fixed.replace("import std.math", "")), status=1)
    assert "min" in missing and "undeclared" in missing, missing
    custom = """constexpr fun min(a: int, b: int): int = b
fun first(a: int, b: int): int ensures result >= min(a, b) = a"""
    assert "counterexample" in compile_source(source("local", custom), status=1)
    assert "constexpr" in compile_source(source("ordinary", custom.replace("constexpr ", "")), status=1)
    compile_source(source("expressions", """import std.math
fun lower(a: int, b: int): int ensures result == identity(min(a, b)) && max(result, b) == b = min(a, b)
constexpr fun identity(x: int): int = x
constexpr fun square(x: int): int = (x + 1) * (x + 1)
fun expanded(x: int): int ensures result == square(x) = x * x + 2 * x + 1
fun positive(a: int, b: int): int requires min(a, b) >= 0 ensures result >= 0 = a
val accepted = positive(5, 4)"""))
    mutation = """constexpr fun identity(x: int): int = x
fun changed(x: int): int ensures result == identity(x) {
    var x = x
    x += 1
    return x
}"""
    assert "counterexample" in compile_source(source("entry_argument", mutation), status=1)
    partial = """constexpr fun positive(x: int): int requires x > 0 = x
fun caller(x: int): int requires positive(x) > 1 = x"""
    assert "defined for all" in compile_source(source("partial", partial), status=1)
    compile_source(source("guarded", partial.replace("requires positive", "requires x > 0 && positive")))
    cyclic = "constexpr fun rec(x: int): int requires rec(x) > 0 = x"
    assert "defined for all" in compile_source(source("cyclic", cyclic), status=1)
    # Matching polynomial coefficients cannot discharge the helper's input obligation.
    restricted = """constexpr fun square(x: int): int requires x > 0 = (x + 1) * (x + 1)
fun expanded(x: int): int ensures result == square(x) = x * x + 2 * x + 1"""
    assert "cannot prove postcondition" in compile_source(source("restricted", restricted), status=1)


def properties():
    examples = source("properties", """import std.math
fun direction(x: int): int {
    if (x < 0) return -1
    if (x > 0) return 1
    return 0
}
fun volume(v: int): int = v.coerce_in(0, 100)
fun standard_gcd(x: int, y: int) = gcd(x, y)
fun unsigned_gcd(x: uint32, y: uint32) = gcd(x, y)
fun tax(income: int): int = income / 10
fun add(a: int, b: int): int = a + b
fun increment(x: int): int = x + 1
fun euclid(a: uint32, b: uint32): uint32 {
    if (b == 0) return a
    return euclid(b, a % b)
}
unsafe fun clear(data: uint8*, count: usize) {
    for (var i: usize = 0; i < count; i += 1) data[i] = 0
}
unsafe fun copy(dst: uint8*, src: view uint8*, count: usize) {
    for (var i: usize = 0; i < count; i += 1) dst[i] = src[i]
}""")
    text = analyze("direction", examples)
    assert "result >= -1" in text and "result <= 1" in text and " || " not in text, text
    text = analyze("volume", examples)
    assert "Idempotent" in text and "Nondecreasing" in text and "result <= 100" in text, text
    assert "Nondecreasing" in analyze("tax", examples)
    text = analyze("increment", examples)
    assert "wraps" in text and "Nondecreasing" not in text and "Idempotent" not in text, text
    text = analyze("add", examples)
    assert "Commutative" in text and "Associative" in text, text
    assert "strictly decreases" in analyze("euclid", examples)
    report = analyze("std.math.gcd", examples)
    assert "gcd<int, int>" in report and "gcd<uint32, uint32>" in report, report
    assert report.count("strictly decreases") == 2 and report.count("result = gcd(left, right)") == 2, report
    text = analyze("clear", examples)
    assert "Writes exactly data[0, count)" in text and "data[i] == 0" in text and "Reads exactly" not in text, text
    text = analyze("copy", examples)
    assert "Reads exactly src[0, count)" in text and "dst[i] == old(src[i])" in text, text
    loop = """fun f(n: int): int64 requires n >= 0 ensures result >= 0 {
    var total: int64 = 0
    for (var i = 0; i < n; i += 1) total += i
    return total
}"""
    other = loop.replace("for (var i = 0; i < n; i += 1) total += i",
                         "var i = 0\n    while (i < n) { total += i as int64\n        i += 1 }")
    text = analyze("f", source("loop", loop))
    assert "result == n * (n - 1) / 2" in text and "0 <= i <= n" in text and "terminates" not in text, text
    compare(loop, other, 0)
    ranged = loop.replace("var i = 0; i < n; i += 1", "i in 0..<n")
    compare(loop, ranged, 0)
    assert "n * (n - 1) / 2" in analyze("f", source("ranged", ranged))
    counted = source("counted", """fun f(n: uint32): uint32 requires n <= 100 ensures result <= 4950 {
    var total: uint32 = 0
    for (var i: uint32 = 0; i < n; i += 1) total += i
    return total
}""")
    assert "n * (n - 1) / 2" in analyze("f", counted)
    compile_source(source("narrow", loop.replace("int64", "int")), status=1)
    compile_source(source("stride", loop.replace("i += 1", "i += 2")), status=1)


def discovery():
    examples = Path(__file__).resolve().parents[3] / "examples" / "discovery"
    lattice = (examples / "floor_sum.jvav").read_text()
    euclid = """fun wtf(a: uint32, b: uint32): uint32 {
    var a = a
    var b = b
    while (b != 0) {
        val r = a % b
        a = b
        b = r
    }
    return a
}"""
    for version in (lattice, lattice.replace("= 1; i", "= 0; i"),
                    lattice.replace("var i: uint64 = 1; i < x; i += 1", "i in 1..<x"),
                    lattice.replace("= 1; i < x; i += 1", "= x - 1; i > 0; i -= 1").replace("s += i * y / x", "val p = y * i\n        s = p / x + s"),
                    lattice.replace("i < x", "i <= x").replace("s + s", "2 * (s - y)"),
                    lattice.replace("s + s - (x - 1) * (y - 1) + 1", "2 * s - x * y + y + x")):
        text = analyze("wtf", source("floor", version))
        assert "result = gcd(a, b)" in text and "Θ(a)" in text and "ord([b])" in text, text
        compare(version, euclid, 0, "wtf")
    for version in (lattice.replace("return a", "return b"), lattice.replace("i += 1", "i += 2"),
                    lattice.replace("var i: uint64 = 1; i < x; i += 1", "i in 1..x"),
                    lattice.replace("i < x", "i <= x"), lattice.replace("= 1; i", "= 2; i"),
                    lattice.replace("i * y / x", "(i * y) as uint32 / x"), lattice.replace(" + 1)", " + 2)"),
                    lattice.replace("i * y / x", "i * (y / x)"), lattice.replace("uint64", "uint32")):
        text = analyze("wtf", source("broken", version))
        assert "result = gcd" not in text, text
    sums = lattice.replace("): uint32 {", "): uint64 {").replace("return b", "return 0").replace("return a", "return 0")
    sums = sums.replace("return (s + s - (x - 1) * (y - 1) + 1) as uint32", "return s")
    assert "2 * result = -a + a * b - b + gcd(a, b)" in analyze("wtf", source("quotients", sums))
    assert "2 * result = a * a - a * gcd(a, b)" in analyze("wtf", source("residues", sums.replace("/ x", "% x")))
    hidden = (examples / "last_batch.jvav").read_text()
    text = analyze("last_batch", source("permuted", hidden))
    assert "result = gcd(amber, blue)" in text and "Θ(amber + blue)" in text, text
    text = compile_source("--analyze", "last_batch", source("wrong_exit", hidden.replace("return rack ^ pocket", "return rack & pocket")), status=3)
    assert "result = gcd" not in text, text
    parts = (examples / "bit_reductions.jvav").read_text().split("\n\n")
    tickets, streak = parts[0], parts[1]
    assert "Θ(1 + popcount(code))" in analyze("tickets", examples / "bit_reductions.jvav")
    assert "Θ(1 + bit_length(x))" in analyze("streak", examples / "bit_reductions.jvav")
    assert "result = popcount(x) % 2" in analyze("rolling", examples / "bit_reductions.jvav")
    assert "result = bit_length(x)" in analyze("places", examples / "bit_reductions.jvav")
    assert "result = count_leading_zeros(x)" in analyze("prefix_padding", examples / "bit_reductions.jvav")
    zeros = analyze("alignment", examples / "bit_reductions.jvav")
    assert "result = count_trailing_zeros(x)" in zeros and "x == 0 ? 0 : count_trailing_zeros(x)" in zeros
    compare(tickets.replace("tickets", "f").replace("code", "x"), streak.replace("streak", "f"), 0)
    text = compile_source("--analyze", "streak", source("inverted", streak.replace("(x & 1) != 0", "(x & 1) == 0")))
    assert "result = popcount" not in text, text
    text = analyze("merged", examples / "operations.jvav")
    assert "Semilattice" in text and "complement(merged(x, y)) == common(complement(x), complement(y))" in text, text
    assert "merged(x, 0) == merged(0, x) == x" in text and "merged(x, 255) == merged(255, x) == 255" in text, text
    text = analyze("toggled", examples / "operations.jvav")
    assert "Semilattice" not in text and "toggled(x, x) == x" not in text, text
    text = analyze("sub", source("not_a_monoid", "fun sub(x: uint8, y: uint8): uint8 = x - y"))
    assert "Associative" not in text and "monoid" not in text and "sub(x, x) == x" not in text, text
    text = analyze("add", source("modular", "fun add(x: uint32, y: uint32): uint32 = x + y"))
    assert "ℤ/2^32ℤ" in text and "ord([y])" in text, text

    recurrences = examples / "recurrences.jvav"
    handoff, relay, packets, offsets = recurrences.read_text().split("\n\n")
    for name in ("handoff", "relay"):
        text = analyze(name, recurrences)
        assert "Fibonacci(n) mod 2^64" in text and "Θ(n)" in text, text
    compare(handoff.replace("handoff", "f"), relay.replace("relay", "f"), 0)
    assert "Lucas(n) mod 2^64" in analyze("packets", recurrences)
    text = analyze("offsets", recurrences)
    assert "Fibonacci" not in text and "u(k + 1) + u(k) + 1" in text, text
    pell = relay.replace("old + next", "old + 2 * next").replace("uint64", "uint8")
    assert "Pell(n) mod 2^8" in analyze("relay", source("smaller", pell))
    for change in ("old * next", "old + next + i", "(old + next) as uint8"):
        text = analyze("relay", source("nonlinear", relay.replace("old + next", change)))
        assert "Fibonacci" not in text and "u(k + 2)" not in text, text


def complexity():
    costs = source("costs", """import std.collections
import std.memory.allocator
fun make(n: usize): vector<int> {
    val values = vector<int>()
    values.reserve(n)
    for (var i: usize = 0; i < n; i += 1) values.push_back(i as int)
    return values
}
fun under_reserved(n: usize): vector<int> {
    val values = vector<int>()
    values.reserve(n / 2)
    for (var i: usize = 0; i < n; i += 1) values.push_back(i as int)
    return values
}
fun consume(n: usize) {
    for (var i: usize = 0; i < n; i += 1) {}
}
fun forward(n: usize) = consume(n)
fun repeat(n: usize) {
    val pool = allocator<int>()
    for (var i: usize = 0; i < n; i += 1) {
        val p = pool.allocate(n)
        pool.deallocate(p, n)
    }
}
fun scan(n: int, m: int): int {
    var s = 0
    for (var i = 0; i < n; i += 1) {
        for (var j = 0; j < m; j += 1) s += i + j
    }
    return s
}
fun stuck(n: int) {
    for (var i = 0; i <= n; i += 1) {}
}
fun powers(n: int) {
    for (var i = 1; i <= n; i *= 2) {}
}
""")
    def fields(name, status=0):
        text = compile_source("--analyze", name, costs, status=status)
        return [line.split(":", 1)[1].strip() for line in text.split("Complexity\n")[1].splitlines()]
    assert fields("make") == ["Θ(n)", "Θ(1)", "Θ(n)", "Θ(1)", "O(n)", "O(n)"]
    assert fields("under_reserved")[1] == "O(n)"
    assert fields("forward") == fields("consume") == ["Θ(n)", "Θ(1)", "0", "Θ(1)", "0", "0"]
    assert fields("repeat") == ["Θ(n)", "Θ(n)", "0", "Θ(1)", "O(n)", "O(n²)"]
    assert fields("scan")[0] in ("Θ(m * n)", "Θ(n * m)")
    for name in ("stuck", "powers"):
        assert fields(name, 3)[0] == "unknown"


def allocation_effects():
    path = source("allocations", """import std.memory.allocator
fun obtain(length: usize): int* = allocator<int>().allocate(length)
fun indirect(tag: int, count: usize): int* = obtain(count)
fun choose(existing: int*, grow: bool, n: usize): int* {
    if (!grow) return existing
    return obtain(n)
}
fun allocate(n: usize, old: int*): int* = old
fun give_back(n: usize, p: int*) {
    unsafe { allocator<int>().deallocate(p, n) }
}
fun repeated(n: usize) {
    for (var i: usize = 0; i < n; i += 1) {
        val p = indirect(1, n)
        give_back(n, p)
    }
}
""")
    text = analyze("indirect", path)
    assert "count * 4" in text and "fresh storage" in text, text
    text = analyze("choose", path)
    assert "aliases existing" in text and "grow" in text and "fresh storage" in text, text
    text = analyze("allocate", path)
    assert "aliases old" in text and "fresh storage" not in text, text
    text = analyze("repeated", path)
    assert "O(n²)" in text and "O(n)" in text, text


def resources():
    locks = source("locks", """import std.system
import std.io
fun leak(s: stream, early: bool) {
    lock_stream(s)
    if (early) return
    unlock_stream(s)
}
fun balanced(s: stream) {
    val alias = s
    lock_stream(s)
    unlock_stream(alias)
}
fun transfer(s: stream) ensures __exclusive(s) { lock_stream(s) }""")
    text = compile_source(locks)
    assert text.count("warning:") == 1 and "without a release" in text and "was acquired here" in text, text
    twice = source("twice", """import std.system
import std.io
fun bad(s: stream) {
    val alias = s
    lock_stream(s)
    lock_stream(s)
    unlock_stream(alias)
    unlock_stream(s)
}""")
    text = compile_source(twice, status=1)
    assert "already held" in text and "already been released" in text, text
    sockets = source("sockets", """import std.network.tcp
fun closed(s: mut tcp_socket): int {
    val alias = s
    val status = s.close()
    if (status != 0) return status
    return alias.close()
}
fun retry(s: mut tcp_socket): int {
    val status = s.close()
    if (status != 0 && s.is_open()) return s.close()
    return status
}
fun half(s: mut tcp_socket): int {
    if (s.shutdown_write() != 0) return -1
    return s.shutdown_write()
}
fun finish(s: mut tcp_socket): int {
    if (s.shutdown_write() != 0) return -1
    return s.close()
}""")
    text = compile_source(sockets)
    assert text.count("warning:") == 2 and "socket is closed" in text and "write side" in text, text


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    equivalence()
    preconditions()
    branch_diagnostics()
    integer_limits()
    contracts()
    contract_calls()
    polynomial_identities()
    polynomial_analysis()
    properties()
    discovery()
    complexity()
    allocation_effects()
    resources()
print("Function equivalence, contracts, inference, induction and resource diagnostics passed.")
