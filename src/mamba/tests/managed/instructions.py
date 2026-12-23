"""Compile direct JVM and MSIL instructions. Run with Mamba, a JDK and .NET 8."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
JVM = r'''
import std.intrinsic.jvm
var counter = 0

fun sum(a: int, b: int): int { iload_0(); iload_1(); iadd(); ireturn() }
fun wide(a: int64, b: int): int64 { lload_0(); iload_2(); i2l(); ladd(); lreturn() }
fun twice(x: double): double { dload(x); dup2(); dadd(); dreturn() }
fun two_f32(x: float): float {
    iconst_1(); newarray(float); dup(); iconst_0(); fload(x); fastore()
    iconst_0(); faload(); dup(); fadd(); freturn()
}
fun literal(): int64 { ldc2_w(0x12345678abcdef); lreturn() }
fun floating(): double { ldc(2.5); f2d(); ldc2_w(3.0); dmul(); dreturn() }
fun text(): string { ldc_w("世界𐐀"); areturn() }
fun mixed(a: int): int {
    var result = a + 2
    iload(result); bipush(-1); iadd(); istore(result)
    iinc_w(result, 300)
    return result
}
fun viaCall(x: int): int { iload(x); sipush(1000); invokestatic(sum); ireturn() }
fun update(x: int) { iload(x); putstatic(counter); return_() }
fun current(): int { getstatic(counter); ireturn() }
fun arrayValue(x: int): int {
    iconst_1(); newarray(int); dup(); iconst_0(); iload_0(); iastore()
    iconst_0(); iaload(); ireturn()
}
fun matrix(): int {
    iconst_2(); iconst_3(); multianewarray(int[][], 2)
    iconst_1(); aaload(); arraylength(); ireturn()
}
fun scratch(n: int): double {
    ldc(int[]); pop(); ldc(string); pop()
    iconst_1(); newarray(6); astore_1()
    iload_0(); ifeq(zero)
    ldc(3.5); fstore_2(); goto(done)
    label(zero); fconst_1(); fstore_2()
    label(done); aload_1(); iconst_0(); fload_2(); fastore()
    aload_1(); iconst_0(); faload(); fstore_w(300); fload_w(300); f2d(); dreturn()
}
fun prefixed(n: int): int {
    iload_0(); wide(istore, 256); wide(iinc, 256, -200); wide(iload, 256); ireturn()
}
fun scopes(n: int): int {
    var total = 0
    for (var i = 0; i < n; i += 1) {
        iload(total); iload(i); iadd(); istore(total)
    }
    return total
}
fun radices(): int { bipush(0b101010); bipush(010); iadd(); bipush(0xF8); iadd(); ireturn() }
using Percent = int[0..100]
fun readRange(n: Percent): int { iload(n); ireturn() }
forceinline fun outer(n: int): int { iload_0(); invokestatic(inner); ireturn() }
forceinline fun inner(n: int): int { iload_0(); istore_1(); iinc(1, 1); iload_1(); ireturn() }
fun nested(n: int): int {
    iload_0(); istore_1()
    iload_0(); invokestatic(outer); iload_1(); iadd(); ireturn()
}
fun shuffle(x: int): int {
    iload_0(); lconst_1(); dup2_x1(); pop2(); i2l(); ladd(); l2i(); ireturn()
}
fun loop(n: int): int {
    var total = 0
    label(next)
    iload(n); ifle(done)
    iload(total); iload(n); iadd(); istore(total)
    iinc(n, -1); goto(next)
    label(done); iload(total); ireturn()
}
forceinline fun choose(n: int): int {
    iload_0()
    tableswitch(other, -1, first, second)
    label(first); ldc(101); goto(done)
    label(second); bipush(42); goto(done)
    label(other); iconst_m1()
    label(done); ireturn()
}
fun sparse(n: int): int {
    iload(n); lookupswitch(other, -42, first, 60000, second)
    label(first); iconst_1(); ireturn()
    label(second); iconst_2(); ireturn()
    label(other); iconst_0(); ireturn()
}
fun paired(a: int, b: int): int { return 10 + choose(a) + choose(b) }
'''

MSIL = r'''
import std.intrinsic.msil
var counter = 0

fun sum(a: int, b: int): int { ldarg_0(); ldarg_1(); add(); ret() }
fun wide(a: int64, b: int): int64 { ldarg_0(); ldarg_1(); conv_i8(); add(); ret() }
fun twice(x: double): double { ldarg(x); dup(); add(); ret() }
fun two_f32(x: float): float {
    ldc_i4_1(); newarr(float); dup(); ldc_i4_0(); ldarg(x); stelem_r4()
    ldc_i4_0(); ldelem_r4(); dup(); add(); ret()
}
fun literal(): int64 { ldc_i8(0x12345678abcdef); ret() }
fun floating(): double { ldc_r4(2.5); conv_r8(); ldc_r8(3.0); mul(); ret() }
fun text(): string { ldstr("世界𐐀"); ret() }
fun mixed(a: int): int {
    var result = a + 2
    ldloc(result); ldc_i4_s(-1); add(); ldc_i4(300); add(); stloc_s(result)
    return result
}
fun viaCall(x: int): int { ldarg(x); ldc_i4(1000); call(sum); ret() }
fun update(x: int) { ldarg_s(x); stsfld(counter); ret() }
fun current(): int { ldsfld(counter); ret() }
fun arrayValue(x: int): int {
    ldc_i4_1(); newarr(int); dup(); ldc_i4_0(); ldarg_0(); stelem_i4()
    ldc_i4_0(); ldelem(int); ret()
}
fun indirect(x: int): int {
    ldtoken(sum); pop(); ldtoken(counter); pop(); ldtoken(int); pop()
    ldarg_0(); ldc_i4(13); ldftn(sum); calli(sum); ret()
}
fun addresses(x: int): int {
    var item = 3
    ldloca(item); initobj(int)
    ldloca_s(item); ldarga_s(x); cpobj(int)
    ldsflda(counter); ldloca(item); ldobj(int); stind_i4()
    ldc_i4_1(); newarr(int); ldc_i4_0(); ldelema(int)
    dup(); ldsfld(counter); stobj(int); ldind_i4(); ret()
}
fun boxed(x: int): int {
    ldarg_0(); box(int); unbox(int); ldind_i4()
    box(int); unbox_any(int); ret()
}
fun transfer(a: int, b: int): int { jmp(sum) }
fun tailCall(x: int): int { ldarg_0(); ldc_i4_2(); tail_(); call(sum); ret() }
fun references(x: int): int {
    ldarga_s(x); mkrefany(int); dup(); refanytype(); pop()
    refanyval(int); unaligned_(1); volatile_(); ldind_i4()
    volatile_(); stsfld(counter)
    ldc_i4_1(); newarr(int); dup(); ldc_i4_0(); volatile_(); ldsfld(counter); stelem_i4()
    ldc_i4_0(); readonly_(); ldelema(int); ldobj(int); ret()
}
fun hostValues(): int {
    ldtoken(System.Single[]); pop(); ldtoken(System.IntPtr); pop()
    ldc_i4_1(); newarr(System.IntPtr); ldc_i4_0(); ldelema(System.IntPtr)
    dup(); ldc_i4(20); conv_i(); stind_i(); ldind_i(); conv_i4()
    ldc_i4_1(); newarr(System.Single); dup(); ldc_i4_0(); ldc_r4(22.5); stelem_r4()
    ldc_i4_0(); ldelem_r4(); conv_i4(); add(); ret()
}
fun leaveStack(n: int): int {
    ldarg_0(); leave_s(done)
    label(done); ldc_i4_1(); ret()
}
fun scopes(n: int): int {
    var total = 0
    for (var i = 0; i < n; i += 1) {
        ldloc(total); ldloc(i); add(); stloc(total)
    }
    return total
}
fun radices(): int { ldc_i4_s(0b101010); ldc_i4_s(010); add(); ldc_i4_s(0xF8); add(); ret() }
using Percent = int[0..100]
fun readRange(n: Percent): int { ldarg(n); ret() }
forceinline fun outer(n: int): int { ldarg_0(); call(inner); ret() }
forceinline fun inner(n: int): int { ldarg_0(); ldc_i4_1(); add(); ret() }
fun nested(n: int): int { ldarg_0(); call(outer); ldarg_0(); add(); ret() }
fun loop(n: int): int {
    var total = 0
    label(next)
    ldarg(n); ldc_i4_0(); ble_s(done)
    ldloc(total); ldarg(n); add(); stloc(total)
    ldarg(n); ldc_i4_1(); sub(); starg(n); br(next)
    label(done); ldloc(total); ret()
}
forceinline fun choose(n: int): int {
    ldarg_0(); ldc_i4_1(); add()
    switch(first, second)
    ldc_i4_m1(); br_s(done)
    label(first); ldc_i4(101); br_s(done)
    label(second); ldc_i4_s(42)
    label(done); ret()
}
fun sparse(n: int): int {
    ldarg_0(); ldc_i4(-42); beq(first)
    ldarg_0(); ldc_i4(60000); ceq(); brtrue_s(second)
    ldc_i4_0(); ret()
    label(first); ldc_i4_1(); ret()
    label(second); ldc_i4_2(); ret()
}
fun paired(a: int, b: int): int { return 10 + choose(a) + choose(b) }
'''

CHECKS = [
    "Calc.sum(18, 24) == 42", "Calc.wide(4294967296L, 3) == 4294967299L",
    "Calc.twice(1.25) == 2.5", "Calc.two_f32(1.25f) == 2.5f", "Calc.literal() == 0x12345678abcdefL", "Calc.floating() == 7.5",
    "Calc.mixed(41) == 342", "Calc.viaCall(1) == 1001", "Calc.current() == 19", "Calc.arrayValue(29) == 29",
    "Calc.loop(9) == 45", "Calc.loop(0) == 0", "Calc.choose(-1) == 101", "Calc.choose(0) == 42", "Calc.choose(5) == -1",
    "Calc.sparse(-42) == 1", "Calc.sparse(60000) == 2", "Calc.sparse(0) == 0", "Calc.paired(0, -1) == 153",
    "Calc.nested(20) == 41", "Calc.scopes(10) == 45", "Calc.radices() == 42", "Calc.readRange(42) == 42",
]

INVALID = {
    "jvm": [
        ("iadd(); ireturn()", "stack underflow"),
        ("dconst_1(); dup(); pop2(); ireturn()", "stack underflow"),
        ("iconst_1(); lreturn()", "method signature"),
        ("bipush(128); ireturn()", "range"),
        ("iload_1(); ireturn()", "local slot"),
        ("iload_0(); ifeq(maybe); iconst_1(); istore_1(); label(maybe); iload_1(); ireturn()", "local slot"),
        ("iconst_1(); istore_2(); var v = n; iload_2(); ireturn()", "local slot"),
        ("lconst_1(); lstore_1(); iconst_1(); istore_2(); iload_0(); ireturn()", "local slot"),
        ("lconst_1(); lstore_w(65534); iload_0(); ireturn()", "local slot"),
        ("iconst_1(); istore(256); iload_0(); ireturn()", "local slot"),
        ("wide(iadd, 1); ireturn()", "unsupported instruction"),
        ("wide(iload, 65535); ireturn()", "local slot"),
        ("val v = n; iconst_1(); istore(1); iload_0(); ireturn()", "read-only variable"),
        ("val v = n; iinc(v, 1); iload_0(); ireturn()", "read-only variable"),
        ("if n > 0 var local = n; iload(local); ireturn()", "local slot"),
        ("if n > 0 { var local = n }; iload(1); ireturn()", "local slot"),
        ("goto(missing); iconst_1(); ireturn()", "label"),
        ("label(x); label(x); iconst_1(); ireturn()", "label"),
        ("iload_0(); ifeq(x); iconst_1(); label(x); iconst_1(); ireturn()", "incompatible stacks"),
        ("invokedynamic(1); ireturn()", "unsupported instruction"),
        ("ldc2_w(3); pop(); ireturn()", "stack underflow"),
        ("iconst_1(); newarray(int); iconst_0(); daload(); ireturn()", "stack underflow"),
        ("iconst_1(); multianewarray(int[], 2); ireturn()", "range"),
        ("iload_0(); lookupswitch(x, 2, x, 2, x); label(x); iconst_0(); ireturn()", "range"),
    ],
    "msil": [
        ("add(); ret()", "stack underflow"),
        ("ldc_i8(1); ldc_i4_1(); add(); ret()", "stack underflow"),
        ("ldc_i4_1(); ldc_i4_2(); ret()", "method signature"),
        ("ldc_i4_s(-129); ret()", "range"),
        ("ldloc_0(); ret()", "local slot"),
        ("val v = n; ldloca_s(v); ldind_i4(); ret()", "read-only variable"),
        ("val v = n; ldloca(0); ldind_i4(); ret()", "read-only variable"),
        ("val v = n; ldc_i4_1(); stloc_0(); ldloc_0(); ret()", "read-only variable"),
        ("if n > 0 var local = n; ldloc(local); ret()", "local slot"),
        ("if n > 0 { var local = n }; ldloc_0(); ret()", "local slot"),
        ("br(missing); ldc_i4_1(); ret()", "label"),
        ("label(x); label(x); ldc_i4_1(); ret()", "label"),
        ("ldarg_0(); brfalse(x); ldc_i4_1(); label(x); ldc_i4_1(); ret()", "incompatible stacks"),
        ("calli(1); ret()", "range"),
        ("ldarg_0(); ldarg_0(); calli(bad); ret()", "stack underflow"),
        ("ldarga(0); ldind_i8(); ret()", "stack underflow"),
        ("ldarg_0(); conv_i(); ldind_i4(); ret()", "stack underflow"),
        ("ldarga(n); conv_i(); ret()", "stack underflow"),
        ("ldarga(0); mkrefany(int); refanyval(double); ret()", "stack underflow"),
        ("ldc_i4_1(); newarr(int); ldc_i4_0(); readonly_(); ldelema(int); ldc_i4_1(); stind_i4(); ret()", "stack underflow"),
        ("ldarga(0); unaligned_(3); ldind_i4(); ret()", "range"),
        ("ldarga(0); volatile_(); label(x); ldind_i4(); ret()", "range"),
        ("volatile_(); volatile_(); ret()", "range"),
        ("tail_(); call(bad); nop(); ret()", "range"),
        ("ldc_i4_1(); ldc_i4_2(); tail_(); call(bad); ret()", "stack underflow"),
        ("ldc_i4_1(); jmp(bad)", "stack underflow"),
        ("ldc_i4_1(); newarr(System.Single); ldc_i4_0(); ldelem_i(); ret()", "stack underflow"),
    ],
}


def verify(directory, compiler, target):
    def run(*command):
        subprocess.run(command, cwd=directory, check=True, timeout=90)

    source = directory / "Calc.jvav"
    source.write_text(JVM if target == "jvm" else MSIL, encoding="utf-8")
    emit = [compiler, "--locale", "en", "--emit-" + target, source]
    run(*emit)
    if target == "jvm":
        checks = [*CHECKS, 'Calc.text().equals("世界𐐀")', "Calc.matrix() == 3", "Calc.shuffle(20) == 21",
                  "Calc.scratch(0) == 1.0", "Calc.scratch(3) == 3.5", "Calc.prefixed(242) == 42"]
        statements = "".join(f"if (!({check})) throw new AssertionError({i});\n" for i, check in enumerate(checks))
        java = "class Check { public static void main(String[] args) { Calc.update(19);\n" + statements + "} }"
        (directory / "Check.java").write_text(java, encoding="utf-8")
        run("javac", "-encoding", "UTF-8", "Check.java")
        run("java", "-Xverify:all", "Check")
        listing = subprocess.check_output(["javap", "-c", "Calc.class"], cwd=directory, text=True)
        assert "Method inner:" not in listing and "Method outer:" not in listing
    else:
        checks = [*CHECKS, 'Calc.text() == "世界𐐀"', "Calc.indirect(29) == 42", "Calc.addresses(42) == 42", "Calc.boxed(13) == 13",
                  "Calc.transfer(20, 22) == 42", "Calc.tailCall(40) == 42", "Calc.references(42) == 42",
                  "Calc.hostValues() == 42", "Calc.leaveStack(19) == 1"]
        statements = "".join(f'if (!({check})) throw new System.Exception("check {i}");\n' for i, check in enumerate(checks))
        inspect = """
