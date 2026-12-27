# Jvav mini-OS

Boot `Hello-Jvav.iso` to display **Hello Jvav**, play the [website film](#play-the-website-film), or let the film [turn into a desktop](#let-the-film-turn-into-a-desktop). Both UEFI applications use the same [build.jvav](build.jvav) project and [kernel source](src/main.jvav).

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

## Play the website film

Use a disposable VM with 512 MiB of RAM. **The film image automatically powers off the machine that boots it.** The converter needs Python with NumPy and OpenCV. From the repository root, pass a local copy of the Chinese homepage video.

```sh
python3 examples/mini-os/film.py /path/to/optical-zh.mp4
lakers --project examples/mini-os build --release
```

[film.py](film.py) writes a generated, untracked `BOOT.JVF` beside `build.jvav`. Lakers includes it once at the root of the boot volume for both architectures. Move it out of the project and rebuild to restore the greeting. For a standalone EFI application, place the file at the root of the same FAT volume.

The converter samples the silent 60 fps original at 30 fps, preserving its 1920×1080 frame size. It quantizes the website's ink and blue gradients to 32 palette entries and compresses runs of changed and unchanged pixels with zlib. This format is specific to the typography in this film. The input budget is 8,000,000 compressed bytes and 32 MiB of decoded commands.

The loader reads the film before the firmware handoff. It prefers 1920×1080, otherwise it chooses the linear mode with the largest 16:9 picture. The [kernel player](src/film.jvav) decodes the commands into reserved memory and draws changed runs at their scaled positions. It waits for frame deadlines using the calibrated x86 timestamp counter or ARM virtual counter and calls [ResetSystem](https://uefi.org/specs/UEFI/2.10/08_Services_Runtime_Services.html#reset-system) with `EfiResetShutdown` after the last frame. The guest polls its clock during playback and can occupy one virtual CPU.

## Let the film turn into a desktop

Use the 4,462-frame, 60 fps Chinese homepage film with `--desktop`. In addition to NumPy and OpenCV, the converter uses Pillow to rasterize captions and glyphs. It looks for PingFang and Arial Bold on macOS. On other systems, pass `--chinese-font /path/to/chinese.ttf --latin-font /path/to/bold.ttf`. Use `--face` to select a zero-based face in a Chinese font collection.

```sh
python3 examples/mini-os/film.py --desktop /path/to/optical-zh.mp4
lakers --project examples/mini-os build --release
```

The same ISO runs on both architectures and includes all the pixels and glyphs needed at boot. Allow about 77 seconds for playback after the first frame. **The guest requests shutdown at the end.** Running the converter again without `--desktop` replaces `BOOT.JVF` with the original fullscreen version for the next build.

At “有啊。” the [kernel](src/desktop.jvav) holds the decoded frame, shrinks it into a window and continues playing. The pointer, window movements and clicks follow a script. The system panel reads the guest CPU identity, conventional memory available at the firmware handoff, framebuffer dimensions and elapsed kernel time. The [CPU reader](src/machine.jvav) uses the x86 brand string or the ARM main ID register.

The desktop stream (`JVF2`) contains glyph masks and the first 1,645 video frames. The kernel draws the escaping braces, dialogue and credits directly after those frames run out. The [compositor](src/graphics.jvav) uses a video buffer, a cached skyline and a back buffer, each reserved at up to 1920×1080. The desktop has no input handling or general-purpose applications.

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

[build.jvav](build.jvav) declares both executables and their destinations in a FAT16 volume. Lakers resolves each target separately and compiles independent inputs in parallel. The build script runs on the host to write the [El Torito boot image](https://uefi.org/specs/UEFI/2.10/13_Protocols_Media_Access.html#iso-9660-and-el-torito) using [std.image.fat](../../src/stdlib/image/fat.jvav) and [std.image.iso](../../src/stdlib/image/iso.jvav). `lakers check` checks both targets without writing the image.

The old `python3 examples/mini-os/build.py --compiler ./build/project` command delegates to Lakers and copies the outputs to `build/mini-os/Hello-Jvav.iso` and `build/mini-os/EFI/BOOT/`. It needs no third-party Python packages.

## Build one EFI application

An explicit [UEFI target](../../docs/native-sysroots.md) bypasses packaging. From the repository root, use either command and keep its printed path for QEMU.

```sh
x64=$(lakers --project examples/mini-os build --target x86_64_uefi --release)
arm=$(lakers --project examples/mini-os build --target aarch64_uefi --release)
```

## Check the greeting in QEMU

The pixel check below expects a greeting-only image. To watch the film, boot the ISO in a graphical UEFI VM as described above.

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
