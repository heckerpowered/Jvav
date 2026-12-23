"""Check LLVM instruction bodies, mixed statements and diagnostics on both native targets."""

import argparse
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile


def emit(compiler, source, output, target="", features=(), reason=None, options=()):
    args = [compiler, "--locale", "en", "--emit-llvm" if output.suffix == ".ll" else "-c", *options]
    if target:
        args += ["--target", target]
    for feature in features:
        args += ["--cpu-feature", feature]
    if reason:
        output.write_bytes(b"previous")
    result = subprocess.run([*args, source, "-o", output], capture_output=True, text=True, timeout=30)
    if reason:
        assert result.returncode == 1 and reason in result.stderr, result
        assert source.name + ":" in result.stderr, result
        assert output.read_bytes() == b"previous"
    else:
        assert result.returncode == 0, result


def check_encodings(compiler, directory):
    # These bytes come from the two target assemblers. Nothing here executes
    # the privileged instructions or optional CPU extensions on the host.
    arm = """
        import std.intrinsic.aarch64
        inline fun sum(a: int64, b: int64): int64 { add(x0, x0, x1); ret() }
        fun literals(): int64 { mov(x0, 010); add(x0, x0, 08); add(x0, x0, 0b1000); ret() }
        noreturn fun spin() { label(again); b(again) }
        fun indexed() {
            ldr(w0, [x1, w2, uxtw(2)])
            add(v0.4s, v0.4s, v1.4s)
            ldaddal(x0, x1, [x2])
            ptrue(p0.s)
            retaa()
        }
        fun transfer() { braa(x0, x1) }
        fun pass(a: int64): int64 { mov(w0, 1); adds(x1, x0, 2); return a }
        fun status(fpsr: int): int {
            unsafe {
                mrs(x9, fpsr)
                orr(x9, x9, 2)
                msr(fpsr, x9)
                isb()
            }
            return fpsr
        }
        fun mixed(a: int64): int64 {
            add(x0, x0, x1)
            sub(sp, sp, 16)
            str(x0, [sp, 8])
            ldr(x19, [sp, 8])
            add(sp, sp, 16)
            cbz(x19, done)
            add(v0.4s, v0.4s, v1.4s)
            label(done)
            return a
        }
    """
    intel = """
        import std.intrinsic.x86_64
        inline fun sum(a: int64, b: int64): int64 { mov(rax, rcx); add(rax, rdx); ret() }
        fun literals(): int { mov(eax, 010); add(eax, 08); add(eax, 0b1000); ret() }
        noreturn fun spin() { label(again); jmp(again) }
        fun indexed() {
            mov(rax, qword([rdi + rax * 8]))
            lock(); add([rax], rcx)
            vaddps(zmm0{k1}{z}, zmm1, dword([rdi+8]){1to16})
            salq(rax, 1)
            vfpclasspdx(k1, xmm2, 1)
            vgatherpf0dpd([rdi+ymm2*4+12]{k1})
            ret()
        }
        fun transfer() { jmp(rax) }
        fun address() { lea(rax, [rip+done]); jmp(rax); label(done); ret() }
        fun pass(a: int64): int64 { xor(eax, eax); mov(r8, rax); add(r8, 2); return a }
        fun mixed(a: int64): int64 {
            mov(rax, 1)
            add(r8, rax)
            mov([rdi], rax)
            mul(r8)
            jnz(done)
            mov(ebx, eax)
            label(done)
            return a
        }
    """
    cases = [
        ("aarch64", arm, ("pauth", "lse", "sve"), ("0000018b c0035fd6", "000180d2 00200091 00200091 c0035fd6", "205862b8 0084a14e 4100e0f8 e0e39825 ff0b5fd6", "01081fd7", "29443bd5 29017fb2 29441bd5 df3f03d5"), ("cc", "x0", "x1", "x9", "x19", "v0")),
        ("x86_64", intel, ("avx512f", "avx512dq", "avx512vl"), ("4889c8 4801d0 c3", "b808000000 83c008 83c008 c3", "488b04c7 f0480108 62f174d9584702 48d1e0 62f3fd0866ca01 62f2fd49c68c970c000000 c3", "488d0502000000 ffe0 c3", "488907 49f7e0 7502 89c3"), ("flags", "rax", "r8", "rdx", "rbx")),
    ]
    for arch, program, features, encodings, clobbers in cases:
        source = directory / (arch + ".jvav")
        source.write_text(program)
        for system in ("linux", "darwin", "windows"):
            target = arch + "_" + system
            output = directory / (target + ".o")
            emit(compiler, source, output, target, features)
            binary = output.read_bytes()
            for encoding in encodings:
                assert bytes.fromhex(encoding) in binary, (target, encoding)
            ir = output.with_suffix(".ll")
            emit(compiler, source, ir, target, features)
            text = ir.read_text()
            assert "naked" in text and "noinline" in text and "asm sideeffect" in text, text
            assert "${:uid}" in text and "~{memory}" in text, text
            assert all("~{" + register + "}" in text for register in clobbers), text


