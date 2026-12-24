# One guest exit on Intel and AMD

This x86-64 Windows driver uses Jvav for its entry point, page tables, processor state and instruction sequences. `DriverEntry` runs once on a single logical processor. It creates no device and accepts no input. A successful load leaves an empty unload callback.

## Build and inspect

Run from this directory with a KDJ build that includes the Windows driver sysroot.

```sh
lakers build --target x86_64_windows --emit driver --cpu-features vmx,svm --release
driver=.lakers/build/x86_64_windows/release/vm_roundtrip.sys
llvm-readobj --file-headers --coff-imports --coff-basereloc "$driver"
llvm-objdump --x86-asm-syntax=intel -d "$driver"
```

Or build the same project with `mamba --project . --driver --target x86_64_windows --cpu-feature vmx --cpu-feature svm -O2 -o vm_roundtrip.sys`. The feature flags let the assembler encode both paths. [cpu.jvav](src/cpu.jvav) checks the vendor and capabilities at runtime.

## What to look for

[main.jvav](src/main.jvav) pins the calling thread and reserves seven contiguous 4 KiB pages. Two pages hold processor state, four form the nested page tables, and the final page holds the guest. Only that page is mapped into the guest, read-only and executable at physical address zero. The four bytes `B8 56 4A F4` decode in 16-bit mode as `mov ax, 0x4a56` followed by `hlt`.

| Path | Entry and exit | Success |
| --- | --- | --- |
| [Intel VMX](src/intel.jvav) and [native instructions](src/vmx.jvav) | `VMXON`, `VMCLEAR`, `VMPTRLD`, configure EPT and unrestricted guest mode, `VMLAUNCH`, then `VMREAD` at the host return label | Exit reason 12, RIP 3 and EAX 0x4A56 |
| [AMD SVM](src/amd.jvav) | Save EFER and VM_HSAVE_PA, enable SVM, configure NPT, then `CLGI`, `VMRUN`, `STGI` and inspect the VMCB | EXITCODE 0x78, RIP 3 and RAX 0x4A56 |

The driver converts the WDK allocation to one bounded span after checking for allocation failure. Ordinary Jvav functions initialize the guest and the VMCB. Intel receives the first two pages and AMD receives the first page. Hardware access, volatile exit-state reads and calls without a verifiable kernel contract still require explicit safety guarantees.

The success path requires all three comparisons. Intel clears the VMCS, leaves VMX and restores CR4. AMD restores the original host-save address and EFER. Both paths restore flags, free the pages and revert the thread affinity. The driver returns `STATUS_NOT_SUPPORTED` for an unsupported configuration, `STATUS_INSUFFICIENT_RESOURCES` for allocation failure and `STATUS_UNSUCCESSFUL` for a failed transition or unexpected exit.

## Limits

This unsigned sample is for static inspection. It declines a reported hypervisor or an already active virtualization facility. It assumes conventional x64 kernel segments, ordinary unencrypted page addresses, and a compatible processor and firmware. There is no kernel exception recovery for a processor fault during the transition. Disassembly establishes the emitted code and control flow. Only a hardware run can establish a successful VM entry, exit and restoration.

The control fields follow [Intel SDM Volume 3](https://cdrdv2-public.intel.com/843836/325384-sdm-vol-3abcd-dec-24.pdf) and [AMD APM Volume 2, appendices B and C](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/24593.pdf).
