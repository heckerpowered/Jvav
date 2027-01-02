"""Run with python3 src/toolchain/tests/shell.py build/jvav (native LLVM build)."""

from pathlib import Path
import subprocess
import sys
import tempfile


def check(*args, data="", output="", status=0, diagnostic=""):
    result = subprocess.run([sys.argv[1], "--locale", "en", *args], input=data, capture_output=True, text=True, timeout=90)
    assert result.returncode == status, result
    assert result.stdout == output, result
    if diagnostic:
        assert diagnostic in result.stderr, result
    else:
        assert "error:" not in result.stderr, result


check("-e", "6 * 7", output="42\n")
check("-e", 'println("once")', output="once\n")
check("-e", "fun println(n: int): int = n + 1; println(41)", output="42\n")
check("-e", "fun print(): int = 42; print()", output="42\n")
check("-e", "val n = 3; n.take_if { it > 0 }?.let { it + 4 } ?: 0", output="7\n")
check(data="fun square(x) = x * x\nsquare(7)\n", output="49\n")
check("-e", "fun describe() { network_interface.interfaces().filter { it.is_up }.for_each { println(it.name) } }")
check("-e", 'find("abc", "b")', output="1\n")
check("-e", "fun find(x: int) = x + 1; find(9)", output="10\n")
check("-e", "fun main(): int = 7", status=7)
check("-e", status=2, diagnostic="missing value")
# std.collections and std.io.buffer both declare buffer_error. No code
# should run before the ambiguity has been resolved.
check("-e", 'println("not reached"); fun describe(error: buffer_error) {}', status=1, diagnostic="ambiguous implicit import for buffer_error")

check("-i", data="""var calls = 0
fun next(): int {
    calls += 1
    return calls
}
val first = next()
println("once")
first
calls
missing_identifier
next()
class Settings(var port: int)
val config = Settings(1)
config.apply { port = 80 }.port
config.port
import std.math
val n = -7
n.abs()
:quit
println("not reached")
""", output="once\n1\n1\n2\n80\n80\n7\n", diagnostic="missing_identifier")

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "script.jvav"
    path.write_text('println("no implicit import")\n', encoding="utf-8")
    check(path, status=1, diagnostic="println")
    path.write_text('''import std.io
import std.system.command_line
println("before")
fun main(): int {
    println(arguments()[0])
    return 3
}
''', encoding="utf-8")
    check(path, "--", "-e", output="before\n-e\n", status=3)