foreach (var name in new[] { "outer", "nested" }) {
    var code = typeof(Calc).GetMethod(name).GetMethodBody().GetILAsByteArray();
    if (System.Array.IndexOf(code, (byte)0x28) >= 0) throw new System.Exception("call survived forceinline");
}
"""
        (directory / "Program.cs").write_text("Calc.update(19);\n" + statements + inspect, encoding="utf-8")
        shutil.copy(HERE / "Check.csproj", directory)
        (directory / "NuGet.Config").write_text("<configuration><packageSources><clear /></packageSources></configuration>")
        run("dotnet", "run", "--project", "Check.csproj", "-p:UseSharedCompilation=false")

    def invalid(body, message, policy="", prelude="", parameter="int", contract=""):
        source.write_text(f"import std.intrinsic.{target}\n{prelude}\n{policy}fun bad(n: {parameter}): int {contract} {{ {body} }}\n")
        result = subprocess.run(emit, cwd=directory, capture_output=True, text=True, timeout=10)
        assert result.returncode == 1 and message in result.stderr, (body[:100], result)

    for instructions, message in INVALID[target]:
        invalid(instructions, message)
    guarded = "fun guarded(divisor: int): int requires divisor != 0 { return 100 / divisor }"
    ranges = "using Percent = int[0..100]\nusing Score = Percent\nvar score: Score = 50"
    if target == "jvm":
        invalid("iconst_0(); ireturn()", "postcondition", contract="ensures result != 0")
        for store in ("istore(v)", "istore_1()", "wide(istore, 1)"):
            invalid(f"var v = 1; iconst_0(); {store}; return guarded(v)", "precondition", prelude=guarded)
        invalid("var v = 1; iinc(v, -1); return guarded(v)", "precondition", prelude=guarded)
        invalid("iconst_0(); istore(n); return guarded(n)", "precondition", prelude=guarded, contract="requires n != 0")
        invalid("iconst_0(); istore(n); iload(n); ireturn()", "does not support native memory", parameter="view int")
        invalid("iconst_m1(); istore_0(); iload_0(); ireturn()", "belongs to range", prelude=ranges, parameter="Score")
        invalid("var v: Score = 1; iinc(v, -2); iload_0(); ireturn()", "belongs to range", prelude=ranges)
        invalid("iconst_m1(); putstatic(score); iload_0(); ireturn()", "belongs to range", prelude=ranges)
        invalid("iconst_0(); putstatic(fixed); iload_0(); ireturn()", "read-only variable", prelude="val fixed = 1")
        invalid("iload_0(); invokestatic(guarded); ireturn()", "precondition", prelude=guarded)
        invalid("iload_0(); invokestatic(bad); ireturn()", "recursive forceinline", "forceinline ")
        invalid("iload_0(); ifeq(far); " + "nop();" * 32765 + "label(far); iconst_1(); ireturn()", "branch displacement")
    else:
        invalid("ldc_i4_0(); ret()", "postcondition", contract="ensures result != 0")
        for store in ("stloc(v)", "stloc_0()"):
            invalid(f"var v = 1; ldc_i4_0(); {store}; return guarded(v)", "precondition", prelude=guarded)
        invalid("var v = 1; ldloca(v); ldc_i4_0(); stind_i4(); return guarded(v)", "precondition", prelude=guarded)
        invalid("ldc_i4_0(); starg(n); return guarded(n)", "precondition", prelude=guarded, contract="requires n != 0")
        invalid("ldarga(n); ldc_i4_0(); stind_i4(); ldarg(n); ret()", "does not support native memory", parameter="view int")
        invalid("ldc_i4_m1(); starg(n); ldarg_0(); ret()", "belongs to range", prelude=ranges, parameter="Score")
        invalid("ldarga(0); ldind_i4(); ret()", "belongs to range", prelude=ranges, parameter="Score")
        invalid("var v: Score = 1; ldloca(v); ldind_i4(); ret()", "belongs to range", prelude=ranges)
        invalid("var v: Score = 1; ldc_i4_m1(); stloc_0(); ldarg_0(); ret()", "belongs to range", prelude=ranges)
        invalid("ldsflda(score); ldind_i4(); ret()", "belongs to range", prelude=ranges)
        invalid("ldc_i4_0(); stsfld(fixed); ldarg_0(); ret()", "read-only variable", prelude="val fixed = 1")
        invalid("ldarg_0(); call(guarded); ret()", "precondition", prelude=guarded)
        invalid("ldarg_0(); ldftn(guarded); calli(guarded); ret()", "precondition", prelude=guarded)
        invalid("jmp(guarded)", "precondition", prelude=guarded)
        invalid("ldarg_0(); call(bad); ret()", "recursive forceinline", "forceinline ")
        invalid("ldarg_0(); brfalse_s(far); " + "nop();" * 128 + "label(far); ldc_i4_1(); ret()", "branch displacement")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--target", choices=("jvm", "msil"))
    options = parser.parse_args()
    for target in [options.target] if options.target else ["jvm", "msil"]:
        with tempfile.TemporaryDirectory() as directory:
            verify(Path(directory), options.compiler.resolve(), target)
