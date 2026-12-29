# A guest round trip and a JVX boot demo

This x86-64 Windows driver uses Jvav for its entry point, page tables, processor state and instruction sequences. `DriverEntry` runs one of two built-in programs on a single logical processor. It creates no device and accepts no guest code from the loader. A successful load leaves an empty unload callback.

## Build and inspect

The [build script](build.jvav) declares the kernel driver and a [Jvav console loader](vm_loader/src/main.jvav). Run from this directory with an LLVM-enabled KDJ. To build both products and test-sign the driver, put OpenSSL and osslsigncode on the build host's `PATH`.

```sh
lakers build --target x86_64_windows --cpu-features vmx,svm --release --test-sign
driver=.lakers/build/x86_64_windows/release/vm_roundtrip.sys
llvm-readobj --file-headers --coff-imports --coff-basereloc "$driver"
llvm-objdump --x86-asm-syntax=intel -d "$driver"
```

The output directory contains `vm_loader.exe`, `vm_roundtrip.sys` and the public test certificate `vm_roundtrip.cer`. Only the driver receives a [test signature](../../docs/windows-sysroot.md#test-sign-a-driver). For offline inspection without the signing tools, omit `--test-sign`. The feature flags let the assembler encode both paths. The [standard library](../../src/stdlib/system/windows/virtualization/cpu.jvav) checks the vendor and capabilities at runtime.

To build one product, add `--product vm_roundtrip` or `--product vm_loader`. Omit `--test-sign` for a loader-only build. The explicit `--emit driver` option selects a single output. For a direct unsigned build, use `mamba --project . --product vm_roundtrip --driver --target x86_64_windows --cpu-feature vmx --cpu-feature svm -O2 -o vm_roundtrip.sys`.

## Run once on a test machine

**This runs privileged CPU instructions in the Windows kernel. A hardware fault can crash the system.** Read the [limits](#limits) first. Use a dedicated x64 test machine whose [Windows signing policy](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/the-testsigning-boot-configuration-option) already allows this driver. Keep the matching executable and driver together in a trusted local directory that unprivileged users cannot modify.

Run `vm_loader.exe --help` to see usage without accessing the Service Control Manager. From an elevated Windows terminal, request one run explicitly.

```powershell
.\vm_loader.exe --run
```

The loader resolves `vm_roundtrip.sys` beside its own executable, creates the demand-start service `JvavVmRoundtrip` and calls [StartServiceW](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/nf-winsvc-startservicew). For a driver the call waits for initialization, including this sample's guest exit. On success the loader immediately requests an unload. It marks the service it created for deletion even if startup fails, then closes the handle. [Windows completes deletion](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/nf-winsvc-deleteservice) after the driver stops and all service handles close.

Exit code 0 indicates successful initialization, stop and cleanup request. Code 2 indicates incorrect arguments. Code 1 indicates a failure. If unloading fails, the driver may remain active. Inspect the reported service state before retrying. The loader leaves an existing service untouched, accepts no driver path, installs no certificates and makes no boot policy changes.

## Boot the JVX demo on Intel or AMD

With the same test machine precautions, run the following command instead of `--run`.

```powershell
.\vm_loader.exe --demo
```

The [boot sequence](vm_roundtrip/src/jvx.jvav) defines eight fictional JVX mnemonics. Each supplies an opcode and a 16-bit AX result. The sequence appears to bring up a machine from POST through kernel startup, but the guest stays in real mode throughout. Both `--run` and `--demo` select Intel VMX or AMD SVM at runtime.

Each eight-byte slot starts with `0F 0B 4A 58 op` (UD2, ASCII JX and an opcode). The first run stops at the invalid opcode. The driver retries at the same instruction with the JVX decoder enabled. Each of the eight expected exception exits supplies one UTF-16 code unit in AX. The real x86 instruction `MOV [addr], AX` in the remaining three bytes writes it into a separate writable, non-executable guest page at 0x1000. A final HLT at 0x40 ends the program. The driver rejects unexpected exits and checks every store.

On Intel, the driver launches once with `VMLAUNCH` and uses `VMRESUME` for the retry and each subsequent store. It checks the exception vector, type and guest RIP before advancing past the five-byte JVX prefix. It loads AX before resuming. On AMD, the driver writes AX and the next RIP into the VMCB before each `VMRUN`. Both paths check the generated store address and reject unassigned opcodes.

The loader selects this program by creating the temporary `JvavVmJvx` service. After restoring the CPU state, the driver publishes the 16 output bytes as the `BootScreen` binary value on that service key. The loader reads it before requesting unload and deletion, then displays the message. Console output uses UTF-16 and redirected output uses UTF-8. The demo requires a matching loader and driver.

## What to look for with `--run`

[main.jvav](vm_roundtrip/src/main.jvav) calls [`run_real_mode(0x4a56)`](../../src/stdlib/system/windows/virtualization/real_mode.jvav), which pins the calling thread and reserves seven contiguous 4 KiB pages. Two pages hold processor state, four form the nested page tables, and the final page holds the guest. Only that page is mapped into the guest, read-only and executable at physical address zero. The four bytes `B8 56 4A F4` decode in 16-bit mode as `mov ax, 0x4a56` followed by `hlt`.

| Path | Entry and exit | Success |
| --- | --- | --- |
| [Intel VMX](../../src/stdlib/system/windows/virtualization/vmx.jvav) | `VMXON`, `VMCLEAR`, `VMPTRLD`, configure EPT and unrestricted guest mode, `VMLAUNCH`, then `VMREAD` after returning to the host | Exit reason 12, RIP 3 and EAX 0x4A56 |
| [AMD SVM](../../src/stdlib/system/windows/virtualization/svm.jvav) | Save EFER and VM_HSAVE_PA, enable SVM, configure NPT, then `CLGI`, `VMRUN`, `STGI` and inspect the VMCB | EXITCODE 0x78, RIP 3 and RAX 0x4A56 |

The driver converts the WDK allocation to one bounded span after checking for allocation failure. Ordinary Jvav functions initialize the guest and the VMCB. Intel receives the first two pages and AMD receives the first page. Hardware access, volatile exit-state reads and calls without a verifiable kernel contract still require explicit safety guarantees.

The success path requires all three comparisons. Intel clears the VMCS, leaves VMX and restores CR4. AMD restores the original host-save address and EFER. Both paths restore flags, free the pages and revert the thread affinity. The driver returns `STATUS_NOT_SUPPORTED` for an unsupported configuration, `STATUS_INSUFFICIENT_RESOURCES` for allocation failure and `STATUS_UNSUCCESSFUL` for a failed transition or unexpected exit.

## Limits

For [nested virtualization](https://learn.microsoft.com/en-us/virtualization/hyper-v-on-windows/tlfs/nested-virtualization), use an x64 Hyper-V guest with virtualization extensions exposed to that VM. When a hypervisor is present, both paths require the [`Hv#1` interface](https://learn.microsoft.com/en-us/virtualization/hyper-v-on-windows/tlfs/feature-discovery) and reject partitions with the [`CreatePartitions` privilege](https://learn.microsoft.com/en-us/virtualization/hyper-v-on-windows/tlfs/datatypes/hv_partition_privilege_mask). This check excludes the usual Hyper-V root partition. It is independent of the Windows account running the loader.

- Intel requires firmware-authorized VMX, true controls, unrestricted guest mode, four-level write-back EPT and single-context INVEPT. The driver declines an active VMX owner or an enabled CR4.CET bit.
- AMD requires SVM, nested paging and at least two ASIDs. The driver declines disabled or already active SVM. The demo also requires enabled NX.

The driver assumes conventional x64 kernel segments, ordinary unencrypted page addresses, and a compatible processor and firmware. There is no kernel exception recovery for a processor fault during the transition. Disassembly establishes the emitted code and control flow. Only a hardware run can establish a successful VM entry, exit and restoration.

The control fields follow [Intel SDM Volume 3](https://cdrdv2-public.intel.com/843836/325384-sdm-vol-3abcd-dec-24.pdf) and [AMD APM Volume 2, appendices B and C](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/24593.pdf).
