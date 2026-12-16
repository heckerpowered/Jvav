# JVM 和 .NET 后端

Mamba 可将一组源文件编译为一个 JVM 类或一个包含 MSIL（CIL）的 .NET 程序集。两个后端都直接写出二进制文件。构建和使用编译器时无需 JDK、.NET SDK 或 LLVM。

## 生成类库

将下面的函数保存在 `MathLib.jvav` 中。

```jvav
fun twice(x: int): int {
    return x * 2
}
```

```sh
build/project --emit-jvm MathLib.jvav -o MathLib.class
build/project --emit-msil MathLib.jvav -o MathLib.dll
```

Java 将 `MathLib.class` 放在类路径根目录，C# 项目引用 `MathLib.dll`。两边都可以直接调用 `MathLib.twice(21)`，结果为 42。完整调用示例见 [Java](../src/mamba/tests/managed/Check.java) 和 [C#](../src/mamba/tests/managed/Program.cs)。

输出文件去掉扩展名后得到公开类型名和 .NET 程序集名。省略 `-o` 时使用第一个源文件的文件名，替换扩展名后输出到当前目录。`-o -` 使用第一个源文件的主文件名，向标准输出写入二进制数据。诊断写到标准错误。

- JVM 生成未命名包中的类。Java 源码调用方也应位于未命名包。C# 使用全局命名空间。请选用宿主语言可直接引用的类型名和函数名。
- 所有函数定义都导出为同名的公开静态方法。生成的类库没有可执行入口，名为 `main` 的函数也按普通方法处理。
- 顶层变量保存在文件各自的私有静态字段中。首次触发类型初始化时，先将字符串字段设为空串，再按命令行输入顺序执行各文件的顶层语句。
- 托管后端遇到需要生成调用的本机 `extern` 函数时会报告错误。目前不提供从 Jvav 绑定任意 Java 或 .NET 方法的语法。

| Jvav | JVM | .NET |
| --- | --- | --- |
| `int` | `int` | `System.Int32` |
| `bool` | `boolean` | `System.Boolean` |
| `double` | `double` | `System.Double` |
| `string` | `java.lang.String` | `System.String` |
| `void` | `void` | `System.Void` |

字符串常量必须是有效 UTF-8。保留内嵌零字符，无 Unicode 规范化。宿主应传入非空引用的有效 Unicode 字符串。字符串拼接和相等比较调用宿主标准库。整数除零和最小负数除以负一沿用宿主指令行为，后一个情形在两个宿主上可能不同。

## 生成过程

C++ 调用方链接 `mamba_managed` 并包含 [code_generation/managed.h](../src/mamba/include/code_generation/managed.h)。`emit_managed` 返回完整二进制内容，可能包含零字节。命令行先写同目录临时文件，关闭成功后再替换目标文件。

[公共生成阶段](../src/mamba/src/code_generation/managed/lowering.cpp)从绑定结果和可达基本块产生带类型的栈指令。局部变量和参数先用逻辑下标表示。每条分支引用方法内的标签。文件初始化器与用户函数共用这一过程。

- [JVM](../src/mamba/src/code_generation/managed/jvm.cpp) 分配局部变量槽，生成常量池、方法描述符和 Code 属性。采用 class 文件版本 49.0，由 JVM 推导栈类型。单个方法的字节码最多 65535 字节，静态方法的参数最多占 255 个槽，`double` 占两个槽。参见 [JVMS 第 4 章](https://docs.oracle.com/javase/specs/jvms/se21/html/jvms-4.html)。
- [.NET](../src/mamba/src/code_generation/managed/assembly.cpp) 将 [CIL 方法体](../src/mamba/src/code_generation/managed/cil.cpp)、CLI 元数据和各个堆写入 IL-only 的 PE32 DLL。使用两字节表索引，当前最多支持 65534 个方法和 65534 个字段。参见 [ECMA-335 第二、三部分](https://ecma-international.org/publications-and-standards/standards/ecma-335/) 和 [PE 格式](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format)。

## 使用宿主工具链验证

在仓库根目录运行以下命令。环境需要 Python 3、JDK 和 .NET 8 SDK。

```sh
python3 src/mamba/tests/managed/verify.py build/project
```

脚本在临时目录内生成两个产物。Java 使用 `javac` 编译调用方，再开启 `-Xverify:all` 运行。C# 编译器直接引用 DLL，调用方请求 CLR 编译生成的静态方法。两边分别检查跨文件初始化、递归、短路求值、浮点比较、字符串、长跳转和标准库十进制转换。

若已安装 ILVerify，可同时检查程序集里的每个方法。将两个路径替换为本机工具和 .NET 运行时目录。

```sh
python3 src/mamba/tests/managed/verify.py build/project \
  --ilverify /path/to/ilverify \
  --references /path/to/shared/Microsoft.NETCore.App/8.0.3
```
