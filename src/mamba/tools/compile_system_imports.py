"""Index system symbols for the SDK-independent native linker."""
import re
import sys
from collections import defaultdict
from pathlib import Path


def main(output, root):
    exports = defaultdict(set)
    for platform in ("linux", "android", "darwin", "ios"):
        for path in (root / platform / "headers").rglob("*.jvav"):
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
    with output.open("w", encoding="utf-8") as file:
        for (platform, library), names in sorted(exports.items()):
            file.write(f'{{"{platform}", "{library}", {{\n')
            for name in sorted(names):
                file.write(f'    "{name}",\n')
            install_name = install_names.get((platform, library), "")
            file.write(f'}},"{install_name}"}},\n')


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
