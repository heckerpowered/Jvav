"""Exercise native LLVM partitions with a host Mamba and the Linux cross linker."""

import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def verify(compiler, root):
    def build(name, jobs, *flags):
        output = root / name
        env = dict(os.environ, MAMBA_LLVM_JOBS=str(jobs))
        result = subprocess.run([compiler, "--progress=plain", *flags, "-o", output], env=env, capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        return output, result.stderr

    source = Path(__file__).with_name("arguments.jvav")
    for level in ("-O2", "-O3"):
        for jobs in (1, 3):
            app, progress = build("args", jobs, level, source)
            assert ("parallel partitions" in progress) == (jobs > 1), progress
            if jobs > 1:
                assert "Emitted 3/3 LLVM partitions" in progress, progress
                assert progress.count("Lowering closures") == 1, progress
            subprocess.run([app], check=True)
            subprocess.run([app, "你好", "", "two words", "-v"], check=True)
            assert subprocess.run([app, "wrong"]).returncode == 2

    first = root / "first.jvav"
    second = root / "second.jvav"
    first.write_text("""var counter = 1
fun bump(): int {
    counter += 1
    return counter
}
val a = bump()
fun first_value(): int = a
""")
    second.write_text("""val b = bump()
fun main(): int = first_value() * 10 + b
""")
    for jobs in (0, 1, 3):
        app, progress = build("startup", jobs, "-O2", first, second)
        assert subprocess.run([app]).returncode == 23
        if jobs != 3:
            assert "parallel partitions" not in progress

    # References resolved by another partition must not pull in a dynamic
    # loader on Linux. Have several externally reachable users of one global.
    shared = root / "shared.jvav"
    shared.write_text("""var value = 0
[keep] fun add(n: int) { value += n }
[keep] fun get(): int = value
[keep] fun reset() { value = 0 }
fun main(): int {
    add(7)
    return get()
}
""")
    for arch in ("x86_64", "aarch64"):
        image, progress = build("static", 3, "-O2", "--target", arch + "_linux", shared)
        assert "parallel partitions" in progress, progress
        elf = image.read_bytes()
        assert elf[:6] == b"\x7fELF\x02\x01"
        offset, = struct.unpack_from("<Q", elf, 32)
        size, count = struct.unpack_from("<HH", elf, 54)
        assert all(struct.unpack_from("<I", elf, offset + i * size)[0] != 3 for i in range(count)), arch

    for flags in (("-O2", "-g"), ("-O0",), ("-Os",), ("-Oz",)):
        app, progress = build("single", 3, *flags, first, second)
        assert "parallel partitions" not in progress, progress
        assert subprocess.run([app]).returncode == 23

    for flag in ("-c", "--emit-llvm"):
        serial, _ = build("serial", 1, "-O2", flag, first, second)
        other, progress = build("other", 3, "-O2", flag, first, second)
        assert "parallel partitions" not in progress
        assert serial.read_bytes() == other.read_bytes(), flag


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        verify(sys.argv[1], Path(directory))
    print("Parallel LLVM backend passed")
