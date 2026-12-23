# Jvav 的 Windows sysroot

[English](windows-sysroot.md)

纯 Jvav 程序使用下列 API 时，只需 KDJ 就能在支持的宿主系统上生成 Windows x64 或 ARM64 控制台程序，无需另装 Windows SDK 或 MinGW。Mamba 内置 Jvav 声明，并为目标架构生成 COFF 导入库。运行时由目标 Windows 系统提供 DLL。

## 编译一个对话框程序

把下面的代码保存为 `hello.jvav`。[MessageBoxW](https://learn.microsoft.com/zh-cn/windows/win32/api/winuser/nf-winuser-messageboxw) 会等到用户关闭对话框再返回。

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
mamba --target x86_64_windows hello.jvav -o hello-x64.exe
mamba --target aarch64_windows hello.jvav -o hello-arm64.exe
```

在 [Lakers 项目](kdj.md)中，可以用 `lakers build --target x86_64_windows` 或 `lakers build --target aarch64_windows`。在 VS Code 中把 `jvav.server.target` 设为相同的目标，即可获得 Windows API 补全和悬停文档。请在对应架构的 Windows 上运行生成的程序。

`cu"Jvav"` 是以零结尾的 UTF-16 字面量，存储期覆盖整个程序。`RtlInitUnicodeString` 直接借用这段内存。这里可以把 `name.Buffer` 传给对话框，因为原始字面量带终止符。一般的 [UNICODE_STRING](https://learn.microsoft.com/zh-cn/windows/win32/api/ntdef/ns-ntdef-_unicode_string) 未必以零结尾。如果只需要固定标题，直接传入字面量即可，省去 NT 调用。

## 按头文件导入

取声明所在的 [MinGW-w64 头文件](../src/stdlib/system/windows/headers/)名，去掉 `.h` 并转为小写，即为命名空间的最后一段。例如，`GetSystemTime` 声明在 [sysinfoapi.h](../src/stdlib/system/windows/headers/sysinfoapi.jvav)，`SYSTEMTIME` 定义在 [minwinbase.h](../src/stdlib/system/windows/headers/minwinbase.jvav)。以下程序用退出码返回当前 UTC 时间的小时数。

```jvav
import std.system.windows.minwinbase
import std.system.windows.sysinfoapi

fun main(): int {
    var now: SYSTEMTIME[1] = {}
    unsafe { GetSystemTime(&now[0]) }
    return now[0].wHour as int
}
```

还可以从 [fileapi](../src/stdlib/system/windows/headers/fileapi.jvav) 导入文件操作，从 [winuser](../src/stdlib/system/windows/headers/winuser.jvav) 导入窗口操作，从 [wingdi](../src/stdlib/system/windows/headers/wingdi.jvav) 导入 GDI 函数。一个头文件可以包含多个 DLL 的声明，编译器会选择相应的导入库。`DWORD`、`POINT` 和 `FILETIME` 等共享类型保留在 `std.system.windows` 中。

生成的模块覆盖 x64 和 ARM64 共同支持的部分声明。部分不透明指针以 `void*` 表示，传入缓冲区前请核对原生接口要求的内存布局。[生成器说明](../tools/windows_sysroot/README.md)列出了文件格式、再生成命令及限制。

## 模块和使用约定

原来的 DLL 命名空间仍可使用。同时导入两种模块且有重名时，可用 `winuser.MessageBoxW` 指明来源。需要写出共享类型名时，再导入 `std.system.windows`。点击下表中的命名空间可查看完整签名。

| 命名空间 | 主要内容 |
| --- | --- |
| [`std.system.windows`](../src/stdlib/system/windows/types.jvav) | 整数别名、句柄、回调和结构体 |
| [`std.system.windows.kernel32`](../src/stdlib/system/windows/kernel32.jvav) | 文件、控制台句柄、映射、内存、UTF 转换、模块、时钟、进程、线程和事件 |
| [`std.system.windows.user32`](../src/stdlib/system/windows/user32.jvav) | 对话框、窗口矩形、光标位置和屏幕指标 |
| [`std.system.windows.ntdll`](../src/stdlib/system/windows/ntdll.jvav) | `RtlInitUnicodeString`、`RtlGetVersion` 和 `RtlNtStatusToDosError` |

这里参考了 [fast_io 直接声明 Win32 函数的方式](https://github.com/cppfastio/fast_io/blob/4775a7dc41be07046e773eb042389096ce6664d2/include/fast_io_hosted/platforms/win32/apis.h)，使用系统调用约定和明确宽度的类型。调用方负责内存、句柄生命周期和错误处理。

- 按 [Windows 类型约定](https://learn.microsoft.com/zh-cn/windows/win32/winprog/windows-data-types)，`BOOL`、`DWORD` 和 `LONG` 都是 32 位。判断 `BOOL` 时与零比较。句柄用 `uintptr` 表示，`LARGE_INTEGER` 直接对应有符号 64 位整数值。
- [CreateFileW](https://learn.microsoft.com/zh-cn/windows/win32/api/fileapi/nf-fileapi-createfilew) 失败时返回 `INVALID_HANDLE_VALUE`。成功取得的文件句柄需要用 `CloseHandle` 关闭一次。`GetStdHandle` 返回借用的标准句柄。文件映射视图有独立的生命周期，需要用 `UnmapViewOfFile` 解除映射。
- 如果 API 规定失败时设置最近错误码，请在失败后立即调用 `GetLastError()`。NT 接口返回的 `NTSTATUS` 要按有符号数判断。需要 Win32 错误码时可用 [RtlNtStatusToDosError](https://learn.microsoft.com/zh-cn/windows/win32/api/winternl/nf-winternl-rtlntstatustodoserror) 转换。
- 指针指向的存储必须保持有效，直到最后一次使用结束，包括异步操作完成。`UNICODE_STRING.Length` 以**字节**计，不含终止符。`GetEnvironmentVariableW` 的容量以 **UTF-16 码元**计。

### 两种架构的结构体布局

大小、对齐和偏移量的单位均为字节。

| 结构体 | 大小 | 对齐 | 部分字段的偏移量 |
| --- | ---: | ---: | --- |
| [`FILETIME`](https://learn.microsoft.com/zh-cn/windows/win32/api/minwinbase/ns-minwinbase-filetime) | 8 | 4 | `dwHighDateTime` 4 |
| `POINT` | 8 | 4 | `y` 4 |
| `RECT` | 16 | 4 | `top` 4，`right` 8，`bottom` 12 |
| `UNICODE_STRING` | 16 | 8 | `MaximumLength` 2，`Buffer` 8 |
| [`RTL_OSVERSIONINFOW`](https://learn.microsoft.com/zh-cn/windows-hardware/drivers/ddi/wdm/ns-wdm-_osversioninfow) | 276 | 4 | `dwBuildNumber` 12，`szCSDVersion` 20 |

版本结构体内含 128 个码元的数组。使用只有一个元素的数组即可将整个结构体清零。调用 [RtlGetVersion](https://learn.microsoft.com/zh-cn/windows-hardware/drivers/ddi/wdm/nf-wdm-rtlgetversion) 前先填写大小字段。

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

## 跨平台代码和链接

用[条件编译](lexer.md#conditional-compilation)同时包住导入和调用，只有选中的分支才会引入依赖。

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

[直接生成可执行文件](llvm.md#windows-executables)时，Mamba 使用构建工具链时从内置 `extern "system" import` 声明生成的索引，LLD 只链接用到的符号。计时示例只需要 `GetTickCount64` 和启动代码中的 `ExitProcess`。可以用 `llvm-readobj --coff-imports hello-x64.exe` 查看 PE 导入表。

当前仅覆盖部分 Windows API。在应用中自行添加函数声明不会扩充内置导入库。使用其他导出时需要另行提供匹配的导入库。如果目标系统可能缺少某个函数，可使用[可选动态导入](llvm.md#dynamic-native-imports)。单独输出目标文件（`-c`）、导入 C 头文件和混合编译 C++ 仍各有相应的工具链要求。
