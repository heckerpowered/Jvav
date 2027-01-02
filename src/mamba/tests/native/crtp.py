"""Check static member substitution and receiver casts with an LLVM-enabled Mamba."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


STATIC = """
class Base<T> {
    static fun execute(): int = T.run()
    static fun execute(value: bool): int = T . run(value)
    static fun echo<U>(value: U): U = value
}
class Task : Base<Task>() {
    static fun run(): int = 42
    static fun run(value: bool): int = value ? 1 : 0
}
class Child : Task() { static fun execute(n: int): int = n }
class Other : Base<Task>() { static fun run(): int = 1 }
class Second : Base<Second>() { static fun run(): int = 2 }
fun main(): int {
    if (Task.execute() != 42 || Child.execute() != 42 || Other.execute() != 42) return 1
    if (Second.execute() != 2 || Base.execute<Task>() != 42) return 2
    if (Task.echo<int>(12) != 12) return 3
    if (Child.execute(7) != 7) return 4
    if (Task . execute(true) != 1) return 5
    return 0
}
"""

INSTANCE = """
class Base<T> {
    var count: int = 0
    fun increment(): T {
        count += 1
        return this as T
    }
    fun execute(): int = (this as T).run()
    fun check(other: Base<T>): int = (this as T).run() + (other as T).run()
}
class Task : Base<Task>() { fun run(): int = 42 }
class Other : Base<Task>() {}
fun through_base(value: Base<Task>): int = value.execute()
"""


def verify(compiler, directory):
    source = directory / "main.jvav"
    program = directory / "program"
    ir = directory / "program.ll"

    def run(text, level, fails=False):
        source.write_text(text, encoding="utf-8")
        subprocess.run([compiler, level, source, "-o", program], check=True)
        result = subprocess.run([program], capture_output=True, text=True)
        if fails:
            assert result.returncode != 0 and "bad_cast" in result.stderr, result
        else:
            assert result.returncode == 0, result

    for method, message in (("", "undeclared function"), ("fun run(): int = 1", "requires an object"),
                            ("private static fun run(): int = 1", "private")):
        source.write_text(f"""
class Base<T> {{ static fun execute(): int = T.run() }}
class Task : Base<Task>() {{ {method} }}
fun main(): int = Task.execute()
""", encoding="utf-8")
        result = subprocess.run([compiler, "--locale", "en", source], capture_output=True, text=True)
        assert result.returncode != 0 and message in result.stderr, result

    for level in ("-O0", "-O2"):
        run(STATIC, level)
        for call in ("Base<Task>().execute()", "Other().execute()", "through_base(Other())", "Task().check(Other())"):
            run(INSTANCE + f"fun main(): int = {call}\n", level, fails=True)
        run(INSTANCE + """
fun main(): int {
    val task = Task()
    val value = task.increment().increment().execute()
    return value + task.count - 44
}
""", level)

    subprocess.run([compiler, "-O2", "--emit-llvm", source, "-o", ir], check=True)
    main = re.search(r"^define [^\n]*@main\(.*?^\}", ir.read_text(), re.M | re.S)
    assert main
    assert not re.search(r'call .*@"Base\$(increment|execute)\$T\d+"', main[0])
    assert "cast.bases" not in main[0] and ".jvav.same.type" not in main[0]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        verify(Path(sys.argv[1]).resolve(), Path(temp))
