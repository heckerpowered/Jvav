"""Run with an LLVM-enabled Mamba and a host C linker on macOS or Linux."""

from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent


def verify(compiler, directory, flags):
    def source(name, text):
        path = directory / (name + ".jvav")
        path.write_text(text + "\n", encoding="utf-8")
        return path

    def emit(files, *mode, locale="en", output="case.o"):
        path = directory / output
        subprocess.run([compiler, "--locale", locale, *flags, *mode, *files, "-o", path], check=True)
        return path

    def run(files, status=0, error="", output="", locale="en"):
        obj = emit(files, "-c", locale=locale)
        exe = directory / "program"
        libraries = ["-ldl"] if sys.platform == "linux" else []
        subprocess.run(["cc", obj, *libraries, "-o", exe], check=True)
        result = subprocess.run([exe], capture_output=True, text=True, encoding="utf-8")
        assert result.returncode == status, (files, result)
        assert result.stderr == error, (files, result)
        assert re.fullmatch(output, result.stdout), (files, result)

    # The packaged AArch64 selector exhausted the compiler stack on this carry chain.
    wide = HERE / "wide_integers.jvav"
    if platform.machine().lower() not in ("arm64", "aarch64"):
        emit([wide], "-c", "--target", "aarch64_linux")
    run([wide, source("wide_main", "fun main(): int = check_wide_integers()")])
    print("Wide integer call, carry and wraparound passed")

    ordinary = source("plain", "fun main(): int = 7")
    run([ordinary], 7)
    ir = emit([ordinary], "--emit-llvm", output="plain.ll").read_text()
    assert "report_uncaught_exception" not in ir

    # A caller can use a local slot across a factory, handle alias and view
    # without changing the last-release semantics of the destructor.
    local = source("local_class", """var total = 0
class Box(val n: int = 40) {
    var extra = 0
    init { extra = n + 1 }
    ~Box() { total += extra }
}
fun read(value: view Box): int = value.n
fun make(): Box = Box(n: 40)
fun main(): int {
    {
        val a = make()
        val b = a
        if (read(a) != 40 || b.extra != 41) return 1
        total = 1
    }
    return total
}""")
    hierarchy = source("local_hierarchy", """class Base(val n: int) {
    virtual fun read(): int = n
}
class Child(n: int) : Base(n) {
    override fun read(): int = n + 1
}
class Leaf(n: int) : Child(n) {
    override fun read(): int = n + 2
}
fun read(value: Base): int = value.read()
fun main(): int = read(Leaf(40))""")
    for example in (local, hierarchy):
        run([example], 42)
        path = example.with_suffix(".ll")
        subprocess.run([compiler, "--emit-llvm", "-O2", example, "-o", path], check=True)
        main = re.search(r"^define [^\n]*@main\(.*?^}", path.read_text(), re.M | re.S)
        assert main and "ret i32 42" in main[0] and " call " not in main[0], main[0] if main else path.read_text()
    print("Local class lifetime and dispatch through a known concrete type passed")

    # Include a real main with implicit return 0, multiple try expressions and buffered output.
    crypto = HERE / "crypto_main.jvav"
    digits = 2 * (28 + len("你好，Jvav".encode()))
    for files in ([crypto], [crypto, wide]):
        run(files, output=rf"Encrypted packet: [a-f0-9]{{{digits}}}\n")

    # The OS supplies the source parameters and receives the original return value.
    success = source("success", """enum app_error { invalid }
fun main(argc: int, argv: view char8**): int {
    if (argc != 1 || argv == null) throw app_error.invalid
    return argc + 22
}""")
    run([success], 23)

    # The standard library sees identical arguments in an object linked by the
    # system linker and a direct executable with Jvav's own startup code.
    argv_source = HERE / "arguments.jvav"
    linked = directory / "args-linked"
    obj = emit([argv_source], "-c")
    subprocess.run(["cc", obj, "-o", linked], check=True)
    direct = emit([argv_source], output="args-direct")
    for program in (linked, direct):
        for args, code in [([], 0), (["你好", "", "two words", "-v"], 0), ([b"\xff"], 5)]:
            result = subprocess.run([program, *args], capture_output=True)
            assert result.returncode == code, (program, args, result)

    throwing_args = source("throwing_args", '''import std.system.command_line
fun main(): int {
    val args = try arguments()
    return args.size() as int
}''')
    program = emit([throwing_args], output="throwing-args")
    assert subprocess.run([program, "first", "second"]).returncode == 2
    print("Native process arguments, empty values, UTF-8 and throwing main passed")

    # Only the OS entry receives the wrapper. Calls from Jvav still propagate to their caller.
    recursive = source("recursive", """enum app_error { stopped }
var nested = false
fun main(): int {
    if (nested) throw app_error.stopped
    nested = true
    try { return main() }
    catch (app_error.stopped) { return 7 }
}""")
    run([recursive], 7)

    caller = source("caller", "fun main(): int = try other()")
    other = source("other", """enum other_failure { code }
fun other(): int { throw other_failure.code }""")
    run([caller, other], 1, "uncaught exception 'other_failure.code'\n")

    void_main = source("void_main", """enum app_error { abort }
fun main() { throw app_error.abort }""")
    run([void_main], 1, "未捕获的异常 'app_error.abort'\n", locale="zh-CN")

    dynamic = source("dynamic", """extern "C" dynamic import "jvav_entry_missing_for_regression.so!unavailable"
fun unavailable(): int
fun main(): int = unavailable()""")
    run([dynamic], 1, "uncaught exception 'dynamic_import_error'\n")

    # A pending print without a newline must be flushed on the exceptional exit too.
    flush = source("flush", """import std.io
import std.cryptography
fun main(): int {
    if (!print("before")) return 4
    val data = try crypto_bytes.from_hex("0z")
    if (!println(data.to_hex())) return 5
}""")
    run([flush], 1, "uncaught exception 'std.cryptography.crypto_error.invalid_hex'\n", "before")

    explicit = source("explicit_noexcept", """enum app_error { failed }
noexcept fun main(): int { throw app_error.failed }""")
    result = subprocess.run([compiler, "--locale", "en", explicit], capture_output=True, text=True)
    assert result.returncode == 1 and "noexcept" in result.stderr, result
    print("Native entry, status, cleanup and exception diagnostics passed")


if __name__ == "__main__":
    if len(sys.argv) < 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba [compiler flags], with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp), sys.argv[2:] or ["-g", "-O0"])
