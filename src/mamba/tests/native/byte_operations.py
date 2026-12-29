"""Check that native byte operations keep their overlap and source contracts."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


SOURCE = """import std.memory
unsafe fun duplicate(dst: byte*, src: view byte*, count: usize) { unsafe { copy_bytes(dst, src, count) } }
unsafe fun slide(dst: byte*, src: view byte*, count: usize) { unsafe { move_bytes(dst, src, count) } }
unsafe fun paint(dst: byte*, value: byte, count: usize) { unsafe { fill_bytes(dst, value, count) } }
unsafe fun paint_block(dst: byte*, value: byte) { unsafe { fill_bytes(dst, value, 16384) } }
unsafe fun replace_all(dst: byte*, src: view byte*, count: usize) {
    unsafe {
        fill_bytes(dst, 0, count)
        copy_bytes(dst, src, count)
    }
}
unsafe fun replace_part(dst: byte*, src: view byte*, count: usize, used: usize) {
    unsafe {
        fill_bytes(dst, 0, count)
        copy_bytes(dst, src, used)
    }
}
unsafe fun replace_overlapping(dst: byte*, src: view byte*, count: usize) {
    unsafe {
        fill_bytes(dst, 0, count)
        move_bytes(dst, src, count)
    }
}
"""

REPLACEMENT = """namespace std.memory
unsafe fun copy_bytes(dst: byte*, src: view byte*, count: usize) {}
unsafe fun move_bytes(dst: byte*, src: view byte*, count: usize) {}
unsafe fun fill_bytes(dst: byte*, value: byte, count: usize) {}
"""


def verify(compiler):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "calls.jvav"
        source.write_text(SOURCE)
        replacement = source.with_name("override.jvav")
        replacement.write_text(REPLACEMENT)

        def compile_bytes(target, mode, *additional):
            output = source.with_suffix(".ll" if mode == "--emit-llvm" else ".o")
            subprocess.run([compiler, "--locale", "en", "-O3", "--target", target, mode, source, *additional, "-o", output], check=True)
            return output

        def body(ir, name):
            return re.search(r"^define [^\n]*@" + name + r"\(.*?^}", ir, re.M | re.S)[0]

        routines = {"duplicate": "memcpy", "slide": "memmove", "paint": "memset"}
        for arch in ("x86_64", "aarch64"):
            for platform in ("linux", "windows", "darwin"):
                target = arch + "_" + platform
                ir = compile_bytes(target, "--emit-llvm").read_text()
                for name, routine in routines.items():
                    assert "@llvm." + routine + "." in body(ir, name), (target, body(ir, name))
                block = body(ir, "paint_block")
                assert "@llvm.memset." in block, (target, block)
                assert ("store <16 x i8>" in block) == (target == "aarch64_darwin"), (target, block)
                full_copy = body(ir, "replace_all")
                assert "@llvm.memcpy." in full_copy and "@llvm.memset." not in full_copy, (target, full_copy)
                for name in ("replace_part", "replace_overlapping"):
                    assert "@llvm.memset." in body(ir, name), (target, body(ir, name))
            for platform in ("freestanding", "uefi"):
                target = arch + "_" + platform
                obj = compile_bytes(target, "-c")
                imports = subprocess.check_output(["llvm-nm", "-u", obj], text=True)
                assert not any(fn in imports for fn in routines.values()), (target, imports)

        # Same names and signatures do not make an application overload a builtin.
        ir = compile_bytes("x86_64_linux", "--emit-llvm", replacement).read_text()
        for name in routines:
            code = body(ir, name)
            assert "store " not in code and "call " not in code, code


if __name__ == "__main__":
    verify(sys.argv[1])
