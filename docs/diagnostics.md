# Mamba 诊断语言包

命令行和 LSP 共享词法、语法、绑定、控制流和纯度诊断。Mamba 自己生成的驱动和后端错误也使用语言包。系统和 LLVM 返回的原始错误保留原文。

## 选择语言

```sh
build/project --locale zh-CN main.jvav
build/project --locale en main.jvav
build/project --language-pack translations/ja.mlang main.jvav
```

命令行从左到右处理选项。语言选项影响后续选项错误和整次编译。`--locale auto` 恢复环境选择。诊断通过 fast_io 写到标准错误。LLVM 负责输出 IR 和目标文件，包括 `-o -` 的标准输出。

## 命令行显示

源码诊断依次显示位置和消息、源码行、标记范围。行号和字节列号从 1 开始。制表符按四列制表位展开。跨行范围只标出首行，缺失的语法用单个 `^` 标记。

```text
bad.jvav:1:9: 错误: 未声明的标识符 'missing'
  1 | let x = missing
    |         ^~~~~~~
```

在支持颜色的终端中，错误为红色，警告为黄色，标记为绿色。重定向标准错误或设置非空的 `NO_COLOR` 时使用纯文本。

## 默认语言

| 调用方 | 语言选择 |
| --- | --- |
| 命令行默认值 | 使用 `LC_ALL`、`LC_MESSAGES`、`LANG` 中第一个非空值。未设置时使用简体中文。 |
| LSP | 优先加载进程环境变量 `MAMBA_LANGUAGE_PACK` 指定的文件。加载失败时写入日志，继续使用客户端 `initialize.params.locale` 指定的内置语言或环境默认值。 |
| C++ API | `analyze_sources(sources, options, language)` 和 `parse_sources(sources, options, language)` 接受只读的 `mamba::language_pack`。省略语言参数时保留简体中文。 |

内置语言按主语言标签匹配，支持 `zh` 和 `en`，例如 `zh_CN.UTF-8` 和 `en-US`。`C`、`POSIX` 和不支持的环境语言使用英文。命令行显式指定未知标签或无效文件时报告错误。

## 制作语言包

复制 [en.json](../src/mamba/locales/en.json)，保留键名，翻译每个值并保存为 UTF-8。每个参数使用一次，序号从 1 开始。译文可以改变顺序。例如同一条类型诊断在英文中先给出预期类型，在中文中先给出出错的位置。

| 语言 | `type_mismatch` |
| --- | --- |
| en | `expected $2 for $1, got $3` |
| zh-CN | `$1需要 $2，实际为 $3` |

从仓库根目录运行语言包编译器即可生成独立文件，无需重编 Mamba。以下示例假定译文保存在 `translations/ja.json`。

```sh
python3 src/mamba/tools/compile_languages.py --output translations translations/ja.json
```

常规 CMake 构建通过 Python 3 生成两份内置包并嵌入编译器。可分发的副本位于构建目录的 `src/mamba/languages/`。更新消息键或参数数量后需要重新生成配套语言包。

## 二进制格式

文件头包含四字节签名 `MLPK`、单字节版本号 1 和 16 字节的消息表指纹。按键名排序后，每个键及其参数数量组成一行 `name:arity\n`。取这些行的 SHA-256 摘要前 16 字节作为指纹，用于识别不兼容的消息表。

消息依键名排序。一条有 N 个参数的消息包含 N + 1 个片段。每段依次存放两个字节的小端文本长度、一个字节的参数序号和对应长度的 UTF-8 文本。序号 0 标识末段，其余序号指定紧接在文本后的参数。空文本允许参数出现在消息开头或相邻位置。

加载器检查指纹、记录边界、参数序号和文件结尾。生成的 C++ 消息标识包含首段下标及参数数量。输出时直接按下标读取片段，依序追加文本和实参。源文件中的名称和运算符只作为数据插入。
