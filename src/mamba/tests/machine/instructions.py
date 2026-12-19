"""Exercise ordinary calls to bundled AArch64 instructions and their diagnostics."""

import argparse
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
PROGRAM = HERE / "instructions.jvav"
FEATURES = {
    "add_lanes": "neon",
    "increment_lse": "lse",
    "exchange_pair": "lse",
    "scalable_add": "sve",
    "streaming_length": "sme",
    "product_row": "sme",
}
SCALABLE = ("scalable_add", "streaming_length", "product_row")
HOSTED = (
    "pick", "array_sum", "signed_remainder", "unsigned_quotient", "shifted_sum",
    "maximum", "minimum", "guarded_divide", "negate", "comparisons",
    "pair_sum", "pair_copy", "load_words",
    "increment", "increment_lse", "exchange_pair", "exclusive_store", "floating",
    "add_lanes", "barriers", "fence_for",
)


def run(*args):
    subprocess.run(args, check=True, timeout=30)


def compile_entries(compiler, directory, system, entries):
    objects = []
    for name in entries:
        path = directory / (name + ".o")
        feature = ["--cpu-feature", FEATURES[name]] if name in FEATURES else []
        run(compiler, "--emit-machine-object", "aarch64_" + system, "--entry", name, *feature, PROGRAM, "-o", path)
        objects.append(path)
    return objects


def check_diagnostics(compiler, directory):
    def reject(reason, *args):
        output = directory / "previous.o"
        output.write_bytes(b"previous")
        result = subprocess.run([compiler, "--locale", "en", *args, "-o", output], capture_output=True, text=True, timeout=10)
        assert result.returncode == 1 and reason in result.stderr, result
        assert output.read_bytes() == b"previous"

    for entry in FEATURES:
        if entry == "increment_lse":  # Has an exclusive-load retry loop as a fallback.
            continue
        reject("assertion failed", "--emit-machine-object", "aarch64_linux", "--entry", entry, PROGRAM)
    reject("compatible register architecture", "--emit-jvm", PROGRAM)
    source = directory / "invalid.jvav"
    for body, reason in (
        ("fun main(a:uint64) { val x:uint64=0; var y:uint64=0; ldp(x,y,a) }", "distinct writable variable"),
        ("fun main(a:uint64) { var x:uint64=0; ldp(x,x,a) }", "distinct writable variable"),
        ("fun main(a:uint64) { ldp(a) }", "missing instruction overload"),
        ("fun main(a:uint64,i:ubitint(12)):uint64 { return ldr_offset(a,i) }", "compile-time integer"),
        ("fun main(add:uint64,x:uint64):uint64 { return add(x,x) }", "does not name a function"),
        ("fun main(a:uint64,b:uint64):uint64 { return csel(a,b,12) }", "implicit register use"),
        ("fun main(a:uint64,b:uint64):uint64 { cmp(a,b); val x=a+b; return csel(x,b,12) }", "implicit register use"),
        ("pure fun main(a:uint64,b:uint64):uint64 { return add(a,b) }", "executes target instruction"),
    ):
        source.write_text("import std.intrinsic.aarch64\n" + body)
        reject(reason, "--emit-machine", "aarch64", source)
    source.write_text("fun main(a:uint64,b:uint64):uint64 { return add(a,b) }")
    reject("undeclared function", "--emit-machine", "aarch64", source)


def check_host(compiler, directory, lse):
    host = platform.system().lower()
    machine = platform.machine().lower()
    cc = shutil.which("cc") or shutil.which("clang")
    system = host if host in ("darwin", "linux") else "linux"
    objects = compile_entries(compiler, directory, system, HOSTED)
    if not cc or host != system or machine not in ("arm64", "aarch64"):
        print("Skipped hosted execution (requires AArch64 with a C compiler and pthreads)")
        return
    program = directory / "instructions"
    flags = ["-DTEST_LSE"] if lse else []
    run(cc, "-O2", "-pthread", *flags, HERE / "instructions.c", *objects, "-o", program)
    run(program)
    result = subprocess.run([program, "zero"], cwd=directory, timeout=10)
    assert result.returncode == -signal.SIGTRAP, result.returncode
    print("Array bounds and divide-by-zero checks passed")
    if not lse:
        print("Skipped hosted LSE execution (use --lse on a supporting processor)")


def check_scalable(compiler, directory, emulator):
    objects = compile_entries(compiler, directory, "linux", SCALABLE)
    if not emulator:
        print("Skipped SVE and SME execution (pass --emulator /path/to/qemu-system-aarch64)")
        return
    flags = ("-target", "aarch64-none-elf", "-march=armv9-a+sme", "-ffreestanding", "-fno-stack-protector", "-fno-builtin", "-fno-vectorize", "-fno-slp-vectorize", "-O1")
    for source in ("scalable.S", "scalable.c"):
        path = directory / (source + ".o")
        run("clang", *flags, "-c", HERE / source, "-o", path)
        objects.append(path)
    image = directory / "scalable.elf"
    run("ld.lld", "-Ttext=0x40080000", "-e", "_start", *objects, "-o", image)
    run(emulator, "-M", "virt,virtualization=off,secure=off", "-cpu", "max", "-accel", "tcg", "-m", "128M", "-nographic", "-nodefaults", "-nic", "none", "-semihosting-config", "enable=on,target=native", "-kernel", image)
    print("SVE and SME passed with vector lengths of 128, 256, 512, 1024 and 2048 bits")


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
parser.add_argument("--lse", action="store_true", help="run LSE instructions on a host that supports them")
parser.add_argument("--emulator", help="qemu-system-aarch64 with SVE and SME support")
options = parser.parse_args()
with tempfile.TemporaryDirectory() as temporary_directory:
    root = Path(temporary_directory)
    compiler = options.compiler.resolve()
    check_diagnostics(compiler, root)
    check_host(compiler, root, options.lse)
    check_scalable(compiler, root, options.emulator)
