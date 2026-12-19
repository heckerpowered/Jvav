# Jvav for VS Code

Edit `.jvav` files with syntax highlighting, diagnostics, completion and navigation powered by the [Mamba compiler](https://github.com/heckerpowered/Jvav). The extension includes the Jvav language server. You can use the editor features without installing the compiler separately.

## Install

1. Download `jvav-vscode-<platform>.vsix` from [GitHub Releases](https://github.com/heckerpowered/Jvav/releases). Choose `linux-x64` for Linux x64, `macos-arm64` for Apple Silicon or `windows-x64` for Windows x64.
2. In VS Code 1.85 or later, open the **Extensions** view, select **… → Install from VSIX…** and choose the downloaded file.
3. Open a `.jvav` file or select **Jvav** as the language mode for an untitled document. To associate another file extension with Jvav, map its filename pattern to `jvav` in `files.associations`.

## Explore a file

Save this example as `sum.jvav`. Hover over the call to `sum` to see its signature, then press F12 to jump to its definition.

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

- **Find All References** (Shift+F12) shows where a symbol is used. **Go to Symbol in Editor** lists top-level functions and variables.
- **Trigger Suggest** offers keywords, types and names visible at the cursor.
- TextMate provides syntax highlighting. Semantic highlighting distinguishes functions, parameters, variables and read-only bindings. Your theme controls the colors.
- Mamba reports diagnostics as you edit. The server supports English and Simplified Chinese and uses the client locale when available. See [diagnostic language packs](https://github.com/heckerpowered/Jvav/blob/main/docs/diagnostics.md#default-language) for locale selection and custom translations.

## How workspace files interact

The extension treats the `.jvav` files it discovers in one VS Code workspace and all open Jvav documents in that window as a single compilation. Functions are visible across files. Top-level variables are local to their file. If two independent projects define functions with the same name, open them in separate windows to avoid duplicate declarations.

Unsaved edits take precedence over the saved file. Closing a document restores its saved version for analysis. The server publishes diagnostics only for open documents.

The server lexes and parses only files whose contents change. When a function name, signature or symbol ID changes, Mamba reuses existing syntax trees to bind affected files again, including callers that previously could not resolve the function. Adding or removing files can also change file IDs and require rebinding. Purity analysis reuses per-file results and propagates effects through calls across the workspace.

## Build the extension

Start at the [repository root](https://github.com/heckerpowered/Jvav). Install the [compiler build prerequisites](https://github.com/heckerpowered/Jvav/blob/main/CONTRIBUTING.md#build-from-source), Node.js 22 or later and pnpm. LLVM is optional. The repository's CI uses Node.js 24 and pnpm 10.

```sh
cmake -S . -B build/vsix -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/vsix --target lsp
cd src/vscode
pnpm install --frozen-lockfile --ignore-scripts
pnpm run package
```

The packaging script copies `lsp` (`lsp.exe` on Windows) from `build/vsix` and writes a platform-specific VSIX to `src/vscode`. To use another build directory, pass the path to the server executable as the first argument to `pnpm run package`. Relative paths start in `src/vscode`.

## Use the language server with another editor

Launch `lsp` over standard input and output. The server implements the Language Server Protocol with full-document synchronization and UTF-16 position offsets. Standard open, change and close notifications are sufficient for open documents.

For cross-file analysis of unopened files, the VS Code extension also sends the custom notification `jvav/workspaceFiles`. Its parameters have the following shape.

```ts
{
    reset: boolean,
    files: { uri: string, text?: string }[]
}
```

Set `reset` to `true` to replace the entire set of saved files or `false` to update only the listed entries. Omit `text` to remove a saved file. An empty string represents a file with no contents. These updates leave unsaved editor buffers intact.
