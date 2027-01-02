"""Embed verified kernel modules in a sorted, independently loadable catalog."""
from pathlib import Path
import struct
import sys


def embed_bitcode(out, name, path):
    data = path.read_bytes()
    # A word array avoids implementation limits on string literals.
    words = [f"0x{x:08x}" for x, in struct.iter_unpack("<I", data)]
    print(f"alignas(8) constexpr std::uint32_t {name}[] = {{", file=out)
    for start in range(0, len(words), 12):
        print(",".join(words[start:start + 12]) + ",", file=out)
    print("};", file=out)


def embed(root, output):
    entries = {}
    modules = set()
    for line in (root / "index").read_text().splitlines():
        platform, name, module, *arguments = line.split()
        key = name, platform, tuple(map(int, arguments))
        if key in entries:
            raise ValueError(f"duplicate kernel {key}")
        entries[key] = int(module)
        modules.add(int(module))
    with output.open("w", encoding="ascii") as out:
        for module in sorted(modules):
            embed_bitcode(out, f"blob{module}", root / f"{module}.bc")
        embed_bitcode(out, "instruction_bitcode", root / "instructions.bc")
        parameters = {(): "{}"}
        for args in sorted({key[2] for key in entries if key[2]}):
            identifier = f"args{len(parameters)}"
            parameters[args] = identifier
            values = ", ".join(map(str, args))
            print(f"constexpr std::int32_t {identifier}[] = {{{values}}};", file=out)
        print("constexpr kernel catalog[] = {", file=out)
        for (name, platform, args), module in sorted(entries.items()):
            print(f'    {{"{name}", "{platform}", blob{module}, {parameters[args]}}},', file=out)
        print("};", file=out)


if __name__ == "__main__":
    embed(Path(sys.argv[1]), Path(sys.argv[2]))
