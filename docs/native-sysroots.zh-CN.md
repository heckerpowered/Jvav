# 内置系统接口与交叉编译

[English](native-sysroots.md) · [Windows API](windows-sysroot.zh-CN.md) · [重新生成声明](../tools/native_sysroot/README.md)

KDJ 内置生成的 Jvav 模块和链接所需的符号表。纯 Jvav 程序只用这些接口时，无需额外安装目标 SDK 就能交叉编译。运行时由目标系统提供实际实现。需要其他库、C/C++ 头文件或自定义启动代码时，可先用 `-c` 生成目标文件，再交给对应平台的工具链。

| 平台 | x86-64 | ARM64 | 产物 |
| --- | --- | --- | --- |
| Windows | `x86_64_windows` | `aarch64_windows` | PE .exe |
| Linux | `x86_64_linux` | `aarch64_linux` | ELF |
| macOS | `x86_64_darwin` | `aarch64_darwin` | Mach-O |
| Android | `x86_64_android` | `aarch64_android` | ELF .so |
| iOS / iPadOS | — | `aarch64_ios` | Mach-O .dylib |
| UEFI | `x86_64_uefi` | `aarch64_uefi` | PE32+ .efi |

在 `mamba --target`、`lakers build --target` 和 VS Code 的 `jvav.server.target` 中选择相同目标。构建脚本可读取 `context.android`、`context.ios`、`context.uefi`。应用代码可用[条件编译](lexer.md)选择导入。Android 和 iOS 分别有独立标志，与 Linux、macOS 一样都满足 `target.posix`。

## 共用头文件

按头文件路径导入，去掉 .h 并将斜杠换成点。例如 `sys/mman.h` 对应 `std.system.posix.sys.mman`。共用结构体放在 `std.system.posix.types`。具体字段、常量值和函数签名取决于目标。部分指针用 `void*` 表示，调用时仍须按原头文件准备正确的结构体，遵守缓冲区、生命周期和错误处理约定。生成器只覆盖选定的 C 接口，会跳过无法表达的签名。

把下面的代码保存为 `clock.jvav`。函数返回单调时钟的整秒数，失败时返回 −1。桌面示例把结果截断后作为退出码，移动端则导出 `now_seconds`。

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

## 桌面系统

Linux 提供 [epoll](../src/stdlib/system/linux/headers/sys/epoll.jvav)、eventfd、timerfd、inotify 等接口。下面的程序创建描述符并负责关闭它。使用动态导入的系统函数时，目标机器需要兼容的 glibc。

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

macOS 提供 Mach 时钟、主机服务和 kqueue。示例读取原始时钟计数，计数单位取决于机器。

```jvav
import std.system.darwin.mach.mach_time
fun main(): int = mach_absolute_time() as int
```

```sh
mamba --target aarch64_darwin darwin.jvav -o ticks
```

## 移动端原生库

Android 以 API 28 为目标，提供[日志](../src/stdlib/system/android/headers/android/log.jvav)、资源、设备配置、原生窗口、事件循环和传感器接口。这里的 `android_log_print` 对应 liblog 的 `__android_log_print`。将库放进应用对应的 ABI 目录，通过原生入口或 JNI 桥接调用导出函数。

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

iOS 与 iPadOS 共用 ARM64 真机目标，最低系统版本标记为 15.0，动态库使用 `@rpath` 安装名。应用工程负责嵌入和签名。也可以加 `-c` 生成目标文件，直接交给 Xcode 工程链接。

```jvav
import std.system.ios.mach.mach_time
fun current_ticks(): uint64 = mach_absolute_time()
```

```sh
mamba --target aarch64_ios ios.jvav -o libsample.dylib
```

两个移动目标通过 libc 提供标准流和内存页分配。文件和套接字操作可直接调用 POSIX 接口。桌面版文件、TCP 和命令行参数适配层暂未接入移动端。以上命令不生成 APK、签名应用包或模拟器版本。

## UEFI 应用

[固件入口](https://uefi.org/specs/UEFI/2.10/04_EFI_System_Table.html)接收映像句柄和借用的系统表指针。下面的程序通过控制台协议输出以零结尾的 UTF-16 字符串，将调用状态返回给固件。生成的映像没有操作系统导入项。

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

[系统表](../src/stdlib/system/uefi/headers/UefiSpec.jvav)、输入输出和图形协议共用 `std.system.uefi`。部分回调仅保留指针槽以保证偏移正确，无法直接调用。引导服务和控制台协议只能在 `ExitBootServices` 成功之前使用。需要返回固件的应用应保持引导服务有效。内核接管机器还需要处理内存映射、启动环境和中断。裸机堆和标准流的配置见[独立运行程序](llvm.md#freestanding-programs)。
