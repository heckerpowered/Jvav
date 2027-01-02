# Windows sysroot for Jvav

For a pure Jvav program using the APIs below, KDJ can produce a Windows x64 or ARM64 executable on a supported host without installing the Windows SDK or MinGW. Mamba embeds the Jvav declarations and builds COFF import libraries for the selected target. The target machine supplies the Windows DLLs at run time.

## Choose the application subsystem

The default is `console`. Use `--subsystem windows` for an application that starts without requesting a console. Both choices call the same Jvav `main`. The application supplies its own windows and event loop.

Set the default for a product in `build.jvav`.

```jvav
import std.build

fun build(context: build_context) {
    context.application("desktop") {
        target = "x86_64_windows"
        subsystem = windows_subsystem
    }
}
```

Use `lakers build --subsystem console` to override that choice for one build. For a portable product, set `subsystem` only when `context.windows` is true. The option applies to native Windows application executables. Test runners retain their console, and drivers and UEFI images keep their own subsystems.

## Kernel drivers

Import [WDK modules](../src/stdlib/system/windows/wdk/) by header name. `std.system.windows.wdk.wdm` supplies `DRIVER_OBJECT`, `std.system.windows.wdk.ntddk` supplies kernel memory APIs, and `std.system.windows.wdk.ntstatus` supplies status constants. Other modules include `ntifs`, `fltkernel` and `ndis`. The compiler embeds Jvav declarations and writes COFF import libraries for the selected Windows architecture. No local WDK is needed for these imports.

Use `mamba --driver --target x86_64_windows` or `lakers build --emit driver --target aarch64_windows` for a native subsystem image. Supply a global `fun DriverEntry(driver: DRIVER_OBJECT*, registry_path: UNICODE_STRING*): NTSTATUS`. The [virtualization project](../examples/virtualization-driver/) shows the x64 build, CPU features and offline inspection.

Coverage is limited to shared, representable declarations and direct imports. Framework dispatch through KMDF and UMDF, INF generation and catalog signing are outside this projection. Review target OS availability and the [WDK source selection](../tools/windows_sysroot/README.md) before using a routine.

### Test-sign a driver

