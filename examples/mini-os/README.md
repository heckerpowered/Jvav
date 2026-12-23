# Jvav mini-OS

This x86-64 boot example puts the EFI loader and kernel in one image. The loader reads the UEFI memory map, retries if the map key expires and calls `kernel_main` only after [ExitBootServices](https://uefi.org/specs/UEFI/2.10/07_Services_Boot_Services.html#efi-boot-services-exitbootservices) succeeds. The kernel disables interrupts and reports the descriptor count directly to QEMU's debug console. It keeps the inherited stack and page tables. It has no scheduler, drivers for physical hardware or shell.

## Boot in QEMU

Use a Mamba build with [UEFI support](../../docs/native-sysroots.md), Python 3, `qemu-system-x86_64` and a matching pair of non-Secure-Boot OVMF firmware files. From the repository root, replace the firmware directory below with the one on your system.

```sh
mkdir -p build/mini-os
mamba --target x86_64_uefi -O2 examples/mini-os/main.jvav -o build/mini-os/BOOTX64.EFI
ovmf=/usr/share/OVMF
python3 examples/mini-os/boot.py build/mini-os/BOOTX64.EFI "$ovmf/OVMF_CODE_4M.fd" "$ovmf/OVMF_VARS_4M.fd"
```

Set `QEMU` to an absolute path if the executable is outside PATH. The launcher uses software emulation with 128 MiB of RAM, no networking, a read-only boot directory and a temporary copy of the firmware variables. No disk image or persistent virtual machine is required.

```text
Jvav EFI loader entered
Jvav kernel online | UEFI boot services off | memory descriptors = 113
```

The descriptor count varies with the firmware and VM configuration. The first line confirms only that firmware entered the loader. The launcher requires the second line and QEMU exit status 33, produced by writing 0x10 to the debug exit device. It returns zero on success. Use this image only inside QEMU.
