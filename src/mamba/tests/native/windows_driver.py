"""Check Windows driver image headers with an LLVM-enabled Mamba and LLD."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile


ENTRY = Path(__file__).resolve().parents[1] / "machine" / "driver_entry.jvav"
IMAGE_SUBSYSTEM_NATIVE = 1
IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE = 0x8000


def verify(compiler, directory):
    for target in ("x86_64_windows", "aarch64_windows"):
        output = directory / f"{target}.sys"
        subprocess.run([compiler, ENTRY, "--driver", "--target", target, "-O2", "-o", output], check=True)
        image = output.read_bytes()
        pe_offset, = struct.unpack_from("<I", image, 0x3C)
        assert image[pe_offset:pe_offset + 4] == b"PE\0\0", target
        # The optional header follows the PE signature and the 20-byte COFF header.
        subsystem, flags = struct.unpack_from("<HH", image, pe_offset + 4 + 20 + 68)
        assert subsystem == IMAGE_SUBSYSTEM_NATIVE, (target, subsystem)
        assert not flags & IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE, (target, hex(flags))


if __name__ == "__main__":
    if len(sys.argv) != 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp))
