"""Check architecture-local record values against the tiny8 reference encoding."""

from pathlib import Path
import subprocess
import sys
import tempfile


COMPILER = Path(sys.argv[1]).resolve()
INTRINSIC = Path(__file__).resolve().parents[3] / "stdlib" / "intrinsic"
TINY = (INTRINSIC / "tiny8/tiny8.jvav").read_text()
ENTRY = "fun main(): int { return 0x12345678 }"


def compile_target(source, target="tiny8", extra="", entry=ENTRY, error=None):
    with tempfile.TemporaryDirectory() as directory:
        for name, text in (("target", source), ("extra", extra), ("entry", entry)):
            Path(directory, name + ".jvav").write_text(text)
        args = [COMPILER, "--locale", "en", "--emit-machine", target, "extra.jvav", INTRINSIC / "architecture.jvav", "entry.jvav", "target.jvav", "-o", "-"]
        result = subprocess.run(args, cwd=directory, capture_output=True, timeout=10)
        if error:
            assert result.returncode == 1 and not result.stdout and error in result.stderr.decode(), result
        else:
            assert result.returncode == 0, result.stderr.decode()
        return result.stdout


record = """
    struct memory_operand {
        val base: general
        var displacement: int32
    }

    fun base_encoding(address: memory_operand): uint32 {
        return address.base.encoding
    }
"""
source = TINY.replace("    override fun copy", record + "\n    override fun copy")
original = "emit<ubitint(14)>(0x1000 | (destination.encoding << 8) | value)"
computed = """
    var address = memory_operand(destination, 8 as int32)
    val saved = address
    address.displacement += 2
    assert(saved.displacement == 8)
    assert(address.displacement == 10)
    assert(address.base.encoding == destination.encoding)
    emit<ubitint(14)>(0x1000 | (base_encoding(address) << 8) | value)
"""
assert original in source
source = source.replace(original, computed)
reference = compile_target(TINY)
assert reference and compile_target(source) == reference
assert compile_target(source.replace("var address =", "var address: memory_operand =")) == reference
rebind = source.replace("val base:", "var base:").replace("address.displacement += 2", """
    address.base = r3
    assert(address.base.encoding == 3)
    address.base = destination
    address.displacement += 2
""")
assert compile_target(rebind) == reference

derived = """
architecture inherited : tiny8 {
    override fun finish() {
        var address = memory_operand(r2, 1)
        address.displacement = -1
        assert(address.displacement == -1)
        assert(base_encoding(address) == 2)
        ret()
    }
}
"""
assert compile_target(source, "inherited", derived) == reference
compile_target(source.replace("val base:", "base:"), error="must start with 'val' or 'var'")
compile_target(source.replace("var displacement:", "var base:"), error="duplicate machine declaration 'base'")
compile_target(source.replace("var displacement: int32", "var displacement: unknown"), error="invalid architecture struct field type")
compile_target(source.replace("var address =", "var address: unknown ="), error="unknown type 'unknown'")
compile_target(source.replace("address.displacement += 2", "address.base = destination"), error="read-only field 'base'")
compile_target(source.replace("var address =", "val address ="), error="writable local struct")
compile_target(source.replace("return address.base.encoding", "address.displacement = 0; return address.base.encoding"), error="writable local struct")
compile_target(source.replace("memory_operand(destination, 8 as int32)", "memory_operand(destination)"), error="wrong number of arguments")
compile_target(source.replace("memory_operand(destination,", "memory_operand(0,"), error="requires a register from 'general'")
restricted = source.replace("struct memory_operand", "val low = { r0, r1 }; struct memory_operand").replace("val base: general", "val base: low")
compile_target(restricted, error="requires a register from 'low'")
compile_target(source.replace("address.base.encoding", "address.unknown"), error="has no member 'unknown'")
compile_target(source.replace("saved.displacement == 8", "saved == address"), error="operator '==' cannot be applied to memory_operand and memory_operand")
compile_target(source, entry="fun main(): int { val x = memory_operand(0, 1); return 0 }", error="undeclared function 'memory_operand'")
