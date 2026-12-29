"""Check the direct-call exception ABI on both native register targets."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


SOURCE = """
enum fault { bad, missing }
class Box(val n: int)
class Bounded {
    val n: int
    Bounded(n: int) {
        if (n < 0) throw fault.bad
        this.n = n
    }
}
[export] fun local_value(n: int): int {
    try {
        val x = Bounded(n)
        return x.n
    } catch (fault.bad) { return -1 }
}
var cell = 42
fun one(x: int): Box {
    if (x < 0) throw fault.missing
    return Box(x)
}
fun two(x: int): Box {
    if (x == 0) throw fault.bad
    return one(x)
}
fun checked(p: int*): int* {
    if (p == null) throw fault.missing
    return p
}
fun valid(ok: bool): int* {
    if (!ok) throw fault.bad
    return &cell
}
fun nullable(ok: bool): int* {
    if (!ok) throw fault.missing
    return null
}
fun reference(ok: bool): ref int {
    if (!ok) throw fault.bad
    return ref cell
}
fun maybe(ok: bool): Box? {
    if (!ok) throw fault.missing
    return null
}
fun message(ok: bool): string {
    if (!ok) throw fault.missing
    return ""
}
[export] fun boundary(x: int): Box = one(x)
fun unchecked(p: int*, ok: bool): int* {
    if (!ok) throw fault.bad
    return p
}
[export] fun use_checked(p: int*): int* = try? checked(p) ?: null
"""


def verify(compiler, directory, arch):
    path = directory / "niches.jvav"
    path.write_text(SOURCE)
    args = [compiler, "--locale", "en", "--target", arch + "_linux", path]
    ir = directory / "niches.ll"
    subprocess.run([*args, "-O0", "--emit-llvm", "-o", ir], check=True)
    text = ir.read_text()
    for name in ("one", "checked", "valid", "reference", "maybe", "message"):
        match = re.search(r"^define ptr @" + name + r"\(([^)]*)\)", text, re.M)
        assert match and "," not in match[1], (arch, name)
    for name in ("two", "nullable", "unchecked"):
        assert "define { ptr, i32 } @" + name + "(" in text, (arch, name)
    assert "define ptr @boundary(i32 %x, ptr %exception.out)" in text
    for name, depth in (("message", 1), ("maybe", 2)):
        body = text.split("define ptr @" + name + "(", 1)[1].split("\n}", 1)[0]
        assert f"ret ptr @.jvav.none.{depth}" in body, (arch, name, body)
    assert "jvav.single_exception" not in text and "jvav.exception_exit" not in text

    # The failure edge owns no result. No escaping owner is needed
    # for a value whose only use is a private field on success.
    subprocess.run([*args, "-O3", "--emit-llvm", "-o", ir], check=True)
    body = re.search(r"^define [^\n]* @local_value\([^}]*?\n}", ir.read_text(), re.M)
    assert body and not re.search(r"\bcall\b(?![^\n]*@llvm\.)", body[0]), (arch, body[0] if body else "missing local_value")

    obj = directory / "niches.o"
    subprocess.run([*args, "-O2", "-c", "-o", obj], check=True)
    asm = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", obj], text=True)
    body = asm.split("<checked>:", 1)[1].split("\n\n", 1)[0]
    # The checked pointer and exception both map to the original argument.
    # No independent status needs to be produced in the second register.
    assert "ret" in body and not re.search(r"\b(?:[er]dx|[wx]1)\b", body), (arch, body)
    print(arch, "exception niches passed")


if __name__ == "__main__":
    if len(sys.argv) != 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        for arch in ("x86_64", "aarch64"):
            verify(Path(sys.argv[1]).resolve(), Path(tmp), arch)
