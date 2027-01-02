"""Exercise member lookup with the native or self-hosted compiler."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


PROGRAM = """
class writer {
    static fun code(): int = 1
    static fun encode(value: int): int = 10
    static fun convert(value: int): int = 10
    static fun format<T>(value: T, width: int): int = 10
    fun write(value: int): int = 10
    fun write(): int = 0
    virtual fun flush(): int = 10
}
class log_writer : writer() {
    static fun code(): int = 2
    static fun encode(value: double): int = 20
    static fun convert<T>(value: T): int = 20
    static fun format<T>(value: T, width: double): int = 20
    fun write(value: double): int = 20
    fun original(): int = super.write(42)
    override fun flush(): int = 20
}
class child : log_writer() {
    static fun encode(value: bool): int = 30
    fun write(value: bool): int = 30
}
class Base<T> {
    static fun execute(): int = T.run()
    static fun read(value: T): int = 7
}
class Task : Base<Task>() {
    static fun run(): int = 42
    static fun read(value: int): int = value
}
fun main(): int {
    val w = log_writer()
    val base: writer = w
    if (log_writer.code() != 2 || writer.code() != 1) return 1
    if (w.write(42) != 20 || base.write(42) != 10) return 2
    if (w.write() != 0 || child().write() != 0) return 3
    if (child().write(42) != 20 || child().write(true) != 30) return 4
    if (child.encode(42) != 20 || child.encode(true) != 30) return 5
    if (Task.execute() != 42 || Task.read(Task()) != 7) return 6
    if (w.original() != 10 || base.flush() != 20) return 7
    if (log_writer.convert(42) != 20 || log_writer.format(42, 1) != 20) return 8
    return 0
}
"""

WARNINGS = """
class parent {
    fun write(x: int): int = 1
    static fun send(x: int, count: int = 1): int = 1
    fun other(old: int): int = 1
    private fun hidden(x: int): int = 1
    fun pair(x: int, y: double): int = 1
}
class derived : parent() {
    fun write(x: double): int = 2
    static fun send(x: double, count: int = 1): int = 2
    fun other(value: double): int = 2
    fun hidden(x: double): int = 2
    fun pair(x: double, y: int): int = 2
    fun original(): int = super.write(42)
}
fun main(): int {
    val w = derived()
    val base: parent = w
    discard w.write(42)
    discard derived.send(count: 2, x: 42)
    discard derived.send(42)
    discard w.write(42 as double)
    discard w.write(42.0)
    discard base.write(42)
    discard w.other(value: 42)
    discard w.hidden(42)
    discard w.pair(42, 42)
    return 0
}
"""

SUPPRESSIONS = """
class parent { fun write(x: int): int = 1 }
class derived : parent() {
    fun write(x: double): int = 2
    [shutup(.base_exact_match)]
    fun quiet(): int = this.write(42)
    fun ordinary(): int = this.write(42)
}
nodiscard fun value(): int = 1
constexpr fun shutup(i: int): int = i
[shutup(.base_exact_match, ignored_result)]
fun quiet(w: derived) {
    value()
    discard w.write(42)
}
fun check(w: derived, condition: bool) {
    [shutup(.base_exact_match)]
    discard w.write(42)
    discard w.write(43)
    [shutup(.ignored_result)] value()
    value()
    if (condition) [shutup(.base_exact_match)] discard w.write(44)
    [shutup(.ignored_result)] discard w.write(45)
    [shutup(.base_exact_match)] val selected = w.write(46)
    [shutup(.base_exact_match, constant_condition)] if (selected == 2) {
        discard w.write(47)
    }
    val flags = bool[](1)
    if (flags[shutup(0)]) discard w.write(48 as double)
}
fun main(): int {
    val w = derived()
    quiet(w)
    check(w, true)
    return w.quiet() - 2
}
"""

REJECT = [
    ("static fun f(old: int = 1): int = 1", "static fun f(value: int): int = 2", "B.f(old: 1)", "no parameter named 'old'|unknown argument 'old'"),
    ("static fun f(old: int = 1): int = 1", "static fun f(value: int): int = 2", "B.f()", "argument"),
    ("static fun f<T>(old: T): int = 1", "static fun f<U>(value: U): int = 2", "B.f(old: 1)", "no parameter named 'old'|cannot deduce template arguments"),
    ("static fun f(x: int): int = 1", "private static fun f(x: double): int = 2", "B.f(42)", "private|inaccessible"),
    ("fun f(x: int, y: int): int = 1", "fun f(x: double, y: int): int = 2\n    fun f(x: int, y: double): int = 3", "B().f(1, 2)", "ambiguous"),
    ("fun f(x: int): int = 1", "fun f(x: int): int = 2", "B().f(1)", "non-virtual"),
    ("virtual fun f(x: int): int = 1", "fun f(x: int): int = 2", "B().f(1)", "override"),
]


def verify(compiler, directory):
    source = directory / "main.jvav"
    program = directory / "program"
    source.write_text(PROGRAM, encoding="utf-8")
    subprocess.run([compiler, source, "-o", program], check=True)
    subprocess.run([program], check=True)
    source.write_text(WARNINGS, encoding="utf-8")
    result = subprocess.run([compiler, source, "-o", program], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    warned = re.findall(r"main\.jvav:(\d+):\d+: warning: .*matches exactly", result.stderr)
    expected = [str(i) for i, line in enumerate(WARNINGS.splitlines(), 1) if "discard w.write(42)" in line or "discard derived.send(" in line]
    assert sorted(warned) == sorted(expected), result.stderr
    source.write_text(SUPPRESSIONS, encoding="utf-8")
    result = subprocess.run([compiler, source, "-o", program], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    subprocess.run([program], check=True)
    lines = SUPPRESSIONS.splitlines()
    warnings = re.findall(r"main\.jvav:(\d+):\d+: warning: (.*)", result.stderr)
    assert not any("always true" in text for _, text in warnings), result.stderr
    exact = [lines[int(i) - 1].strip() for i, text in warnings if "matches exactly" in text]
    assert exact == ["fun ordinary(): int = this.write(42)", "discard w.write(43)", "[shutup(.ignored_result)] discard w.write(45)"], result.stderr
    ignored = [int(i) for i, text in warnings if "discard" in text]
    assert ignored == [lines.index("    [shutup(.ignored_result)] value()") + 2], result.stderr
    for text, reason in (("[shutup(.base_exact_matc)] fun main(): int = 0", "unknown warning"),
                         ("[shutup()] fun main(): int = 0", "warning name"),
                         ("fun main(): int { [shutup(.ignored_result)] return missing() }", "missing"),
                         ("[shutup(.ignored_result)] fun main(): int = missing()", "missing")):
        source.write_text(text, encoding="utf-8")
        result = subprocess.run([compiler, source, "-o", program], capture_output=True, text=True)
        assert result.returncode > 0 and reason in result.stderr, result.stderr
    for base, derived, call, message in REJECT:
        source.write_text(f"class A {{ {base} }}\nclass B : A() {{ {derived} }}\nfun main(): int = {call}\n", encoding="utf-8")
        result = subprocess.run([compiler, source, "-o", program], capture_output=True, text=True)
        assert result.returncode > 0 and re.search(message, result.stderr), (call, result)
        assert "matches exactly" not in result.stderr, result.stderr


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        verify(Path(sys.argv[1]).resolve(), Path(temp))
