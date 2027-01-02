"""Index system symbols for the SDK-independent native linker."""
import re
import sys
from collections import defaultdict
from pathlib import Path


def main(output, root):
    exports = defaultdict(set)
    platforms = ("linux", "android", "darwin", "ios")
    for platform in platforms:
        headers = (root / platform / "headers").rglob("*.jvav")
        adapters = (root.parent / "detail/os").rglob(f"*_{platform}.jvav")
        for path in (*headers, *adapters):
            source = path.read_text(encoding="utf-8")
            for library, body in re.findall(r'extern "C" import "([\w.]+)" \{([^}]+)\}', source):
                exports[platform, library].update(re.findall(r'^    fun (\w+)\(', body, re.MULTILINE))
            for library, name in re.findall(r'extern "C" import "([\w.]+)!(\w+)" fun ', source):
                exports[platform, library].add(name)
    # Include data symbols and reexports used by the native UI host. Framework
    # install names contain a version directory specific to each framework.
    install_names = {}
    for line in (root / "darwin/frameworks.tsv").read_text(encoding="utf-8").splitlines():
        path, *symbols = line.split("\t")
        key = "darwin", path.rsplit("/", 1)[1] + ".framework"
        install_names[key] = path
        exports[key].update(symbols)
    # Resolve object-file spelling here, including Mach-O's prefix. Loader
    # entries with native linker names must keep their original spelling.
    def symbol(platform, name):
        return "_" + name if platform in ("darwin", "ios") else name

    for key, names in exports.items():
        exports[key] = {symbol(key[0], name) for name in names}
    supplemental = root / "exports.tsv"
    for number, row in enumerate(supplemental.read_text(encoding="utf-8").splitlines(), 1):
        if not row or row.startswith("#"):
            continue
        images, spelling, symbols = row.split("\t")
        for image in images.split():
            platform, library = image.split("/")
            if platform not in platforms or not re.fullmatch(r"[\w.]+", library, re.ASCII) or spelling not in ("C", "linker"):
                raise ValueError(f"{supplemental}:{number}: unknown system image or symbol convention")
            for name in symbols.split():
                if not re.fullmatch(r"[a-zA-Z_]\w*", name, re.ASCII):
                    raise ValueError(f"{supplemental}:{number}: invalid system symbol {name}")
                exports[platform, library].add(symbol(platform, name) if spelling == "C" else name)
    with output.open("w", encoding="utf-8") as file:
        for (platform, library), names in sorted(exports.items()):
            file.write(f'{{"{platform}", "{library}", {{\n')
            for name in sorted(names):
                file.write(f'    "{name}",\n')
            install_name = install_names.get((platform, library), "")
            file.write(f'}},"{install_name}"}},\n')


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
