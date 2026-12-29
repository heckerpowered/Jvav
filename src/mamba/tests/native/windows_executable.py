"""Check the CRT-free Windows application link used by the HTTP peer."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def verify(compiler, directory):
    # Keep the floating-point operation reachable at both optimization
    # levels. COFF can introduce a reference to _fltused during emission.
    source = directory / "floating.jvav"
    source.write_text("[export] fun scale(value: double): double = value * 1.5\nfun main(): int = 0\n")
    for target, machine in (("x86_64_windows", 0x8664), ("aarch64_windows", 0xaa64)):
        for opt in ("-O0", "-O2"):
            output = directory / f"{target}{opt}.exe"
            subprocess.run([compiler, source, "--target", target, opt, "-o", output], check=True)
            image = output.read_bytes()
            offset, = struct.unpack_from("<I", image, 0x3c)
            assert image[offset:offset + 4] == b"PE\0\0", (target, opt)
            assert struct.unpack_from("<H", image, offset + 4)[0] == machine, (target, opt)
    print("Windows x64 and ARM64 application links with floating point passed at -O0 and -O2")


if __name__ == "__main__":
    if len(sys.argv) != 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp))
