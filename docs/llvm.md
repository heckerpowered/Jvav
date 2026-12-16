# LLVM 后端

## 命令行

CMake 默认从 `llvm-config --cmakedir` 和包搜索路径查找 LLVM。可以用 `LLVM_DIR` 指定包含 `LLVMConfig.cmake` 的目录。未发现 LLVM 或设置 `MAMBA_ENABLE_LLVM=OFF` 时仍可构建前端和语言服务器，此时请求生成 LLVM IR 或本机目标文件会报错。[JVM 和 .NET 后端](managed.md)可独立使用。

| 命令 | 行为 |
| --- | --- |
| `build/project main.jvav math.jvav` | 执行前端分析并输出诊断 |
| `build/project --emit-llvm main.jvav math.jvav -o app.ll` | 生成一个文本 LLVM IR 模块 |
| `build/project --emit-llvm main.jvav -o -` | 将 IR 写到标准输出，诊断写到标准错误 |
| `build/project -c main.jvav math.jvav -o app.o` | 为本机生成一个可重定位目标文件 |

省略 `-o` 时，在当前目录使用第一个输入文件的文件名，将扩展名换成 `.ll` 或 `.o`。需要传入以连字符开头的文件名时，将它们放在 `--` 后。已有的普通输出文件在生成成功后替换。命令行拒绝覆盖输入文件。

`-c` 到目标文件为止。程序需要自行提供适合宿主平台的入口函数。以 macOS 的默认构建目录为例，使用字符串运行库的程序可用 `clang app.o build/libmamba_runtime.a -o app` 链接。后端不会合成 `main`。

## 外部函数

在文件顶层用 `extern` 声明由其他库实现的函数。例如，下面的 `main.jvav` 调用 C 标准库的 `putchar` 输出字母 A 和换行符。

```jvav
extern "" fun putchar(character: int): int

fun main(): int {
    putchar(65)
    putchar(10)
    return 0
}
```

在 macOS 上可以用以下命令编译并链接。例子只传递整数，无需链接 Jvav 字符串运行库。

```sh
build/project -c main.jvav -o app.o
clang app.o -o app
```

多个函数可以共用一个 ABI。把上面的单行声明替换成下面的声明块，就能同时调用 `getchar` 和 `putchar`。

```jvav
extern "C" {
    fun getchar(): int
    fun putchar(character: int): int
}
```

| 写法 | 调用约定 |
| --- | --- |
| `extern ""`、`extern "C"` | 目标平台的 C ABI |
| `extern "system"` | 32 位 x86 Windows 使用 `stdcall`，其余目标使用 C ABI |

双引号必填。ABI 只记录在声明上，生成 LLVM 声明和调用指令时使用。块内的函数和其他顶层函数共享命名空间，同名函数即使 ABI 不同也会报重复声明。外部函数不能写函数体。

参数和返回值支持 `int`（32 位有符号整数）、`double` 和 `bool`（C 的 `_Bool`）。返回类型可以写 `void` 或省略。当前只支持固定参数，不能传递指针或 Jvav `string`。运行库保留 `jvav_rt_` 前缀。

编译器按源码函数名引用外部符号，检查调用是否符合 Jvav 声明。声明者需要对照外部库确认参数、返回值和调用约定，并在链接时提供实现。

## 从控制流图到模块

调用方链接 `mamba_llvm` 并包含 [llvm.h](../src/mamba/include/code_generation/llvm.h)。[`emit_llvm`](../src/mamba/src/code_generation/llvm/backend.cpp) 读取完整的 `compilation_context`。存在前端错误时停止，警告允许继续。LLVM 模块校验在写出之前执行。

当前后端在前端分析返回后启动。单文件直接生成目标模块。多文件使用 [LLVM 线程池](../src/mamba/src/code_generation/llvm/module.cpp)，每个任务拥有独立的 `LLVMContext` 和模块。工作线程交付 bitcode，合并线程按输入顺序读取并链接，最多保留与线程池并发度相同数量的在途任务。后续文件可以在前面的模块合并时继续生成。最终模块的校验和输出串行执行。

[函数生成](../src/mamba/src/code_generation/llvm/function.cpp)按符号 ID 查找参数、局部变量和文件内全局变量。参数和局部变量在入口分配存储，变量初始化在原控制流位置执行。只生成可达基本块。文件内顶层语句放进独立初始化函数，合并后的模块用一个构造函数按输入顺序调用它们。

[表达式生成](../src/mamba/src/code_generation/llvm/expressions.cpp)沿用绑定时决定的运算符和转换。整数、布尔值和浮点值分别使用 `i32`、`i1` 和 `double`。整数除法沿用旧版的 `sdiv`，当前没有为除零或最小负数除以负一增加运行时检查。控制流条件中的短路已由前端拆分，值表达式里的 `&&` 和 `||` 用分支和 `phi` 合并结果。

## 字符串所有权

[字符串运行库](../src/runtime/src/string.c)用不透明指针表示不可变字节串，空指针表示空串。字节长度单独保存，比较和拼接可以处理内嵌零字节。

- 变量槽持有一个引用。读取时保留一个引用，写入时释放旧值并接管新值。
- Jvav 函数接管字符串实参，返回值向调用方转移一个引用。被丢弃的表达式结果在求值后释放。
- 局部字符串槽在函数退出时清理，全局字符串槽在模块析构时清理。引用计数适用于单线程执行的生成程序，分配失败或长度溢出时运行库调用 `abort`。
- 辅助函数使用 `jvav_rt_` 前缀。以该前缀开头的用户函数在链接名之前加上 `jvav.`，源码查找规则不变。
