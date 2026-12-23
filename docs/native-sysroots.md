# Built-in native sysroots

[简体中文](native-sysroots.zh-CN.md) · [Windows APIs](windows-sysroot.md) · [Regeneration](../tools/native_sysroot/README.md)

KDJ embeds generated Jvav modules and the symbol lists used by its linker. Pure Jvav programs using the covered APIs can cross-compile without installing a target SDK. The target supplies the implementation at runtime. For additional libraries, C/C++ headers or custom startup code, emit an object with `-c` and use the appropriate target toolchain.

| Platform | x86-64 | ARM64 | Output |
| --- | --- | --- | --- |
| Windows | `x86_64_windows` | `aarch64_windows` | PE .exe |
| Linux | `x86_64_linux` | `aarch64_linux` | ELF |
| macOS | `x86_64_darwin` | `aarch64_darwin` | Mach-O |
| Android | `x86_64_android` | `aarch64_android` | ELF .so |
| iOS / iPadOS | — | `aarch64_ios` | Mach-O .dylib |
| UEFI | `x86_64_uefi` | `aarch64_uefi` | PE32+ .efi |

Use the same target in `mamba --target`, `lakers build --target` and VS Code's `jvav.server.target`. In `build.jvav`, read `context.android`, `context.ios` or `context.uefi`. In application sources use [conditional compilation](lexer.md) to select imports. Android and iOS have separate flags from Linux and macOS. All four set `target.posix`.

## Shared headers

Import a header by its path without the .h extension. For example, `sys/mman.h` maps to `std.system.posix.sys.mman`. Shared record names live in `std.system.posix.types`. The selected platform determines their fields, constants and function signatures. An opaque `void*` can still require a specific record. Check the original header for lifetime, buffer size and error handling. The bindings cover selected C APIs and omit signatures that the generator cannot represent.

Save this as `clock.jvav`. It returns whole monotonic seconds or −1 on failure. The desktop example truncates that value to an exit status. On mobile the library exports `now_seconds`.

```jvav
import std.system.posix.time
import std.system.posix.types

fun now_seconds(): int64 {
    var now = timespec(0, 0)
    unsafe { if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1 }
    return now.tv_sec
}
#if target.linux || target.darwin
fun main(): int = now_seconds() as int
#endif
```

```sh
mamba --target aarch64_linux clock.jvav -o clock
```

## Desktop

Linux provides [epoll](../src/stdlib/system/linux/headers/sys/epoll.jvav), eventfd, timerfd, inotify and other headers. This example owns the descriptor until close. Imported APIs require a compatible glibc on the destination.

```jvav
import std.system.linux.sys.epoll
import std.system.posix.unistd

fun main(): int {
    val fd = epoll_create1(0)
    if (fd < 0) return 1
    return close(fd)
}
```

```sh
mamba --target x86_64_linux linux.jvav -o poller
```

macOS provides Mach time and host services and kqueue. This example reads raw ticks. The unit depends on the machine.

```jvav
import std.system.darwin.mach.mach_time
fun main(): int = mach_absolute_time() as int
```

```sh
mamba --target aarch64_darwin darwin.jvav -o ticks
```

## Mobile libraries

Android targets API 28 and includes [logging](../src/stdlib/system/android/headers/android/log.jvav), assets, configuration, native windows, loopers and sensors. The alias `android_log_print` imports `__android_log_print` from liblog. Place the library in the app's matching ABI directory and call the exported function through a native entry point or JNI bridge.

```jvav
import std.system.android.log
import std.system.posix.unistd

fun log_pid(): int {
    unsafe { return android_log_print(ANDROID_LOG_INFO, c"Jvav", c"pid=%d", getpid()) }
}
```

```sh
mamba --target aarch64_android android.jvav -o libsample.so
```

The iOS target produces an ARM64 device library with minimum OS version 15.0 and an `@rpath` install name. The app build handles embedding and signing. Use `-c` to integrate an object directly into an Xcode target.

```jvav
import std.system.ios.mach.mach_time
fun current_ticks(): uint64 = mach_absolute_time()
```

```sh
mamba --target aarch64_ios ios.jvav -o libsample.dylib
```

Both targets support standard streams and page allocation via libc. Use the POSIX headers for file and socket operations. The desktop file, TCP and process argument adapters are excluded. These commands do not create APKs, signed app bundles or simulator builds.

## UEFI applications

The [firmware entry point](https://uefi.org/specs/UEFI/2.10/04_EFI_System_Table.html) receives an image handle and a borrowed system table. This program calls the console protocol and returns its status. Keep the UTF-16 string zero-terminated. The image has no OS imports.

```jvav
import std.system.uefi

fun efi_main(image: EFI_HANDLE, table: EFI_SYSTEM_TABLE*): EFI_STATUS {
    unsafe {
        if (table == null) return EFI_INVALID_PARAMETER
        val console = table.ConOut
        if (console == null) return EFI_UNSUPPORTED
        val output = console.OutputString
        return output(console, cu"Hello, UEFI!\r\n")
    }
}
```

```sh
mamba --target x86_64_uefi uefi.jvav -o BOOTX64.EFI
```

```sh
mamba --target aarch64_uefi uefi.jvav -o BOOTAA64.EFI
```

[System tables](../src/stdlib/system/uefi/headers/UefiSpec.jvav), input, output and graphics protocols share `std.system.uefi`. An opaque callback slot preserves offsets and cannot be called directly. Boot services and console protocols are available only before a successful `ExitBootServices`. An application returning to firmware should leave boot services active. Taking over as a kernel requires a memory map, startup and interrupt handling. See [freestanding programs](llvm.md#freestanding-programs) for heap and stream providers.
