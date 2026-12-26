"""Check native function values, C calls in both directions and the Windows ABI."""

import argparse
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
INTRINSIC = HERE.parents[2] / "stdlib" / "intrinsic"
ARCHITECTURE = [INTRINSIC / "architecture.jvav", *sorted((INTRINSIC / "aarch64").glob("*.jvav"))]
HOST = platform.system().lower()
ARM_HOST = platform.machine().lower() in ("arm64", "aarch64")
CC = shutil.which("cc") or shutil.which("clang")
READER = shutil.which("llvm-readobj")
IMPORTS = {
    "darwin": ("ARM64_RELOC_GOT_LOAD_PAGE21", "ARM64_RELOC_GOT_LOAD_PAGEOFF12"),
    "linux": ("R_AARCH64_ADR_GOT_PAGE", "R_AARCH64_LD64_GOT_LO12_NC"),
    "windows": ("IMAGE_REL_ARM64_PAGEBASE_REL21", "IMAGE_REL_ARM64_PAGEOFFSET_12A"),
}


def compile_object(output, *args, error=None):
    if error:
        output.write_bytes(b"unchanged")
    result = subprocess.run([compiler, "--locale", "en", *args, "-o", output], text=True, capture_output=True, timeout=30)
    if error:
        assert result.returncode == 1 and error in result.stderr, result
        assert output.read_bytes() == b"unchanged"
    else:
        assert result.returncode == 0 and output.stat().st_size, result


def execute(obj, *sources):
    if not CC:
        print("Skipping execution, no host C compiler")
        return
    program = obj.with_suffix(".exe")
    subprocess.run([CC, "-O2", *sources, obj, "-o", program], check=True, timeout=30)
    subprocess.run([program], check=True, timeout=10)


def check_calls(root, machine_only):
    fixtures = [
        ("callbacks", "round_trip", [HERE / "callbacks.c"]),
        ("currying", "main", []),
        ("generic_currying", "main", []),
        ("closures", "main", []),
        ("closure_composition", "main", []),
        ("closure_currying", "main", []),
    ]
    for name, entry, caller in fixtures:
        source = HERE / (name + ".jvav")
        for system, relocations in IMPORTS.items():
            obj = root / f"{name}-{system}.o"
            compile_object(obj, "--emit-machine-object", "aarch64_" + system, "--entry", entry, source, *ARCHITECTURE)
            if READER and name == "callbacks":
                info = subprocess.check_output([READER, "--relocations", obj], text=True, timeout=10)
                for relocation in relocations:
                    assert any(relocation in line and "abs" in line for line in info.splitlines()), info
            if ARM_HOST and system == HOST:
                execute(obj, *caller)
        if not machine_only:
            obj = root / (name + ".o")
            for flags in ([], ["-O2"]):
                compile_object(obj, "-c", *flags, source)
                execute(obj, *caller)
            if name == "closure_currying":
                ir = root / "curry.ll"
                compile_object(ir, "--emit-llvm", source)
                assert not re.search(r"call .*@(malloc|calloc|realloc|jvav_rt_)", ir.read_text())


def check_lookup(root, machine_only):
    # The consumer is collected first. The alias and callback field belong
    # to the other file, and the first call changes the global it reads.
    library = root / "library.jvav"
    library.write_text("""namespace operations
using operation = (arg: int) -> int
struct table { var apply: (int) -> int }
fun inc(x: int): int = x + 1
fun dec(x: int): int = x - 1
fun offset(n: int): operation = { x -> x + n }
fun run(op: operation, x: int): int = op(x)
""")
    user = root / "user.jvav"
    user.write_text("""import operations
var current = inc
fun switch_operation(): int { current = dec; return 41 }
fun main(): int {
    if (current(switch_operation()) != 42) return 1
    if (current(43) != 42) return 2
    val steps: operation[2] = { inc, current }
    if (steps[0](41) != 42) return 3
    if (steps[1](43) != 42) return 4
    var callbacks = table(null)
    if (callbacks.apply != null) return 5
    callbacks.apply = inc
    if (callbacks.apply(41) != 42) return 6
    val again: (int) -> int = callbacks.apply
    if ((again)(41) != 42) return 7
    val first = offset(2)
    if (run(first, 40) != 42) return 8
    if (run(inc, 41) != 42) return 9
    val extra = 3
    if (run({ n -> n + extra }, 39) != 42) return 10
    return 0
}
""")
    obj = root / "lookup.o"
    system = HOST if HOST in IMPORTS else "linux"
    compile_object(obj, "--emit-machine-object", "aarch64_" + system, "--entry", "main", user, library, *ARCHITECTURE)
    if ARM_HOST and system == HOST:
        execute(obj)
    if not machine_only:
        compile_object(obj, "-c", "-O2", user, library)
        execute(obj)
        for flag in ("--emit-jvm", "--emit-msil"):
            compile_object(obj, flag, user, library, error="does not support native memory")


def check_wdk(root, target, values):
    # Compile against the actual headers without installing or loading a driver.
    include = options.wdk_include
    cpu, macro = ("aarch64", "_ARM64_") if target.startswith("aarch64") else ("x86_64", "_AMD64_")
    caller = root / "wdk.c"
    caller.write_text(f"""#include <wdm.h>
_Static_assert(sizeof(DRIVER_OBJECT) == {values["size"]}, "driver size");
_Static_assert(_Alignof(DRIVER_OBJECT) == {values["alignment"]}, "driver alignment");
_Static_assert(__builtin_offsetof(DRIVER_OBJECT, DriverUnload) == {values["unload_offset"]}, "callback");
_Static_assert(__builtin_offsetof(DRIVER_OBJECT, MajorFunction) == {values["table_offset"]}, "dispatch table");
DRIVER_INITIALIZE DriverEntry;
DRIVER_UNLOAD SampleUnload;
""")
    args = ["clang", "--target=" + cpu + "-pc-windows-msvc", "-ffreestanding", "-fsyntax-only",
            "-fms-extensions", "-fms-compatibility-version=19.40", "-D" + macro, "-D_WIN32_WINNT=0x0A00"]
    for folder in ("km", "shared", "km/crt", "ucrt"):
        args.extend(["-isystem", include / folder])
    subprocess.run([*args, caller], check=True, timeout=30)


