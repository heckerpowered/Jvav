"""Exercise delayed machine expansion with the register and stack targets."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile


COMPILER = Path(sys.argv[1]).resolve()
INTRINSIC = Path(__file__).resolve().parents[3] / "stdlib" / "intrinsic"
CONTRACT = INTRINSIC / "architecture.jvav"
STACK = (INTRINSIC / "stack32/stack32.jvav").read_text()
TINY = (INTRINSIC / "tiny8/tiny8.jvav").read_text()
ARM = (INTRINSIC / "aarch64/aarch64.jvav").read_text()
ARM_INTEGER = INTRINSIC / "aarch64/integer.jvav"
ARM_FLOATING = INTRINSIC / "aarch64/floating.jvav"
ARM_FEATURES = INTRINSIC / "aarch64/cpu_feature.jvav"
X86_FEATURES = INTRINSIC / "x86_64/cpu_feature.jvav"


def compile_target(machine, entry, target="stack32", extra="", error=None, inputs=(), features=()):
    with tempfile.TemporaryDirectory() as directory:
        for name, source in (("machine", machine), ("entry", entry), ("extra", extra)):
            Path(directory, name + ".jvav").write_text(source)
        args = [COMPILER, "--locale", "en", "--emit-machine", target, "machine.jvav", CONTRACT, "entry.jvav", "extra.jvav", "-o", "-"]
        args.extend(inputs)
        for feature in features:
            args.extend(("--cpu-feature", feature))
        result = subprocess.run(args, cwd=directory, capture_output=True, timeout=10)
        if error:
            assert result.returncode == 1 and error in result.stderr.decode() and not result.stdout, result
        else:
            assert result.returncode == 0, result.stderr.decode()
        return result.stdout


entry = "fun main(): int { constexpr val let = 0x12345678; return let }"
helper = """
namespace std.intrinsic.stack32
consteval fun byte_at(x: uint32, pos: int): uint8 {
    return (x >> (8 * pos)) as uint8
}
"""
stack = STACK.replace("constant(value) }", """assert(count() == 4)
        if value == 0 { zero() } else { constant(value) }
    }
    consteval fun count(): int { return 4 }""")
start = stack.index("    emit<uint8>(0x03)")
end = stack.index("    push(uint32)", start)
stack = stack[:start] + """    emit<uint8>(0x03)
    for (var i = 0; i < count(); i += 1) {
        val digit = byte_at(value, i)
        emit<uint8>(digit)
    }
""" + stack[end:] + """
instruction(stack32) zero() { emit<uint8>(0x7f); push(uint32) }
"""
assert compile_target(stack, entry, extra=helper) == bytes.fromhex("03 78 56 34 12 ff")
range_stack = stack.replace("var i = 0; i < count(); i += 1", "i in 0..<count()")
assert compile_target(range_stack, entry, extra=helper) == bytes.fromhex("03 78 56 34 12 ff")
assert compile_target(stack, "fun main():int {return 0}", extra=helper) == bytes.fromhex("7f ff")
compile_target(stack.replace("== 4", "== 3"), entry, extra=helper, error="assertion failed")
compile_target(stack.replace("i += 1", "i += 0"), entry, extra=helper, error="execution limit")
compile_target(stack.replace("emit<uint8>(digit)", "emit<uint8>(value)"), entry, extra=helper, error="8-bit")
compile_target(stack.replace("push(uint32)", "pop(uint32)", 2), entry, extra=helper, error="underflow")
compile_target(stack.replace("consteval fun count", "consteval consteval fun count"), entry, extra=helper, error="duplicate")
compile_target(stack, "fun main():int {return count()}", extra=helper, error="undeclared")
compile_target(stack, entry, extra=helper + "var x = 42", error="unsupported")
compile_target(stack.replace("return 4", "return external()"), entry, extra=helper + 'extern "" fun external(): int', error="run-time state")
compile_target(stack, "fun main():int {val x = 1; x = 2; return x}", extra=helper, error="read-only")
compile_target(stack, "fun main():int {let x = 1; return x}", extra=helper, error="undeclared")

program = "fun main(a:int, b:int):int { val sum = a + b; return sum + a }"
start = TINY.index("    override fun add(")
end = TINY.index("    override fun add_carry(")
tiny = TINY[:start] + """    fun add(destination: general, source: general) {
        val n = destination.encoding
        if n < 4 { add(destination, source) } else { assert(false) }
    }
    fun pack(dst: uint32, src: uint32): uint32 { return (dst << 2) | src }