def check_floating_point_environment(compiler, directory):
    source = directory / "fpcr.jvav"
    output = directory / "fpcr.ll"
    clear = "unsafe { mrs(x9, fpcr); and(x9, x9, 0xfffffffffeffffff); msr(fpcr, x9); isb() }"
    enable = "unsafe { mrs(x9, fpcr); orr(x9, x9, 0x01000000); msr(fpcr, x9); isb() }"
    for modifier in (None, "", "forceinline "):
        # Both writes must be out of line to test propagation to a caller
        # that contains no native instructions of its own.
        declarations = "" if modifier is None else f"""
            {modifier}fun clear_flush() {{ {clear} }}
            {modifier}fun enable_flush() {{ {enable} }}
        """
        source.write_text(f"""
            import std.intrinsic.aarch64
            {declarations}
            fun difference(a: double, b: double): double {{
                {clear if modifier is None else "clear_flush()"}
                val normal = a * b
                {enable if modifier is None else "enable_flush()"}
                val flushed = a * b
                return normal - flushed
            }}
        """)
        emit(compiler, source, output, "aarch64_linux", options=("-O3", "--strict-asm"))
        body = output.read_text().split("@difference(", 1)[1].split("\n}", 1)[0]
        products = body.split("@llvm.experimental.constrained.fmul.")
        assert len(products) == 3, body
        assert "msr fpcr" in products[0] or "@clear_flush(" in products[0], body
        assert "msr fpcr" in products[1] or "@enable_flush(" in products[1], body


def check_diagnostics(compiler, directory):
    source = directory / "invalid.jvav"
    for arch, body, message in (
        ("aarch64", "add(x0, w1, x2); ret()", "invalid native instruction"),
        ("aarch64", "ptrue(p0.s); ret()", "requires"),
        ("aarch64", "smstart(); smstop(); ret()", "requires CPU feature"),
        ("aarch64", "add(x0, w1, x2); return 1", "invalid native instruction"),
        ("aarch64", "label(done); label(done); ret()", "invalid label"),
        ("x86_64", "jnz(missing); ret()", "invalid label"),
        ("x86_64", "mov(rax, missing); ret()", "unknown assembly symbol"),
        ("x86_64", "mov(rax, done); label(done); ret()", "unknown assembly symbol"),
        ("x86_64", "lock(); add(rax, 1); ret()", "prefix"),
        ("x86_64", "jnz(missing); return 1", "invalid label"),
        ("x86_64", "salq(eax, 1); ret()", "invalid native instruction"),
        ("x86_64", "vaddps(ymm0, ymm1, ymm2); ret()", "requires CPU feature"),
        ("x86_64", "vmlaunch(); ret()", "requires CPU feature"),
    ):
        source.write_text(f"import std.intrinsic.{arch}\nfun test(): int64 {{\n{body}\n}}\n")
        for ext in (".ll", ".o"):
            emit(compiler, source, directory / ("previous" + ext), arch + "_linux", reason=message)


def check_host(compiler, directory):
    machine = platform.machine().lower()
    if machine in ("arm64", "aarch64"):
        arch = "aarch64"
        choose = "cmp(x0, x1); b_ge(done); mov(x0, x1); label(done); ret()"
        loop = "mov(x1, 1); label(done); add(x1, x1, 1); subs(x0, x0, 1); b_ne(done); mov(x0, x1); ret()"
        scratch = "mov(w0, 9); add(x1, x0, 1); adds(x2, x0, x1)"
    elif machine in ("amd64", "x86_64"):
        arch = "x86_64"
        first, second = ("rcx", "rdx") if platform.system() == "Windows" else ("rdi", "rsi")
        choose = f"mov(rax, {first}); cmp(rax, {second}); jge(done); mov(rax, {second}); label(done); ret()"
        loop = f"mov(rax, 1); label(done); inc(rax); dec({first}); jnz(done); ret()"
        scratch = f"mov({first}, 9); mov({second}, {first}); add({second}, 1); xor(eax, eax)"
    else:
        return
    cc = shutil.which("cc") or shutil.which("clang")
    if not cc:
        return
    source = directory / "host.jvav"
    source.write_text(f"""
        import std.intrinsic.{arch}
        inline fun larger(a: int64, b: int64): int64 {{ {choose} }}
        fun count(a: int64): int64 {{ {loop} }}
        fun wrap(a: int64, b: int64): int64 {{ {scratch}; return larger(a, b) }}
        fun main(): int {{
            if (wrap(5, 9) != 9) return 1
            if (wrap(19, 2) != 19) return 2
            if (count(10) != 11) return 3
            return 0
        }}
    """)
    obj = directory / "host.o"
    program = directory / "host.exe"
    emit(compiler, source, obj)
    subprocess.run([cc, obj, "-o", program], check=True, timeout=30)
    subprocess.run([program], check=True, timeout=10)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
options = parser.parse_args()
with tempfile.TemporaryDirectory() as temporary_directory:
    root = Path(temporary_directory)
    compiler = options.compiler.resolve()
    check_encodings(compiler, root)
    check_floating_point_environment(compiler, root)
    check_diagnostics(compiler, root)
    check_host(compiler, root)