def check_windows(root, machine_only):
    entry = HERE / "driver_entry.jvav"
    compile_object(root / "entry.obj", "--emit-machine-object", "aarch64_windows", "--entry", "DriverEntry", entry, *ARCHITECTURE)
    if machine_only:
        return
    layout = root / "layout.jvav"
    # Values checked with the WDK declaration in wdm.h on both Windows targets.
    layout.write_text("""fun size(): usize = sizeof(driver_object)
fun alignment(): usize = alignof(driver_object)
fun unload_offset(): usize = offsetof(driver_object, unload)
fun table_offset(): usize = offsetof(driver_object, major_function)
""")
    for target in ("aarch64_windows", "x86_64_windows"):
        compile_object(root / (target + ".obj"), "-c", "--target", target, entry)
        ir = root / (target + ".ll")
        compile_object(ir, "--emit-llvm", "--target", target, entry, layout)
        text = ir.read_text()
        assert "store ptr @SampleUnload" in text and "jvav_rt_" not in text
        expected = {"size": 336, "alignment": 8, "unload_offset": 104, "table_offset": 112}
        values = {}
        for name in expected:
            body = text.split("@" + name + "()", 1)[1].split("}", 1)[0]
            result = re.search(r"ret i64 (\d+)", body)
            assert result, body
            values[name] = int(result[1])
        assert values == expected, (target, values)
        if options.wdk_include:
            check_wdk(root, target, values)


def check_diagnostics(root):
    cases = [
        ("using bad = (void) -> int", "invalid function type"),
        ("using bad = (bad) -> int", "invalid function type"),
        ("using bad = (int) - > int", "expected '->'"),
        ("fun f(op: (int) -> int): int = op()", "wrong number of arguments"),
        ("fun f(op: (int) -> int): int = op(false)", "expected int for argument 1"),
        ("fun f(op: (x: int) -> int): int = op(x: 1)", "named arguments"),
        ("fun f(op: (int*) -> int): int = op(null)", "unsafe"),
        ("fun f(op: () -> int): () -> bool = op", "expected () -> bool"),
        ('fun f(op: () -> int): extern "system" () -> int = op', 'extern "system"'),
        ("pure fun f(op: () -> int): int = op()", "pure function"),
        ("noalloc fun f(op: () -> int): int = op()", "noalloc"),
        ("isolated fun f(op: () -> int): int = op()", "isolated"),
        ("fun f() { val bad = { x -> x } }", "cannot infer the type of 'x'"),
        ("fun f(): (int) -> int = { a, b -> a }", "expected 1 closure parameter"),
        ("fun f(): (int) -> int = { x: bool -> 1 }", "closure parameter 'x' has type bool"),
        ("fun f(): (int) -> int = { x -> x > 0 }", "expected int for the return value"),
        ("fun f(x: int): (int) -> int = { n -> x = n }", "read-only variable"),
        ("fun f(x: view int): () -> int = { -> x }", "cannot capture borrowed parameter"),
        ("fun f(x: int*): () -> int* = { -> x }", "cannot capture 'x'"),
        ('using callback = extern "C" (int) -> int\nfun f(n: int): callback = { x -> n + x }', "native function pointer"),
        ('extern "" fun use(f: (int) -> int): int\nfun f(n: int): int = use({ x -> x + n })', "native function pointer"),
        ('using callback = extern "" () -> int\nfun f(n: int): () -> callback = { -> { -> n } }', "native function pointer"),
        ("fun f(n: int): bool { val saved = { -> n }; return saved != null }", "cannot be compared"),
        ("struct table { val apply: () -> int }\nfun f(n: int) { val t = table({ -> n }) }", "native function pointer"),
        ("fun f(n: int) { var op = { -> n }; val saved = op; op = { -> saved() } }", "its own environment"),
        ("enum fault { e }\nfun fail(): int { throw fault.e }\nextern \"\" fun use(op: () -> int): int\nfun f(): int = use { -> fail() }", "escape from this closure"),
        ("enum fault { error }\nfun bad(): int { throw fault.error }\nval ref = bad", "function value"),
    ]
    for modifier in ("consteval", "unsafe", "forceinline"):
        cases.append((modifier + " fun bad(): int = 1\nval ref = bad", "function value"))
    source = root / "invalid.jvav"
    for program, error in cases:
        source.write_text(program + "\n")
        compile_object(root / "invalid.o", "--emit-machine-object", "aarch64_windows", source, error=error)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
parser.add_argument("--machine-only", action="store_true")
parser.add_argument("--wdk-include", type=Path, help="Windows Kits Include/<version> directory containing km and shared")
options = parser.parse_args()
if options.machine_only and options.wdk_include:
    parser.error("--wdk-include compares the LLVM layout and cannot be used with --machine-only")
compiler = options.compiler.resolve()
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    check_calls(root, options.machine_only)
    check_lookup(root, options.machine_only)
    check_windows(root, options.machine_only)
    check_diagnostics(root)
print("Native callbacks, closures, currying, layout and diagnostics passed")