""" + TINY[end:]
tiny = tiny.replace("emit<ubitint(14)>(0x1400 | (destination.encoding << 2) | source.encoding)", """
    val bits = pack(destination.encoding, source.encoding)
    emit<ubitint(14)>(0x1400 | bits)""")
reference = compile_target(TINY, program, "tiny8")
assert compile_target(tiny, program, "tiny8") == reference
compile_target(TINY.replace("adc(destination, right)", "add(destination, right)"), program, "tiny8", error="carry or borrow")
compile_target(TINY.replace("invalidate(carry)", "", 1), program, "tiny8", error="carry or borrow")
compile_target(TINY.replace("sbc(destination, right)", "sub(destination, right)"), program.replace("+", "-"), "tiny8", error="carry or borrow")

registers = "val general: register[] = { r0, r1, r2, r3 }"
inferred = "val pair = { r1, r0 }\n    val general = { pair[1], pair[0], r2, r3, }"
assert compile_target(TINY.replace(registers, inferred), program, "tiny8") == reference
compile_target(TINY.replace(registers, "val general = { r0, 1 }"), program, "tiny8", error="non-void")
compile_target(TINY.replace(registers, "val general = { r0, r0 }"), program, "tiny8", error="overlapping")
compile_target(TINY.replace(registers, inferred.replace("pair[1]", "pair[2]")), program, "tiny8", error="outside")
compile_target(TINY.replace("general", "bool"), program, "tiny8", error="operand type")

child = """
architecture child : tiny8 {
    override fun load(destination: general, slot: stack_slot) {
        assert(pair.length == 2)
        assert(pair[0] == general[1])
        assert(pair[0].encoding == 1)
        restore(destination, slot)
    }
}
"""
assert compile_target(TINY.replace(registers, inferred), program, "child", child) == reference
compile_target(TINY.replace(registers, inferred), program, "child", child.replace("encoding == 1", "encoding == 0"), error="assertion failed")
late = TINY.replace(registers, inferred.replace("pair[1]", "pair[first()]")) + "\nconsteval fun first(): int { return 1 }"
probe = "instruction(tiny8) probe() { emit<ubitint(14)>(general[4].encoding) }"
compile_target(late, program, "tiny8", probe, error="outside")

target = TINY.replace("architecture tiny8", "import std.intrinsic\narchitecture tiny8")
for mode in ("preserving", "zero_extending", "sign_extending", "undefined_upper"):
    alias = f"register wide: uint16 = 0\n    register(write_mode.{mode}) r0 = wide[0..<8]"
    machine = target.replace("register r0: uint8 = 0", alias)
    assert compile_target(machine, program, "tiny8") == reference
    adjacent = machine.replace("register r1: uint8 = 1", "register r1 = wide[8..<16] = 1")
    if mode == "preserving":
        assert compile_target(adjacent, program, "tiny8") == reference
    else:
        compile_target(adjacent, program, "tiny8", error="overwrite")
        compile_target(machine.replace("wide[0..<8]", "wide[8..<16]"), program, "tiny8", error="low register slice")

compile_target(target.replace("in source: general", "in(write_mode.preserving) source: general"), program, "tiny8", error="only an 'out'")
compile_target(target.replace("out destination:", "out(write_mode.zero_extending) destination:"), program, "tiny8", error="low register slice")
mode = "{ write_mode.preserving, write_mode.sign_extending }[0]"
assert compile_target(target.replace("out destination:", f"out({mode}) destination:"), program, "tiny8") == reference
assert compile_target(STACK, "fun main(): int { val a = { 0, 0x12345678 }; return a[a.length - 1] }") == compile_target(STACK, entry)
compile_target(STACK, "fun main(x: int): int { val a = { x }; return a[1] }", error="outside")
compile_target(STACK, "fun main(x: int): int { val a = { x }; return a[a.length] }", error="outside")
compile_target(STACK, "fun main(x: int): int { val a = { { x }, { 1, 2 } }; return a[0][1] }", error="outside")
compile_target(STACK, "consteval fun pick(i:int):int {return {0, 1}[i]} fun main():int {return pick(-1)}", error="outside")

def arm_words(expression, machine=ARM, extra="", target="aarch64", features=(), error=None):
    entry = f"fun main(a: uint64, b: uint64, c: uint64): uint64 {{ return {expression} }}"
    image = compile_target(machine, entry, target, extra, error, (ARM_INTEGER, ARM_FLOATING, ARM_FEATURES, X86_FEATURES), features)
    return [word for word, in struct.iter_unpack("<I", image)]


# Check the encoding independently of which general register the allocator chooses.
def arithmetic(expression):
    return [word for word in arm_words(expression) if word >> 22 not in (0xf9400000 >> 22, 0xf9000000 >> 22) and word != 0xd65f03c0]


assert [w & 0xffe0fc00 for w in arithmetic("a + b")] == [0x8b000000]
assert [w & 0xfffffc00 for w in arithmetic("a + 4095")] == [0x913ffc00]
assert [w & 0xfffffc00 for w in arithmetic("a + 4096")] == [0x91400400]
assert [w >> 24 for w in arithmetic("a + 4097")] == [0xd2, 0x8b]
words = arithmetic("a + 0xfedcba9876543210")
assert [(w >> 5) & 0xffff for w in words[:-1]] == [0x3210, 0x7654, 0xba98, 0xfedc]
assert [w & 0xffe0fc00 for w in arithmetic("a + (b << 3)")] == [0x8b000c00]
without_shifted_add = ARM.replace("right.operation == operation.shift_left &&", "false &&", 1)
assert [w >> 24 for w in arm_words("a + (b << 3)", without_shifted_add) if w >> 24 in (0xd3, 0x8b)] == [0xd3, 0x8b]
minimum = "fun main(a:uint32, b:uint32):uint32 { if (a < b) return a; return b }"
image = compile_target(ARM, minimum, "aarch64", inputs=(ARM_INTEGER, ARM_FLOATING))
words = [word for word, in struct.iter_unpack("<I", image)]
assert any(w & 0xffe0fc00 == 0x1a803000 for w in words)  # csel ..., lo
assert all(w >> 24 not in (0x34, 0x54) for w in words)
assert [w & 0xffe08000 for w in arithmetic("a + b * c")] == [0x9b000000]
assert [w & 0xffe08000 for w in arithmetic("a - b * c")] == [0x9b008000]
assert [w >> 24 for w in arithmetic("a + (b << c)")] == [0x9a, 0x8b]
multiply = next(line for line in ARM.splitlines() if "override fun multiply" in line)
without_multiply = ARM.replace(multiply, "")
assert arm_words("a + b * c", without_multiply) == arm_words("a + b * c")
arm_words("b * c", without_multiply, error="missing machine hook 'multiply'")
derived = "architecture extended : aarch64 {\n" + multiply + "\n}"
assert arm_words("b * c", without_multiply, derived, "extended") == arm_words("b * c")
shared = "fun main(a:uint64, b:uint64):uint64 { val x = b << 3; return (a + x) ^ x }"
image = compile_target(ARM, shared, "aarch64", inputs=(ARM_INTEGER, ARM_FLOATING))
assert list(image[3::4]) == [0xf9, 0xd3, 0xf9, 0x8b, 0xca, 0xf9, 0xd6]

forward = "add(destination, left, right)"
fixed = ARM.replace(forward, "add(destination.use_register(x6), left.use_register(x7), right.use_register(x1))", 1)
assert arm_words("a + b", fixed)[-3] == 0x8b0100e6
conflict = ARM.replace(forward, "add(destination, left.use_register(x1), right.use_register(x1))", 1)
arm_words("a + b", conflict, error="register constraints")
assert arm_words("a + a", conflict)[-3] & 0xffffffe0 == 0x8b010020
two_regs = ARM.replace(next(line for line in ARM.splitlines() if "val allocatable64" in line), "    val allocatable64 = { x0, x1 }")
early = two_regs.replace(forward, "early_add(destination, left, right)", 1) + """
instruction(aarch64) early_add(early out dst: general64, in lhs: general64, in rhs: general64) {
    assert(dst.encoding != lhs.encoding && dst.encoding != rhs.encoding)
    emit<uint32>(0x8b000000 | (rhs.encoding << 16) | (lhs.encoding << 5) | dst.encoding)
}
"""
arm_words("a + b", early, error="register constraints")
arm_words("a + a", early)
arm_words("a + b", early.replace("    assert(dst.", "    consecutive(lhs, rhs, 3)\n    assert(dst."), error="invalid register or memory constraint")
scratch = ", ".join(f"temporary r{i}: allocatable64" for i in range(17))
crowded = ARM + f"\ninstruction(aarch64) crowded({scratch}) {{ val word = 0xd503201f; emit<uint32>(word) }}"
compile_target(crowded, "import std.intrinsic.aarch64\nfun main() { crowded() }", "aarch64", inputs=(ARM_INTEGER, ARM_FLOATING), error="register constraints")
shared_input = two_regs.replace("madd(destination, right.left,", "madd(destination, right.left.use_register(x0),")
assert arm_words("a + a * b", shared_input)[-3] & 0xffffffe0 == 0x9b010000
overlap = two_regs.replace("val allocatable64 = { x0, x1 }", """val allocatable64 = { x0, x1, x2 }
    val first = { x0, x1 }
    val second = { x1, x2 }""")
overlap = overlap.replace("madd(destination, right.left, right.right, left)", "fused(destination, left, left, right.left, right.right)") + """
instruction(aarch64) fused(out dst: general64, in a: first, in alias: second, in b: general64, in c: general64) {
    assert(a.encoding == 1 && alias.encoding == 1)
    emit<uint32>(0x9b000000 | (c.encoding << 16) | (a.encoding << 10) | (b.encoding << 5) | dst.encoding)
}
"""
assert arm_words("a + b * c", overlap)[-3] & 0xffe0fc00 == 0x9b000400
for replacement, diagnostic in (
    ("val n = right.constant; " + forward, "no constant value"),
    ("add(destination, left, right.left)", "no visible binary operation"),
    ("val n = right.encoding; " + forward, "before register allocation"),
    ("emit<uint32>(0)", "before register allocation"),
    ("return", "must define the destination"),
    ("add(destination, destination, right)", "must define the destination"),
    ("add(left, left, right)", "cannot write an input"),
    ("add(destination, left, right.use_register(1))", "requires a register"),
    ("add(destination, left, right.use_register(x1).use_register(x2))", "register constraints"),
    ("add(destination, left, right.use_register(x16))", "missing instruction overload"),
):
    arm_words("a + b", ARM.replace(forward, replacement, 1), error=diagnostic)

overloaded = ARM.replace("val general64", "val low = { x6, x7 }\n    val general64") + """
instruction(aarch64) add(out dst: general64, in lhs: general64, in rhs: low) {
    emit<uint32>(0x8b000000 | (rhs.encoding << 16) | (lhs.encoding << 5) | dst.encoding)
}
"""
arm_words("a + b", overloaded, error="ambiguous machine overload")
for binding in ("val r", "val r: operand"):
    choose_low = binding + " = right.use_register(low); add(destination, left, r)"
    assert (arm_words("a + b", overloaded.replace(forward, choose_low, 1))[-3] >> 16) & 31 in (6, 7)
choose_fixed = "add(destination, left, right.use_register(x4))"
assert (arm_words("a + b", overloaded.replace(forward, choose_fixed, 1))[-3] >> 16) & 31 == 4

# A derived target uses the feature type of the inherited storage layout.
featured = """
import std.intrinsic.aarch64
architecture featured : aarch64 {
    override fun add(dst: operand, lhs: operand, rhs: operand) {
        if (target.supports(cpu_feature.sve)) {
            add(dst.use_register(x12), lhs, rhs)
            return
        }
        add(dst, lhs, rhs)
    }
}
"""
assert arm_words("a + b", extra=featured, target="featured") == arm_words("a + b")
assert arm_words("a + b", extra=featured, target="featured", features=("neon", "sve"))[-3] & 31 == 12
helper = "fun enabled(feature: cpu_feature): bool { return target.supports(feature) }"
through_helper = featured.replace("override fun add", helper + "\n    override fun add").replace("target.supports(cpu_feature.sve)", "enabled(cpu_feature.sve)")
assert arm_words("a + b", extra=through_helper, target="featured", features=("sve", "sve"))[-3] & 31 == 12
assert arm_words("a + b", extra=through_helper, target="featured", features=("sve2",)) == arm_words("a + b")
arm_words("a + b", features=("avx",), error="no CPU feature named 'avx'")
wrong = featured.replace("intrinsic.aarch64", "intrinsic.x86_64").replace(".sve", ".avx")
arm_words("a + b", extra=wrong, target="featured", error="cpu_feature enum")
foreign_override = """
import std.intrinsic.x86_64
architecture foreign : aarch64 {
    override fun enabled(feature: cpu_feature): bool { return false }
}
"""
arm_words("a + b", ARM.replace("override fun add", helper + "\n    override fun add"), foreign_override, error="no matching base declaration")
guarded = ARM.replace("ret()", "guarded_ret()") + """
instruction(aarch64) guarded_ret() {
    assert(target.supports(cpu_feature.neon))
    read(x30)
    emit<uint32>(0xd65f03c0)
}
"""
arm_words("a", guarded, error="assertion failed")
assert arm_words("a", guarded, features=("neon",)) == arm_words("a")
custom = TINY.replace("ret() }", "assert(target.supports(cpu_feature.fast_return)); ret() }")
features = "namespace std.intrinsic.tiny8\nenum cpu_feature { fast_return }"
assert compile_target(custom, program, "tiny8", features, features=("fast_return",)) == reference
compile_target(custom, program, "tiny8", features, error="assertion failed")
print("Machine expansion, instruction selection, register constraints and CPU features passed")
