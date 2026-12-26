"""Print or check the public generator tables used by ECDSA verification."""
import argparse
from pathlib import Path
import re

SOURCE = Path(__file__).resolve().parents[2] / "stdlib/cryptography/primitives/nist.jvav"
WIDTHS = (256, 384, 576)


def parameter(source, name, index):
    body = source.split(f"fun {name}<", 1)[1].split("}", 1)[0]
    values = re.findall(r"return (0x[0-9a-f]+)", body)
    if len(values) != len(WIDTHS):
        raise ValueError(f"expected one {name} per curve")
    return int(values[index], 16)


def table(source, index, bits):
    p, b, x, y = (parameter(source, name, index) for name in ("prime", "curve_b", "base_x", "base_y"))
    # P-521 is stored in nine words and uses ordinary field elements.
    r = 1 if bits == 576 else (1 << bits) % p
    if r != parameter(source, "verify_one", index):
        raise ValueError(f"inconsistent field encoding for {bits} bits")

    def add(left, right):
        x1, y1 = left
        x2, y2 = right
        if left == right:
            slope = (3 * x1 * x1 - 3) * pow(2 * y1, -1, p) % p
        else:
            slope = (y2 - y1) * pow(x2 - x1, -1, p) % p
        x3 = (slope * slope - x1 - x2) % p
        return x3, (slope * (x1 - x3) - y1) % p

    point = (x, y)
    twice = add(point, point)
    rows = []
    for odd in range(1, 64, 2):
        x, y = point
        if (y * y - x**3 + 3 * x - b) % p:
            raise ValueError(f"invalid {odd}G for {bits} bits")
        rows.append(f"    {hex(x * r % p)}, {hex(y * r % p)}")
        point = add(point, twice)
    header = f"private val generator{bits}: ubitint({bits})[64] = {{"
    return header + "\n" + ",\n".join(rows) + "\n}"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="fail if the checked-in tables differ")
    source = SOURCE.read_text(encoding="utf-8")
    tables = "\n\n".join(table(source, i, bits) for i, bits in enumerate(WIDTHS))
    if parser.parse_args().check:
        if tables not in source:
            raise SystemExit(f"generator tables differ in {SOURCE}")
    else:
        print(tables)
