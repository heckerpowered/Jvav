# Jvav mini-OS

Boot `Hello-Jvav.iso` to display **Hello Jvav**. The same ISO contains two UEFI applications built from [main.jvav](main.jvav).

| Guest architecture | Mamba target | Boot path inside the EFI volume |
| --- | --- | --- |
| x86-64 | `x86_64_uefi` | `EFI/BOOT/BOOTX64.EFI` |
| ARM64 | `aarch64_uefi` | `EFI/BOOT/BOOTAA64.EFI` |

The loader copies the current [UEFI graphics mode](https://uefi.org/specs/UEFI/2.10/12_Protocols_Console_Support.html), obtains the memory map and retries if the map key expires. Only after [ExitBootServices](https://uefi.org/specs/UEFI/2.10/07_Services_Boot_Services.html#efi-boot-services-exitbootservices) succeeds does the kernel draw the greeting directly into the framebuffer. It keeps the inherited stack and page tables. Target directives select the instruction import, interrupt mask and idle instruction. The rest of the code is shared.

## Boot in a UEFI virtual machine

1. Create an x86-64 or ARM64 VM with UEFI firmware and a graphical display. For VMware Fusion on Apple silicon choose an ARM64 guest. The image is unsigned, so leave Secure Boot off for this VM.
2. Attach `build/mini-os/Hello-Jvav.iso` to the virtual CD/DVD drive, connect it at power-on and boot from that drive. No installation or writable virtual disk is required.
3. The greeting stays on screen until you power off the VM. There is no shell or shutdown command.

The firmware must expose a linear 32-bit RGBX or BGRX framebuffer through GOP. Legacy BIOS and BLT-only modes are unsupported. Both architectures have been booted in QEMU. VMware Fusion has not been tested.

## Build the ISO

From the repository root, use Python 3 and a [UEFI-capable Mamba](../../docs/native-sysroots.md). The Python dependencies are only used to package the FAT16 volume as an [El Torito boot image](https://uefi.org/specs/UEFI/2.10/13_Protocols_Media_Access.html#iso-9660-and-el-torito). PyFatFS currently needs a version of setuptools that provides `pkg_resources`.

```sh
python3 -m venv build/mini-os/venv
. build/mini-os/venv/bin/activate
python3 -m pip install 'setuptools<81' pycdlib pyfatfs
python3 examples/mini-os/build.py --compiler ./build/project
```

Omit `--compiler` to use `mamba` from PATH. The build also leaves both EFI applications in `build/mini-os/EFI/BOOT/`.

## Check the screen in QEMU

Use matching non-Secure-Boot firmware code and variable store files for each architecture. Adjust these example directories to your installation.

```sh
iso=build/mini-os/Hello-Jvav.iso
ovmf=/usr/share/OVMF
python3 examples/mini-os/boot.py "$iso" "$ovmf/OVMF_CODE_4M.fd" "$ovmf/OVMF_VARS_4M.fd"

edk2=/usr/share/qemu
python3 examples/mini-os/boot.py --arch aarch64 "$iso" "$edk2/edk2-aarch64-code.fd" "$edk2/edk2-aarch64-vars.fd"
```

The launcher uses software emulation, a disposable variable store and no networking. It polls the virtual display for up to 45 seconds, checks the letters and colors, then closes QEMU. Add `--screenshot screen.ppm` to keep the last frame. Set `QEMU` to override the emulator path or `QEMU_DATA_DIR` for its data directory.

For a single architecture, pass an EFI application in place of the ISO. This path needs only Mamba, Python 3, QEMU and firmware.

```sh
mkdir -p build/mini-os
mamba --target x86_64_uefi -O2 examples/mini-os/main.jvav -o build/mini-os/BOOTX64.EFI
python3 examples/mini-os/boot.py build/mini-os/BOOTX64.EFI "$ovmf/OVMF_CODE_4M.fd" "$ovmf/OVMF_VARS_4M.fd"
```
