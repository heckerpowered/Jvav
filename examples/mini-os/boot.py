"""Boot the mini-OS in QEMU and check the pixels of the greeting via QMP."""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def qmp(vm, command, **arguments):
    vm.stdin.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
    vm.stdin.flush()
    for line in vm.stdout:
        response = json.loads(line)
        if "error" in response:
            sys.exit(response["error"]["desc"])
        if "return" in response:
            return
    sys.exit("QEMU stopped before the screen could be checked")


def has_greeting(frame):
    magic, size, maximum, pixels = frame.split(b"\n", 3)
    width, height = map(int, size.split())
    if magic != b"P6" or maximum != b"255" or len(pixels) != width * height * 3:
        sys.exit("Unexpected QEMU screenshot format")
    scale = max(1, min(width // 96, height // 14))
    left = (width - 59 * scale) // 2
    top = (height - 7 * scale) // 2
    background = bytes.fromhex("101827")
    if pixels[:3] != background:
        return False
    # Sample the center of every cell, including spaces between letters.
    glyphs = {
        "H": "1111111f111111", "e": "00000e111f100e", "l": "0c04040404040e",
        "o": "00000e1111110e", " ": "00000000000000", "J": "0f02020202120c",
        "v": "00001111110a04", "a": "00000e010f110f",
    }
    for index, char in enumerate("Hello Jvav"):
        ink = bytes.fromhex("f4f7fc" if index < 5 else "5de4c7")
        for y, row in enumerate(bytes.fromhex(glyphs[char])):
            for x in range(6):
                px = left + (index * 6 + x) * scale + scale // 2
                py = top + y * scale + scale // 2
                offset = (py * width + px) * 3
                expected = ink if row & (16 >> x) else background
                if pixels[offset:offset + 3] != expected:
                    return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="bootable ISO or standalone EFI application")
    parser.add_argument("code", type=Path, help="UEFI code flash")
    parser.add_argument("variables", type=Path, help="matching UEFI variable store template")
    parser.add_argument("--arch", choices=["x86_64", "aarch64"], default="x86_64")
    parser.add_argument("--screenshot", type=Path, help="save the last screen as a PPM")
    args = parser.parse_args()
    arm = args.arch == "aarch64"
    with tempfile.TemporaryDirectory(prefix="jvav-boot-") as temp:
        root = Path(temp)
        shutil.copyfile(args.variables, root / "vars.fd")
        command = [
            os.environ.get("QEMU", f"qemu-system-{args.arch}"),
            "-machine", "virt" if arm else "q35", "-accel", "tcg", "-m", "512M",
            "-nic", "none", "-display", "none", "-serial", "none", "-qmp", "stdio", "-no-reboot",
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={args.code.resolve()}",
            "-drive", "if=pflash,format=raw,unit=1,file=vars.fd",
        ]
        if "QEMU_DATA_DIR" in os.environ:
            command += ["-L", os.environ["QEMU_DATA_DIR"]]
        if arm:
            command += ["-cpu", "cortex-a72", "-device", "ramfb"]
        else:
            command += ["-vga", "std"]
        if args.image.suffix.lower() == ".iso":
            command += [
                "-device", "virtio-scsi-pci",
                "-drive", f"id=cd,if=none,format=raw,readonly=on,media=cdrom,file={args.image.resolve()}",
                "-device", "scsi-cd,drive=cd,bootindex=1",
            ]
        else:
            boot = root / "esp/EFI/BOOT"
            boot.mkdir(parents=True)
            shutil.copyfile(args.image, boot / ("BOOTAA64.EFI" if arm else "BOOTX64.EFI"))
            command += ["-drive", "if=virtio,format=raw,readonly=on,file=fat:esp"]

        with subprocess.Popen(command, cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True) as vm:
            try:
                qmp(vm, "qmp_capabilities")
                deadline = time.monotonic() + 45
                while True:
                    time.sleep(0.5)
                    qmp(vm, "screendump", filename="screen.ppm")
                    frame = (root / "screen.ppm").read_bytes()
                    if has_greeting(frame):
                        qmp(vm, "quit")
                        vm.wait(timeout=5)
                        print(f"{args.arch} displayed Hello Jvav")
                        break
                    if time.monotonic() >= deadline:
                        sys.exit(f"{args.arch} did not display the greeting within 45 seconds")
            finally:
                if vm.poll() is None:
                    vm.terminate()
                if args.screenshot and (root / "screen.ppm").exists():
                    shutil.copyfile(root / "screen.ppm", args.screenshot)


if __name__ == "__main__":
    main()
