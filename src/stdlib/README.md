# Jvav 标准库

当前以 Jvav 源码交付。将需要的文件和应用源码一起传给编译器。每个文件都能单独选用，没有顶层初始化代码，也不要求固定的输入顺序。

```sh
build/project -c main.jvav src/stdlib/ascii.jvav src/stdlib/integer.jvav -o app.o
clang app.o -o app
```

上面的命令适用于提供原生入口且不使用字符串的程序。如果程序需要整数格式化，加入 `decimal.jvav` 并链接现有的字符串运行库。

```sh
build/project -c main.jvav src/stdlib/decimal.jvav -o app.o
clang app.o build/libmamba_runtime.a -o app
```

当前所有函数共享一个全局命名空间。`std_` 是源码命名约定，编译器不保留这个前缀。标准库和应用中的同名函数遵循普通的重复声明诊断。即使应用没有调用文件中的函数，编译器也会为传入的文件生成代码。只需整数运算时可省略字符串相关文件。

## 可用函数

### [ASCII](ascii.jvav)

参数是 `int` 表示的字符编码。分类只覆盖 ASCII，超出 0 到 127 的值判定为假。大小写转换保持其他值不变。

| 函数 | 含义 |
| --- | --- |
| `std_ascii_is_digit`、`std_ascii_is_hex_digit` | 十进制数字、十六进制数字 |
| `std_ascii_is_upper`、`std_ascii_is_lower` | 大写字母、小写字母 |
| `std_ascii_is_alpha`、`std_ascii_is_alnum` | 字母、字母或数字 |
| `std_ascii_is_space` | 空格或编码 9 到 13 的空白字符 |
| `std_ascii_to_upper`、`std_ascii_to_lower` | 转为大写、小写 |
| `std_ascii_hex_value` | 返回 0 到 15，非法字符返回 −1 |

### [整数](integer.jvav)

| 函数 | 含义 |
| --- | --- |
| `std_int_min`、`std_int_max` | 两个整数中的较小值、较大值 |
| `std_int_sign` | 负数返回 −1，零返回 0，正数返回 1 |
| `std_int_saturating_add`、`std_int_saturating_sub` | 加法、减法越界时返回最接近的 32 位有符号整数端点 |

饱和运算先根据右操作数的符号确定安全范围，只有短路条件成立时才计算对应的边界。减法直接检查差值范围，避免对最小负数取反。

### [十进制格式化](decimal.jvav)

`std_decimal_digit_text` 将 0 到 9 转为单个数字的字符串，其他输入返回空串。`std_int_to_string` 返回带可选负号的十进制文本，零写成 `"0"`，正数不加正号，没有前导零。

格式化在非正数范围内逐位取数，因为 `-2147483648` 没有可表示的正数绝对值。整数除法向零截断，所以 `quotient * 10 - remaining` 总能得到 0 到 9 的数字。

## 库和编译器的边界

新增库函数走普通的声明、名称查找、类型检查和调用。算法由库源码表达。比如 `std_int_to_string` 自己决定符号和数字顺序，后端只处理已有的算术、控制流和字符串操作。

目前的 [字符串运行库](../runtime/src/string.c) 管理不透明句柄、字节存储、引用计数、拼接和相等比较。现有 Jvav 源码无法直接访问其中的字节。字符串表示和所有权约定见 [LLVM 后端](../../docs/llvm.md)。

标准库和应用都可以通过 [`extern` 声明](../../docs/llvm.md#external-functions)调用 `getchar`、`putchar` 等外部函数。同一符号只需声明一次。格式化、换行与重试策略可以写在 Jvav 源码中。要把字符串算法也移到库内，还需要有明确生命周期和边界的字节访问能力。
