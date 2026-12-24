"""Compatibility command for the old mini-OS output layout. Prefer lakers build."""
import argparse
import os
import shutil
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=os.environ.get("JVAV_COMPILER", "mamba"))
    parser.add_argument("--output", type=Path, default=Path("build/mini-os"))
    args = parser.parse_args()
    compiler = shutil.which(args.compiler)
    if not compiler:
        parser.error(f"cannot find compiler {args.compiler}")
    compiler = Path(compiler).absolute()
    lakers = compiler.with_name("lakers.exe" if os.name == "nt" else "lakers")
    project = Path(__file__).resolve().parent
    result = subprocess.run(
        [lakers if lakers.is_file() else "lakers", "--project", project, "build", "--release"],
        env={**os.environ, "JVAV_COMPILER": str(compiler)},
        stdout=subprocess.PIPE, encoding="utf-8", check=True,
    )
    image = Path(result.stdout.strip())
    boot = args.output / "EFI/BOOT"
    boot.mkdir(parents=True, exist_ok=True)
    for name in ("BOOTX64.EFI", "BOOTAA64.EFI"):
        shutil.copyfile(image.with_name(name), boot / name)
    output = args.output / image.name
    if output.resolve() != image.resolve():
        shutil.copyfile(image, output)
    print(output)


if __name__ == "__main__":
    main()