Lakers can embed a test signature in a Windows x64 or ARM64 `.sys` on Linux, macOS and Windows. Put [OpenSSL](https://docs.openssl.org/3.0/man1/openssl-req/) and [osslsigncode](https://github.com/mtrojnar/osslsigncode) on the build host's `PATH`. Use a version of osslsigncode that supports `verify -require-leaf-hash`. These tools are separate from KDJ and only needed for signing. No Windows SDK or existing certificate is required.

Declare the driver in `build.jvav` and run `lakers build`.

```jvav
import std.build

fun build(context: build_context) {
    context.driver("example") {
        test_sign()
    }
}
```

The default architecture matches the host. Use `--target x86_64_windows` or `--target aarch64_windows` to select it explicitly. Omit `test_sign()` to build unsigned by default. For a single invocation, `lakers build --test-sign` signs all selected driver products. For an existing application project with a `DriverEntry`, select the driver format explicitly.

```sh
lakers build --emit driver --target x86_64_windows --test-sign
```

On the first signed build, Lakers generates an RSA-2048 key and a self-signed X.509 code-signing certificate valid for 365 days. It signs with SHA-256 and verifies the embedded Authenticode signature against that certificate before publishing `example.sys` and its public DER certificate `example.cer` together. A signing or verification failure stops the build. An unsigned rebuild removes the old companion certificate. Checks, metadata queries, intermediate outputs and direct Mamba invocations do not sign files.

The project directory and product name identify the key across architectures and build profiles. Moving a checkout or renaming the product selects a different identity. The private key is an unencrypted PEM file protected by local filesystem permissions. Keep the following user data directory private and outside source control.

| Host | Identity storage |
| --- | --- |
| Linux | `$XDG_DATA_HOME/jvav-test-signing` or `~/.local/share/jvav-test-signing` |
| macOS | `~/Library/Application Support/jvav-test-signing` |
| Windows | `%LOCALAPPDATA%\jvav-test-signing` |

`lakers clean` keeps the keys. If a certificate expires, move its identity directory (shown in the signing error) to a private backup location and rebuild to issue a new one. Share only the public `.cer` with the test machine. Lakers does not install certificates or change Windows boot settings. [Windows test signing](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/how-to-test-sign-a-driver-package) is for development only. Windows still applies its [driver loading policy](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/the-testsigning-boot-configuration-option).

## Build a dialog

Save this as `hello.jvav`. The [MessageBoxW](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-messageboxw) call blocks until the user dismisses the dialog.

```jvav
import std.system.windows
import std.system.windows.kernel32
import std.system.windows.user32
import std.system.windows.ntdll

fun main(): int {
    var name = UNICODE_STRING(0, 0, null)
    unsafe {
        RtlInitUnicodeString(&name, cu"Jvav")
        if (MessageBoxW(0, cu"Hello, Windows!", name.Buffer, MB_ICONINFORMATION) == 0) return GetLastError() as int
    }
    return 0
}
```

```sh
mamba --target x86_64_windows --subsystem windows hello.jvav -o hello-x64.exe
mamba --target aarch64_windows --subsystem windows hello.jvav -o hello-arm64.exe
```

For a [Lakers project](kdj.md), use `lakers build --target x86_64_windows --subsystem windows` or select `aarch64_windows`. In VS Code, set `jvav.server.target` to the same target to get Windows completions and hover documentation. Run the executable on the chosen Windows architecture.

`cu"Jvav"` is a static, zero-terminated UTF-16 literal. `RtlInitUnicodeString` refers to that storage. Passing `name.Buffer` to the dialog is valid because this particular buffer has a terminator. An arbitrary [UNICODE_STRING](https://learn.microsoft.com/en-us/windows/win32/api/ntdef/ns-ntdef-_unicode_string) need not have one. For a simple caption, pass the literal directly and omit the NT call.

## Import by header

Use the lowercase stem of the declaring [MinGW-w64 header](../src/stdlib/system/windows/headers/) as the last namespace component. For example, [sysinfoapi.h](../src/stdlib/system/windows/headers/sysinfoapi.jvav) declares `GetSystemTime`, and [minwinbase.h](../src/stdlib/system/windows/headers/minwinbase.jvav) defines `SYSTEMTIME`. The following program returns the current UTC hour as its exit status.

```jvav
import std.system.windows.minwinbase
import std.system.windows.sysinfoapi

fun main(): int {
    var now: SYSTEMTIME[1] = {}
    unsafe { GetSystemTime(&now[0]) }
    return now[0].wHour as int
}
```

Other examples include [fileapi](../src/stdlib/system/windows/headers/fileapi.jvav) for files, [winuser](../src/stdlib/system/windows/headers/winuser.jvav) for windows and [wingdi](../src/stdlib/system/windows/headers/wingdi.jvav) for GDI. One header can reference several DLLs. The compiler selects the imports. Shared types such as `DWORD`, `POINT` and `FILETIME` live in `std.system.windows`.

The generated modules cover a common x64 and ARM64 subset. Opaque pointers can appear as `void*`. Check the documented native buffer layout before passing storage. The [generator guide](../tools/windows_sysroot/README.md) describes the format, regeneration and exclusions.

## Modules and contracts

The original DLL namespaces remain available. If both styles expose the same name, qualify the call, for example `winuser.MessageBoxW`. Import `std.system.windows` as well when naming a shared type. The linked sources list every signature.

| Namespace | Contents |
| --- | --- |
| [`std.system.windows`](../src/stdlib/system/windows/types.jvav) | Integer aliases, handles, callbacks and records |
| [`std.system.windows.kernel32`](../src/stdlib/system/windows/kernel32.jvav) | Files, console handles, mappings, memory, UTF conversion, modules, clocks, processes, threads and events |
| [`std.system.windows.user32`](../src/stdlib/system/windows/user32.jvav) | Dialogs, window rectangles, cursor position and screen metrics |
| [`std.system.windows.ntdll`](../src/stdlib/system/windows/ntdll.jvav) | `RtlInitUnicodeString`, `RtlGetVersion` and `RtlNtStatusToDosError` |

The bindings follow [fast_io's direct Win32 declarations](https://github.com/cppfastio/fast_io/blob/4775a7dc41be07046e773eb042389096ce6664d2/include/fast_io_hosted/platforms/win32/apis.h). They use the system ABI and explicit widths. The caller is responsible for storage, handle ownership and errors.

- [Windows types](https://learn.microsoft.com/en-us/windows/win32/winprog/windows-data-types) keep `BOOL`, `DWORD` and `LONG` at 32 bits. Test a `BOOL` against zero. Handles use `uintptr`. `LARGE_INTEGER` exposes the signed 64-bit value directly.
- [CreateFileW](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew) fails with `INVALID_HANDLE_VALUE`. Close each successful file handle once with `CloseHandle`. A standard handle from `GetStdHandle` remains owned by the system. A mapped view has its own lifetime and requires `UnmapViewOfFile`.
- Read `GetLastError()` immediately when the failed API documents a last error. For an NT result, test the signed `NTSTATUS` and use [RtlNtStatusToDosError](https://learn.microsoft.com/en-us/windows/win32/api/winternl/nf-winternl-rtlntstatustodoserror) when a Win32 code is needed.
- Keep pointers valid through the last use, including asynchronous completion. `UNICODE_STRING.Length` excludes the terminator and counts **bytes**. `GetEnvironmentVariableW` takes capacity in UTF-16 **code units**.

### Layout on both targets

All sizes, alignments and offsets below are in bytes.

| Record | Size | Alignment | Selected offsets |
| --- | ---: | ---: | --- |
| [`FILETIME`](https://learn.microsoft.com/en-us/windows/win32/api/minwinbase/ns-minwinbase-filetime) | 8 | 4 | `dwHighDateTime` 4 |
| `POINT` | 8 | 4 | `y` 4 |
| `RECT` | 16 | 4 | `top` 4, `right` 8, `bottom` 12 |
| `UNICODE_STRING` | 16 | 8 | `MaximumLength` 2, `Buffer` 8 |
| [`RTL_OSVERSIONINFOW`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ns-wdm-_osversioninfow) | 276 | 4 | `dwBuildNumber` 12, `szCSDVersion` 20 |

Use a one-element zero-initialized array for the version record with its inline 128-unit buffer. Set the size before [RtlGetVersion](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-rtlgetversion).

```jvav
import std.system.windows
import std.system.windows.ntdll

fun main(): int {
    var version: RTL_OSVERSIONINFOW[1] = {}
    version[0].dwOSVersionInfoSize = sizeof(RTL_OSVERSIONINFOW) as uint32
    unsafe {
        if (RtlGetVersion(&version[0]) != STATUS_SUCCESS) return 1
    }
    return 0
}
```

## Portable code and linking

Guard both the import and the call with [conditional compilation](lexer.md#conditional-compilation). Only the selected branch contributes dependencies.

```jvav
#if target.windows
import std.system.windows.kernel32
#endif

fun main(): int {
#if target.windows
    return (GetTickCount64() % 100) as int
#else
    return 0
#endif
}
```

For a [direct executable](llvm.md#windows-executables), Mamba uses an index built from the bundled `extern "system" import` blocks. LLD pulls in only referenced symbols. The clock example needs only `GetTickCount64` and the startup call to `ExitProcess`. You can inspect a PE file with `llvm-readobj --coff-imports hello-x64.exe`.

This is a partial Windows API surface. Declaring another function in application code does not add it to the bundled import libraries. Supply a matching import library for additional exports. For APIs that may be missing on the destination, use [optional dynamic imports](llvm.md#dynamic-native-imports). Object-only output (`-c`), C headers and mixed C++ builds retain their own toolchain requirements.
