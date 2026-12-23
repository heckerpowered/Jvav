"""Compile the two UEFI entry points and package them on a single bootable CD."""
import argparse
import subprocess
import tempfile
from pathlib import Path

import pycdlib
from pyfatfs.PyFat import PyFat
from pyfatfs.PyFatFS import PyFatFS


TARGETS = {"x86_64_uefi": "BOOTX64.EFI", "aarch64_uefi": "BOOTAA64.EFI"}


def make_iso(boot, output):
    with tempfile.TemporaryDirectory() as temp:
        esp = Path(temp) / "efi.img"
        esp.touch()
        volume = PyFat()
        volume.mkfs(str(esp), fat_type=PyFat.FAT_TYPE_FAT16, size=8 * 1024 * 1024, label="JVAV")
        volume.close()
        with PyFatFS(str(esp)) as fs:
            fs.makedirs("EFI/BOOT")
            for name in TARGETS.values():
                fs.writebytes(f"EFI/BOOT/{name}", (boot / name).read_bytes())

        iso = pycdlib.PyCdlib()
        iso.new(vol_ident="JVAV")
        try:
            iso.add_file(str(esp), iso_path="/EFI.IMG;1")
            iso.add_eltorito("/EFI.IMG;1", platform_id=0xef, efi=True,
                             boot_load_size=esp.stat().st_size // 512)
            iso.write(str(output))
        finally:
            iso.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="mamba")
    parser.add_argument("--output", type=Path, default=Path("build/mini-os"))
    args = parser.parse_args()
    boot = args.output / "EFI/BOOT"
    boot.mkdir(parents=True, exist_ok=True)
    source = Path(__file__).with_name("main.jvav")
    for target, name in TARGETS.items():
        subprocess.run([args.compiler, "--target", target, "-O2", source, "-o", boot / name],
                       check=True)
    image = args.output / "Hello-Jvav.iso"
    make_iso(boot, image)
    print(image)


if __name__ == "__main__":
    main()
