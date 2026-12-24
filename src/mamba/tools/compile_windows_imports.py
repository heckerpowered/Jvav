"""Index Windows user-mode and kernel-mode imports separately."""
import collections
import re
import sys
from pathlib import Path


def declarations(path):
    dll = None
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        text = line.strip()
        if not text or text.startswith(("//", "/**", "*")):
            continue
        if dll and text == "}":
            dll = None
        elif dll:
            function = re.fullmatch(r"fun ([a-zA-Z_]\w*)\(.*\)(?:: .+)?", text, re.ASCII)
            if not function:
                raise ValueError(f"{path}:{number}: expected one system function per line")
            yield dll, function[1]
        elif text.startswith("extern "):
            block = re.fullmatch(r'extern "system" import "([a-zA-Z0-9_]+\.(?:dll|exe|sys))" \{', text)
            if not block:
                raise ValueError(f"{path}:{number}: expected a system DLL import block")
            dll = block[1].upper()
    if dll:
        raise ValueError(f"{path}: unterminated DLL import block")


def main(output, root):
    libraries = collections.defaultdict(set)
    for source in [*root.glob("*.jvav"), *root.glob("headers/*.jvav"), *root.glob("wdk/*.jvav")]:
        for dll, name in declarations(source):
            libraries[(source.parent.name == "wdk", dll)].add(name)
    # The stack probe and resolver use compiler/provider-specific declarations.
    libraries[False, "KERNELBASE.DLL"].add("__chkstk")
    libraries[False, "WS2_32.DLL"].update(("getaddrinfo", "freeaddrinfo"))
    with output.open("w", encoding="utf-8") as index:
        for (kernel, dll), names in sorted(libraries.items()):
            index.write(f'{{ "{dll}", {str(kernel).lower()}, {{\n')
            for name in sorted(names):
                index.write(f'    "{name}",\n')
            index.write('} },\n')


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
