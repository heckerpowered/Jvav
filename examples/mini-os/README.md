# Jvav mini-OS

Boot `Hello-Jvav.iso` to display **Hello Jvav**. Both UEFI applications use the same [build.jvav](build.jvav) project and [kernel source](src/main.jvav).

| Guest architecture | Mamba target | Boot path inside the EFI volume |
| --- | --- | --- |
| x86-64 | `x86_64_uefi` | `EFI/BOOT/BOOTX64.EFI` |
| ARM64 | `aarch64_uefi` | `EFI/BOOT/BOOTAA64.EFI` |

The loader copies the [UEFI graphics mode](https://uefi.org/specs/UEFI/2.10/12_Protocols_Console_Support.html), obtains the memory map and retries if the map key expires. Only after [ExitBootServices](https://uefi.org/specs/UEFI/2.10/07_Services_Boot_Services.html#efi-boot-services-exitbootservices) succeeds does the kernel draw directly into the framebuffer. It keeps the inherited stack and page tables.

## Boot in a UEFI virtual machine

1. Create an x86-64 or ARM64 VM with UEFI firmware and a graphical display. For VMware Fusion on Apple silicon choose an ARM64 guest. The image is unsigned, so leave Secure Boot off for this VM.
2. Attach the `Hello-Jvav.iso` printed by Lakers to the virtual CD/DVD drive, connect it at power-on and boot from that drive. No installation or writable virtual disk is required.
3. With a valid film the VM plays it once and requests shutdown. Otherwise the greeting stays on screen until you power off the VM.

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
cmake --build build --target mamba lakers
export JVAV_COMPILER="$PWD/build/mamba"
iso=$(./build/lakers --project examples/mini-os build --release)
echo "$iso"
```

[build.jvav](build.jvav) declares both executables and their destinations in a FAT16 volume. Lakers resolves each target separately and compiles independent inputs in parallel. The build script runs on the host to write the [El Torito boot image](https://uefi.org/specs/UEFI/2.10/13_Protocols_Media_Access.html#iso-9660-and-el-torito) using [std.image.fat](../../src/stdlib/image/fat.jvav) and [std.image.iso](../../src/stdlib/image/iso.jvav). `lakers check` checks both targets without writing the image.

## Build one EFI application

An explicit [UEFI target](../../docs/native-sysroots.md) bypasses packaging. From the repository root, use either command and copy the resulting application to the boot path in the table above on a FAT volume.

```sh
x64=$(lakers --project examples/mini-os build --target x86_64_uefi --release)
arm=$(lakers --project examples/mini-os build --target aarch64_uefi --release)
```

## Optional animation

A fresh checkout boots directly to the greeting. If you have a compatible `BOOT.JVF`, place it beside `build.jvav` and rebuild. Lakers includes it at the root of the boot volume for both architectures. For a standalone EFI application, place it at the root of the same FAT volume. The animation and its authoring tools are not distributed with this example.

**Use a disposable VM with 512 MiB of RAM for playback. The guest requests shutdown after the last frame.** Move `BOOT.JVF` out of the project and rebuild to restore the greeting.

The [player](src/film.jvav) reads the animation before leaving firmware services. The desktop variant embeds glyphs for the [scripted desktop](src/desktop.jvav). The [compositor](src/graphics.jvav) renders at up to 1920×1080. The desktop has no input handling or general-purpose applications.
