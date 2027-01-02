"""Print or check the public generator tables used by the NIST curves and SM2."""
import argparse
from pathlib import Path
import re

SOURCE = Path(__file__).resolve().parents[2] / "stdlib/cryptography/primitives/nist.jvav"
SM2_SOURCE = SOURCE.with_name("sm2.jvav")
WIDTHS = (256, 384, 576)


def parameter(source, name, index):
    body = source.split(f"fun {name}<", 1)[1].split("}", 1)[0]
    values = re.findall(r"return (0x[0-9a-f]+)", body)
    if len(values) != len(WIDTHS):
        raise ValueError(f"expected one {name} per curve")
    return int(values[index], 16)


def add(left, right, p):
    x1, y1 = left
    x2, y2 = right
    if left == right:
        slope = (3 * x1 * x1 - 3) * pow(2 * y1, -1, p) % p
    else:
        slope = (y2 - y1) * pow(x2 - x1, -1, p) % p
    x3 = (slope * slope - x1 - x2) % p
    return x3, (slope * (x1 - x3) - y1) % p


def comb_table(p, b, x, y, n, bits, sm2=False):
    words = (p.bit_length() + 31) // 32
    groups, width = (9, 6) if bits == 256 and not sm2 else (4, 5)
    stride = groups * width
    rows = (n.bit_length() + stride - 1) // stride
    # Signed multi-comb. A digit is a sum of
    # signed powers of two times G/2. Store the half with positive high tooth.
    half = (n + 1) // 2
    base = (x, y)
    point = base
    for bit in bin(half)[3:]:
        point = add(point, point, p)
        if bit == "1":
            point = add(point, base, p)
    if add(point, point, p) != base:
        raise ValueError(f"invalid generator halving on {bits} bits")
    offset = ((1 << (stride * rows)) - 1) * half % n
    points = []
    for _ in range(groups):
        teeth = []
        for _ in range(width):
            teeth.append(point)
            for _ in range(rows):
                point = add(point, point, p)
        for digit in range(1 << (width - 1)):
            value = teeth[-1]
            for j, (x, y) in enumerate(teeth[:-1]):
                value = add(value, (x, y if (digit >> j) & 1 else p - y), p)
            points.append(value)

    lines = []
    for digit, (x, y) in enumerate(points):
        if (y * y - x**3 + 3 * x - b) % p:
            raise ValueError(f"invalid comb entry {digit} for {bits} bits")
        for coordinate in (x, y):
            # The private-scalar radix uses the full number of 32-bit words.
            value = (coordinate << (32 * words)) % p
            lines.append("    " + ", ".join(hex((value >> (32 * i)) & 0xffffffff) for i in range(words)))
    kind = "__sm2_comb_table" if sm2 else f"__ec_comb_table<{2 * words * len(points)}>"
    integer = "integer" if sm2 else f"integer<{bits}>"
    return f"private fun comb{bits}(): {kind} = {kind}({integer}({hex(offset)}), {{\n" + ",\n".join(lines) + "\n})"


def sm2_parameters(source):
    names = ("prime", "coefficient", "base_x", "base_y", "order")
    return tuple(int(re.search(rf"fun {name}\(\): ubitint\(256\) = (0x[0-9a-f]+)", source)[1], 16) for name in names)


def table(source, index, bits):
    p, b, x, y = (parameter(source, name, index) for name in ("prime", "curve_b", "base_x", "base_y"))
    # P-521 is stored in nine words and uses ordinary field elements.
    r = 1 if bits == 576 else (1 << bits) % p
    if r != parameter(source, "verify_one", index):
        raise ValueError(f"inconsistent field encoding for {bits} bits")

    point = (x, y)
    twice = add(point, point, p)
    rows = []
    for odd in range(1, 64, 2):
        x, y = point
        if (y * y - x**3 + 3 * x - b) % p:
            raise ValueError(f"invalid {odd}G for {bits} bits")
        rows.append(f"    {hex(x * r % p)}, {hex(y * r % p)}")
        point = add(point, twice, p)
    header = f"private val generator{bits}: ubitint({bits})[64] = {{"
    return header + "\n" + ",\n".join(rows) + "\n}"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="fail if the checked-in tables differ")
    parser.add_argument("--comb", action="store_true", help="print the fixed-base tables used for signing and key generation")
    parser.add_argument("--sm2", action="store_true", help="print the SM2 fixed-base table")
    args = parser.parse_args()
    source = SOURCE.read_text(encoding="utf-8")
    tables = "\n\n".join(table(source, i, bits) for i, bits in enumerate(WIDTHS))
    names = ("prime", "curve_b", "base_x", "base_y", "group_order")
    combs = "\n\n".join(comb_table(*(parameter(source, name, i) for name in names), bits) for i, bits in enumerate(WIDTHS))
    sm2 = SM2_SOURCE.read_text(encoding="utf-8")
    params = sm2_parameters(sm2)
    sm2_comb = comb_table(*params, 256, sm2=True)
    if args.check:
        # The checked AArch64 kernels use the same parameters as Jvav.
        llvm = Path(__file__).resolve().parents[2] / "stdlib/detail/kernels/big_integer.cpp"
        moduli = llvm.read_text(encoding="utf-8").split("APInt nist_modulus(", 1)[1].split("\n        }", 1)[0]
        for i, bits in enumerate(WIDTHS):
            for name in ("prime", "group_order"):
                value = parameter(source, name, i)
                literal = f'APInt({bits}, "{value:x}", 16)'
                if name == "prime" and bits == 576 and value == (1 << 521) - 1:
                    literal = "APInt::getLowBitsSet(576, 521)"
                if literal not in moduli:
                    raise SystemExit(f"{name} mismatch for {bits} bits in {llvm}")
        if tables not in source or combs not in source:
            raise SystemExit(f"generator tables differ in {SOURCE}")
        moduli = llvm.read_text(encoding="utf-8").split("APInt sm2_modulus(", 1)[1].split("\n        }", 1)[0]
        if any(f'APInt(256, "{n:x}", 16)' not in moduli for n in (params[0], params[-1])):
            raise SystemExit(f"SM2 modulus mismatch in {llvm}")
        if sm2_comb not in sm2:
            raise SystemExit(f"generator table differs in {SM2_SOURCE}")
    else:
        print(sm2_comb if args.sm2 else combs if args.comb else tables)
