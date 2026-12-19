"""Build the standard streams with the Jvav AArch64 target and no runtime archive."""

import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile


COMPILER = Path(sys.argv[1]).resolve()
HERE = Path(__file__).resolve().parent
STARTUP = {
    "darwin": ("__mod_init_func", "ARM64_RELOC_UNSIGNED"),
    "linux": (".init_array", "R_AARCH64_ABS64"),
    "windows": (".CRT$XCU", "IMAGE_REL_ARM64_ADDR64"),
}
READER = shutil.which("llvm-readobj")
NM = shutil.which("llvm-nm")
CC = shutil.which("cc") or shutil.which("clang")
HOST = platform.system().lower()
NATIVE = CC and platform.machine().lower() in ("arm64", "aarch64") and HOST in STARTUP


def compile_object(source, system, output):
    # The generator must not need an assembler or compiler on PATH.
    args = [COMPILER, "--emit-machine-object", "aarch64_" + system, source, "-o", output]
    subprocess.run(args, env=dict(os.environ, PATH=""), check=True, timeout=45)
    assert output.stat().st_size > 0
    # POSIX stream handles are constants. Windows acquires them at startup.
    if READER and (source.stem == "io" or system == "windows"):
        info = subprocess.check_output([READER, "--sections", "--relocations", output], text=True, timeout=10)
        section, relocation = STARTUP[system]
        assert "Name: " + section in info, info
        assert any(relocation in line and ".jvav.init" in line for line in info.splitlines()), info
    if NM:
        external = subprocess.check_output([NM, "--undefined-only", output], text=True, timeout=10)
        names = {line.split()[-1] for line in external.splitlines() if line.strip()}
        # Stream initialization also queries the console mode for line buffering.
        expected = {"GetStdHandle", "GetConsoleMode", "WriteFile"} if system == "windows" else set()
        if system == "windows" and source.stem == "io":
            expected.update(("ReadFile", "GetLastError"))
        assert names == expected, (system, source, names)


def run(program, data, status, stdout, stderr=b""):
    result = subprocess.run([program], input=data, capture_output=True, timeout=15)
    assert (result.returncode, result.stdout, result.stderr) == (status, stdout, stderr), result


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    for system in STARTUP:
        for name in ("hello", "io"):
            source = HERE / (name + ".jvav")
            obj = root / (name + "." + system + ".o")
            compile_object(source, system, obj)
            if not NATIVE or system != HOST:
                continue
            program = root / (name + (".exe" if system == "windows" else ""))
            subprocess.run([CC, obj, "-o", program], check=True, timeout=30)
            if name == "hello":
                run(program, b"", 0, b"Hello, Jvav!\n")
            else:
                run(program, b"A", 0, "你好 🌏 A 42 ffff 18446744073709551615 true\npending".encode(), b"errors -128\n")
                run(program, b"", 4, b"")
        print("Built standard I/O for aarch64_" + system)
    if NATIVE:
        # Cross a buffer boundary with an embedded NUL and a multi-byte scalar.
        payload = "a" * 4095 + "🌏" + "\0" + "b" * 4097
        source = root / "long.jvav"
        source.write_text('import std.io\nfun main(): int { println("' + payload + '"); return 0 }\n', encoding="utf-8")
        obj = root / "long.o"
        compile_object(source, HOST, obj)
        program = root / ("long.exe" if HOST == "windows" else "long")
        subprocess.run([CC, obj, "-o", program], check=True, timeout=30)
        run(program, b"", 0, payload.encode() + b"\n")
        print("Startup, input, EOF, UTF, embedded NUL, buffering and standard error passed on", HOST)
    else:
        print("Skipped execution (requires a native AArch64 host with cc or clang)")

if not READER or not NM:
    print("Some object checks skipped (requires llvm-readobj and llvm-nm)")
