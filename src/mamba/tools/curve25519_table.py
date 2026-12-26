"""Build the public Edwards25519 fixed-base table used by the AArch64 backend."""
import sys
from pathlib import Path

# RFC 8032, section 5.1. Only public constants are processed at build time.
P = 2**255 - 19
D = -121665 * pow(121666, P - 2, P) % P
BASE = (15112221349535400772501151409588531511454012693041857206046113283949847762202,
        46316835694926478169428394003475163141307993866256225615783033603165251855960)


def add(p, q):
    x, y = p
    u, v = q
    t = D * x * y * u * v % P
    return ((x * v + y * u) * pow(1 + t, P - 2, P) % P,
            (y * v + x * u) * pow(1 - t, P - 2, P) % P)


def generate(output):
    # Row i contains j * 256^i * B for 1 <= j <= 8. Store affine
    # (y-x, y+x, 2dxy) as little-endian radix-2^51 field elements.
    base = BASE
    with output.open("w", encoding="utf-8") as file:
        for _ in range(32):
            point = (0, 1)
            for _ in range(8):
                x, y = point = add(point, base)
                if (y*y - x*x - 1 - D*x*x*y*y) % P:
                    raise ValueError("invalid Edwards25519 point")
                for coordinate in (y - x, y + x, 2 * D * x * y):
                    digits = [(coordinate % P >> i) % (1 << 51) for i in range(0, 255, 51)]
                    file.write("    " + ", ".join(map(str, digits)) + ",\n")
            # The last entry is 8 * base.
            base = point
            for _ in range(5):
                base = add(base, base)


if __name__ == "__main__":
    generate(Path(sys.argv[1]))
