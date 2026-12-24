# Jvav mini-OS

Boot `Hello-Jvav.iso` to display **Hello Jvav**. Both UEFI applications use the same [build.jvav](build.jvav) project and [kernel source](src/main.jvav).

| Guest architecture | Mamba target | Boot path inside the EFI volume |
| --- | --- | --- |
| x86-64 | `x86_64_uefi` | `EFI/BOOT/BOOTX64.EFI` |
| ARM64 | `aarch64_uefi` | `EFI/BOOT/BOOTAA64.EFI` |

The loader copies the current [UEFI graphics mode](https://uefi.org/specs/UEFI/2.10/12_Protocols_Console_Support.html), obtains the memory map and retries if the map key expires. Only after [ExitBootServices](https://uefi.org/specs/UEFI/2.10/07_Services_Boot_Services.html#efi-boot-services-exitbootservices) succeeds does the kernel draw the greeting directly into the framebuffer. It keeps the inherited stack and page tables. Target directives select the instruction import, interrupt mask and idle instruction. The rest of the code is shared.

## Boot in a UEFI virtual machine

1. Create an x86-64 or ARM64 VM with UEFI firmware and a graphical display. For VMware Fusion on Apple silicon choose an ARM64 guest. The image is unsigned, so leave Secure Boot off for this VM.
2. Attach the `Hello-Jvav.iso` printed by Lakers to the virtual CD/DVD drive, connect it at power-on and boot from that drive. No installation or writable virtual disk is required.
3. The greeting stays on screen until you power off the VM. There is no shell or shutdown command.

The firmware must expose a linear 32-bit RGBX or BGRX framebuffer through GOP. Legacy BIOS and BLT-only modes are unsupported. Both architectures have been booted in QEMU. VMware Fusion has not been tested.

## Build the dual-architecture ISO

Run these commands from the repository root with a current KDJ toolchain.

```sh
cd examples/mini-os
lakers build --release
```

The command prints the path to `Hello-Jvav.iso`. The two EFI files are next to it. Plain `lakers build` selects a debug build. Neither build requires Python, a FAT formatter or an ISO authoring tool.

For an in-tree toolchain, use the matching pair of executables from the repository root.

```sh
cmake --build build --target project lakers
export JVAV_COMPILER="$PWD/build/project"
iso=$(./build/lakers --project examples/mini-os build --release)
echo "$iso"
```

[build.jvav](build.jvav) declares both executables and their destinations in a FAT16 volume. Lakers resolves each target separately and compiles independent inputs in parallel. The build script runs on the host to write the [El Torito boot image](https://uefi.org/specs/UEFI/2.10/13_Protocols_Media_Access.html#iso-9660-and-el-torito) using [std.image.fat](../../src/stdlib/image/fat.jvav) and [std.image.iso](../../src/stdlib/image/iso.jvav). Only the EFI code goes into the volume. `lakers check` checks both targets without writing the image.

The old `python3 examples/mini-os/build.py --compiler ./build/project` command delegates to Lakers and copies the outputs to `build/mini-os/Hello-Jvav.iso` and `build/mini-os/EFI/BOOT/`. It needs no third-party Python packages.

## Build one EFI application

An explicit [UEFI target](../../docs/native-sysroots.md) bypasses packaging. From the repository root, use either command and keep its printed path for QEMU.

```sh
x64=$(lakers --project examples/mini-os build --target x86_64_uefi --release)
arm=$(lakers --project examples/mini-os build --target aarch64_uefi --release)
```

## Check the screen in QEMU

Use matching non-Secure-Boot firmware code and variable store files for each architecture. Adjust these example directories to your installation.

```sh
iso=$(lakers --project examples/mini-os build --release)
ovmf=/usr/share/OVMF
python3 examples/mini-os/boot.py "$iso" "$ovmf/OVMF_CODE_4M.fd" "$ovmf/OVMF_VARS_4M.fd"

edk2=/usr/share/qemu
python3 examples/mini-os/boot.py --arch aarch64 "$iso" "$edk2/edk2-aarch64-code.fd" "$edk2/edk2-aarch64-vars.fd"
```

The launcher uses software emulation, a disposable variable store and no networking. It polls the virtual display for up to 45 seconds, checks the letters and colors, then closes QEMU. Add `--screenshot screen.ppm` to keep the last frame. Set `QEMU` to override the emulator path or `QEMU_DATA_DIR` for its data directory.

For a single architecture, pass the EFI application built above in place of the ISO.

```sh
python3 examples/mini-os/boot.py "$x64" "$ovmf/OVMF_CODE_4M.fd" "$ovmf/OVMF_VARS_4M.fd"
python3 examples/mini-os/boot.py --arch aarch64 "$arm" "$edk2/edk2-aarch64-code.fd" "$edk2/edk2-aarch64-vars.fd"
```
