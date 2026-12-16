# Jvav for VS Code

在 VS Code 扩展面板的「…」菜单选择「从 VSIX 安装」，选取与本机平台匹配的安装包。扩展内置语言服务器，打开 `.jvav` 文件或把编辑器语言模式切换为 Jvav 即可启用。使用其他后缀时，可在 `files.associations` 中关联 `jvav`。

```jvav
fun sum(n: int): int {
    var total = 0
    for (var i = 0 : i < n : i += 1) {
        total += i
    }
    return total
}

let answer = sum(10)
```

- TextMate 提供基础上色。语义上色区分函数、参数、变量和只读变量，颜色由当前主题决定。
- Mamba 对编辑中的文本提供中文诊断。将鼠标悬停在名称上可查看类型和函数签名。
- 按 F12 跳转到定义，Shift+F12 查找引用。使用「转到编辑器中的符号」查看顶层函数和变量，使用「触发建议」补全关键字、类型和可见名称。

扩展将同一个 VS Code 窗口的工作区中发现的 `.jvav` 文件和已打开的 Jvav 文档作为一次编译的输入。函数可跨文件引用，顶层变量只在本文件可见。编辑内容优先于磁盘版本。只为打开的文档发布诊断。多个独立项目有同名函数时，建议分别打开窗口。

语言服务器按文件增量分析。编辑时，只有内容变化的文件需要重新进行词法和语法分析。函数名、签名或符号编号变化时，Mamba 从已有语法树重新绑定相关文件，包括原先找不到该函数的调用方。增删文件导致文件编号变化时，相应文件也会重新绑定。纯度检查复用各文件的分析结果，沿整个工作区的调用关系传播。

## 从源码打包

需要 CMake 3.30 以上、支持本项目的 C++ 编译器、Node.js 22 以上和 pnpm。从仓库根目录执行以下命令。

```sh
cmake -S . -B build/vsix -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/vsix --target lsp
cd src/vscode
pnpm install --frozen-lockfile --ignore-scripts
pnpm run package
```

默认从 `build/vsix` 复制语言服务器。其他构建目录可把本机可执行文件路径作为 `pnpm run package` 的第一个参数。VSIX 生成在 `src/vscode` 目录。

## 独立语言服务器

`lsp` 通过标准输入输出使用 LSP，文档同步方式为全文同步，位置单位为 UTF-16。其他客户端可以直接使用打开的文档。VS Code 额外发送 `jvav/workspaceFiles` 通知来同步尚未打开的源码，参数为 `{ reset: boolean, files: { uri: string, text?: string }[] }`。设置 `reset` 会替换磁盘文件列表，省略 `text` 会移除对应的磁盘版本。
