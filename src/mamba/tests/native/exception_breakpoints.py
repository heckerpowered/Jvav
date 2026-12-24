"""Native exception sites. Pass --lldb to check source stops on a local POSIX host."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


CAUGHT = """enum failure { first, second }
fun reject(reason: failure): int {
    throw reason
}
fun main(): int {
    try { return reject(failure.second) }
    catch (failure.first) { return 3 }
    catch (e: failure) {
        if (e == failure.second) return 0
        return 4
    }
}
"""

CHECK = """fun read(value: int?): int {
    return value!!
}
fun main(): int = read(null)
"""

ASYNC = """import std.concurrency.async
enum failure { expected }
async fun first(): awaitable<int> {
    await yield_now()
    throw failure.expected
}
async fun second(): awaitable<int> {
    await yield_now()
    throw failure.expected
}
async fun main(): awaitable<int> {
    val one = first()
    val two = second()
    discard try? await two
    return await one
}
"""


def verify(compiler, root, debug):
    def compile_source(source, output, mode, *flags):
        env = dict(os.environ, MAMBA_DEBUG_EXCEPTIONS=mode)
        subprocess.run([compiler, "--locale", "en", *flags, source, "-o", output], check=True, env=env)

    def check_stop(name, text, mode, hook, line, error=None):
        source = root / (name + ".jvav")
        source.write_text(text, encoding="utf-8")
        ir = source.with_suffix(".ll")
        compile_source(source, ir, mode, "-g", "-O0", "--emit-llvm")
        code = ir.read_text(encoding="utf-8")
        assert ".jvav.debug.site" not in code
        assert set(re.findall(r"define internal void @__jvav_debug_(\w+?)_", code)) == {hook}
        assert (".jvav.debug.exception" in code) == (mode == "uncaught")
        if not debug:
            return
        obj = source.with_suffix(".o")
        program = root / name
        compile_source(source, obj, mode, "-g", "-O0", "-c")
        subprocess.run(["cc", obj, "-o", program], check=True)
        run = subprocess.run([program], capture_output=True, text=True, timeout=15)
        assert run.returncode == int(bool(error)), run
        if error:
            assert error in run.stderr, run
        commands = ["breakpoint set -r '^__jvav_debug_" + hook + "_' -K false", "run"]
        if line:
            commands.append("continue")
        args = [item for command in commands for item in ("-o", command)]
        log = subprocess.check_output(["lldb", "--no-lldbinit", "--batch", program, *args], text=True, timeout=30)
        assert log.count("stop reason = breakpoint") == int(bool(line)), log
        if line:
            assert re.search(r"frame #0: .*__jvav_debug_" + hook + r"_.*" + re.escape(source.name) + ":" + str(line) + r"\b", log), log

    check_stop("caught", CAUGHT, "uncaught", "uncaught", None)
    check_stop("thrown", CAUGHT, "all", "throw", 3)
    check_stop("runtime", CHECK, "runtime", "check", 2, "empty_optional")
    check_stop("suspended", ASYNC, "uncaught", "uncaught", 5, "failure.expected")
    source = root / "release.jvav"
    source.write_text(CAUGHT, encoding="utf-8")
    ir = source.with_suffix(".ll")
    for mode, flags in [("uncaught", ["-O0"]), ("uncaught", ["-O2"]), ("all", ["-g", "-O2"]), ("none", ["-g", "-O0"])]:
        compile_source(source, ir, mode, "--emit-llvm", *flags)
        code = ir.read_text(encoding="utf-8")
        assert "__jvav_debug_" not in code and ".jvav.debug." not in code


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[2:] not in ([], ["--lldb"]) or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba [--lldb], with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp), "--lldb" in sys.argv)
