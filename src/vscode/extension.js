const fs = require('node:fs');
const path = require('node:path');
const vscode = require('vscode');
const { LanguageClient, State } = require('vscode-languageclient/node');
const { registerDebugging } = require('./debug');

let shutdown;

// Watch the path across linker renames, even outside the workspace or in an
// excluded build directory. Ignore reads and keep the running server on deletion.
function watchExecutable(command, restart) {
    let timer;
    function changed(current, previous) {
        if (current.ino === previous.ino && current.mtimeMs === previous.mtimeMs &&
            current.ctimeMs === previous.ctimeMs && current.size === previous.size) return;
        clearTimeout(timer);
        if (current.isFile() && current.size) timer = setTimeout(restart, 600);
    }
    fs.watchFile(command, { interval: 400, persistent: false }, changed);
    return new vscode.Disposable(() => {
        clearTimeout(timer);
        fs.unwatchFile(command, changed);
    });
}

function registerTemplates(context, getClient) {
    const snapshots = new Map();
    let sequence = 0;

    function position(point) {
        return new vscode.Position(point.line, point.character);
    }

    function location(item) {
        return new vscode.Location(vscode.Uri.parse(item.uri),
            new vscode.Range(position(item.range.start), position(item.range.end)));
    }

    function register(command, run) {
        return vscode.commands.registerCommand(command, async input => {
            const client = getClient();
            if (!client?.isRunning()) return vscode.window.showInformationMessage('Jvav 语言服务尚未就绪。');
            let params = input;
            if (!input?.textDocument) {
                const editor = vscode.window.activeTextEditor;
                if (!editor || editor.document.languageId !== 'jvav') return;
                const { line, character } = editor.selection.active;
                params = { textDocument: { uri: editor.document.uri.toString() }, position: { line, character } };
            }
            try {
                await run(client, params);
            } catch (error) {
                void vscode.window.showErrorMessage('Jvav 模板操作失败。\n' + error.message);
            }
        });
    }

    async function select(client, params, preview) {
        const result = await client.sendRequest('jvav/templateExpansion', params);
        if (!result) return vscode.window.showInformationMessage('请将光标放在模板名称上。');
        const items = result.instances.map((item, instance) => ({ ...item, instance }));
        if (!preview) items.unshift(...result.declarations);
        if (!items.length) return vscode.window.showInformationMessage('工作区中还没有这个模板的实例。');
        const item = items.length === 1 ? items[0] : await vscode.window.showQuickPick(items, {
            placeHolder: preview ? '选择要展开的实例' : '跳转到主模板、专用化或实例化位置',
            matchOnDescription: true
        });
        if (!item || getClient() !== client) return;
        if (!preview) {
            const target = location(item.location);
            return vscode.window.showTextDocument(target.uri, { selection: target.range });
        }
        const source = await client.sendRequest('jvav/templateExpansion', {
            ...params, instance: item.instance, label: item.label
        });
        if (!source) return vscode.window.showInformationMessage('模板实例已变化，请重新选择。');
        const uri = vscode.Uri.from({ scheme: 'jvav-expansion', path: '/' + (++sequence) + '/Expansion.jvav' });
        snapshots.set(uri.toString(), source);
        try {
            await vscode.window.showTextDocument(uri, { viewColumn: vscode.ViewColumn.Beside, preview: true });
        } catch (error) {
            snapshots.delete(uri.toString());
            throw error;
        }
    }

    context.subscriptions.push(
        vscode.workspace.registerTextDocumentContentProvider('jvav-expansion', {
            provideTextDocumentContent: uri => snapshots.get(uri.toString())
        }),
        vscode.workspace.onDidCloseTextDocument(doc => snapshots.delete(doc.uri.toString())),
        register('jvav.previewTemplate', (client, params) => select(client, params, true)),
        register('jvav.showTemplateInstances', (client, params) => select(client, params, false)),
        register('jvav.showTemplateReferences', async (client, params) => {
            const refs = await client.sendRequest('textDocument/references', {
                ...params, context: { includeDeclaration: false }
            });
            await vscode.commands.executeCommand('editor.action.showReferences',
                vscode.Uri.parse(params.textDocument.uri), position(params.position), (refs ?? []).map(location));
        })
    );
}

function registerProofs(context, getClient, readFile) {
    const output = vscode.window.createOutputChannel('Jvav 分析');
    context.subscriptions.push(output);

    async function previousVersion(document) {
        if (document.uri.scheme === 'file' && document.isDirty) {
            const saved = await readFile(document.uri);
            if (saved.text !== undefined) return { text: saved.text, label: '上次保存' };
        }
        const selected = await vscode.window.showOpenDialog({
            canSelectMany: false, openLabel: '选择旧版源码', filters: { Jvav: ['jvav'] }
        });
        if (!selected) return;
        const file = await readFile(selected[0]);
        if (file.text === undefined) throw new Error('无法读取旧版源码。');
        return { text: file.text, label: selected[0].fsPath };
    }

    function register(command, compare) {
        return vscode.commands.registerCommand(command, async () => {
            const editor = vscode.window.activeTextEditor;
            if (!editor || editor.document.languageId !== 'jvav') return;
            const client = getClient();
            if (!client?.isRunning()) return vscode.window.showInformationMessage('Jvav 语言服务尚未就绪。');
            const { document } = editor;
            const version = document.version;
            const { line, character } = editor.selection.active;
            const params = { textDocument: { uri: document.uri.toString(), version }, position: { line, character } };
            const current = () => getClient() === client && !document.isClosed && document.version === version;
            try {
                const baseline = compare ? await previousVersion(document) : undefined;
                if (!current() || (compare && !baseline)) return;
                if (baseline) params.previousText = baseline.text;
                const method = compare ? 'jvav/compareFunction' : 'jvav/analyzeFunction';
                const result = await client.sendRequest(method, params);
                if (!current()) return;
                if (!result) return vscode.window.showInformationMessage('请将光标放在函数定义内。');
                output.clear();
                if (compare) {
                    const status = { equivalent: '等价', different: '不等价', unknown: '未能证明' }[result.status];
                    output.appendLine(result.function + '  ·  ' + status);
                    output.appendLine('旧版  ' + baseline.label);
                    output.appendLine('新版  ' + document.fileName);
                    output.appendLine(result.explanation);
                    if (result.counterexample) {
                        const { inputs, before, after } = result.counterexample;
                        output.appendLine('反例  ' + result.function + '(' +
                            inputs.map(input => input.name + ' = ' + input.value).join(', ') + ')');
                        output.appendLine('旧版  ' + before);
                        output.appendLine('新版  ' + after);
                    }
                } else {
                    output.appendLine(result.signature);
                    for (const fact of result.ensures) output.appendLine('    ensures ' + fact);
                    output.appendLine('');
                    for (const line of [...result.properties, ...result.observations]) output.appendLine(line);
                    if (result.limitation) output.appendLine(result.limitation);
                }
                output.show(true);
            } catch (error) {
                if (current()) void vscode.window.showErrorMessage('Jvav 函数分析失败。\n' + error.message);
            }
        });
    }

    context.subscriptions.push(register('jvav.analyzeFunction', false), register('jvav.compareFunction', true));
}

async function activate(context) {
    const stopDebugging = registerDebugging(context);
    const executable = process.platform === 'win32' ? 'lsp.exe' : 'lsp';
    const bundled = context.asAbsolutePath('dist/' + executable);
    let client;
    registerTemplates(context, () => client);
    registerProofs(context, () => client, readFile);
    let stateListener;
    let executableWatcher;
    let configuration;

    // Read saved files through VS Code. The server layers didOpen/didChange
    // over these snapshots and restores the disk version on didClose.
    const pattern = '**/*.jvav';
    let folders = [];
    let dependencyPatterns = [];
    let watchers = [];
    const decoder = new TextDecoder('utf-8');
    let pending = Promise.resolve();

    async function readFile(uri) {
        try {
            const bytes = await vscode.workspace.fs.readFile(uri);
            return { uri: uri.toString(), text: decoder.decode(bytes) };
        } catch (error) {
            if (error.code !== 'FileNotFound') {
                client.warn('无法读取 ' + uri.toString(), error);
            }
            return { uri: uri.toString() };
        }
    }

    // Serialize reads so an earlier, slower scan cannot undo a newer save.
    function update(uri) {
        pending = pending.then(async () => {
            if (!client?.isRunning()) return;
            const roots = folders;
            const paths = uri ? [uri] : await scanSources();
            const files = [];
            for (const path of paths) {
                if (path.scheme === 'file') files.push(await readFile(path));
            }
            if (client.isRunning()) {
                await client.sendNotification('jvav/workspaceFiles', { reset: !uri, files, folders: uri ? undefined : roots });
            }
        }).catch(error => client?.error('索引 Jvav 工作区失败', error));
    }

    async function scanSources() {
        const sources = new Map();
        for (const glob of [pattern, ...dependencyPatterns]) {
            for (const uri of await vscode.workspace.findFiles(glob)) sources.set(uri.toString(), uri);
        }
        return sources.values();
    }

    function configureDependencies() {
        for (const watcher of watchers) watcher.dispose();
        const directories = new Set();
        folders = [];
        for (const folder of vscode.workspace.workspaceFolders ?? []) {
            if (folder.uri.scheme !== 'file') continue;
            const config = vscode.workspace.getConfiguration('jvav', folder.uri);
            const paths = setting => config.get(setting, [])
                .filter(item => typeof item === 'string' && item)
                .map(item => path.resolve(folder.uri.fsPath, item));
            const dependencies = vscode.workspace.isTrusted ? paths('dependencyPaths') : [];
            for (const directory of dependencies) directories.add(directory);
            const uri = file => vscode.Uri.file(file).toString();
            folders.push({
                uri: folder.uri.toString(),
                projects: paths('projectRoots').map(uri),
                dependencies: dependencies.map(uri)
            });
        }
        dependencyPatterns = [...directories].map(directory => new vscode.RelativePattern(directory, pattern));
        watchers = [pattern, ...dependencyPatterns].map(glob => {
            const watcher = vscode.workspace.createFileSystemWatcher(glob);
            watcher.onDidCreate(update);
            watcher.onDidChange(update);
            watcher.onDidDelete(update);
            return watcher;
        });
        update();
    }

    async function stopServer() {
        stateListener?.dispose();
        const previous = client;
        client = undefined;
        await previous?.dispose();
    }

    async function startServer(command) {
        client = new LanguageClient('jvav', 'Jvav', { command }, {
            documentSelector: [{ language: 'jvav', scheme: 'file' }, { language: 'jvav', scheme: 'untitled' }]
        });
        stateListener = client.onDidChangeState(({ newState }) => {
            if (newState === State.Running) update();
        });
        await client.start();
    }

    // Serialize restarts with workspace snapshots. A previous scan must never
    // publish into a new session after the new server has synchronized its files.
    function scheduleServer(settings, rebuilt = false) {
        pending = pending.then(async () => {
            if (settings !== configuration) return;
            const { command } = settings;
            if (command !== bundled) {
                try {
                    if (!path.isAbsolute(command)) throw new Error('请使用绝对路径');
                    const stat = await fs.promises.stat(command);
                    if (!stat.isFile() || !stat.size) throw new Error('需要非空的可执行文件');
                    await fs.promises.access(command, fs.constants.X_OK);
                } catch (error) {
                    if (settings !== configuration) return;
                    if (rebuilt && error.code === 'ENOENT') return;
                    const action = client?.isRunning() ? '继续使用当前服务' : '改用内置服务';
                    void vscode.window.showWarningMessage(`无法使用 Jvav 服务 ${command}，${action}。\n${error.message}`);
                    if (!client?.isRunning()) await startServer(bundled);
                    return;
                }
            }
            if (settings !== configuration) return;
            await stopServer();
            if (settings !== configuration) return;
            try {
                await startServer(command);
            } catch (error) {
                if (command === bundled) throw error;
                await stopServer();
                if (settings !== configuration) return;
                void vscode.window.showWarningMessage(`Jvav 服务 ${command} 启动失败，改用内置服务。\n${error.message}`);
                await startServer(bundled);
            }
        }).catch(error => {
            void vscode.window.showErrorMessage('无法启动 Jvav 语言服务。\n' + error.message);
        });
        return pending;
    }

    function configureServer() {
        executableWatcher?.dispose();
        const config = vscode.workspace.getConfiguration('jvav.server');
        const custom = vscode.workspace.isTrusted && config.get('path', '');
        const settings = { command: custom || bundled };
        const changed = configuration?.command !== settings.command;
        configuration = settings;
        if (custom && path.isAbsolute(custom) && config.get('autoRestart', false)) {
            executableWatcher = watchExecutable(custom, () => scheduleServer(settings, true));
        }
        if (changed || !client?.isRunning()) return scheduleServer(settings);
    }

    shutdown = async () => {
        configuration = undefined;
        executableWatcher?.dispose();
        await Promise.all([pending, stopDebugging()]);
        await stopServer();
    };
    context.subscriptions.push(
        vscode.workspace.registerTextDocumentContentProvider('jvav-stdlib', {
            provideTextDocumentContent(uri, token) {
                return client.sendRequest('jvav/stdlibSource', { uri: uri.toString() }, token);
            }
        }),
        { dispose: () => watchers.forEach(watcher => watcher.dispose()) },
        vscode.workspace.onDidChangeWorkspaceFolders(configureDependencies),
        vscode.workspace.onDidGrantWorkspaceTrust(() => {
            configureDependencies();
            configureServer();
        }),
        vscode.workspace.onDidChangeConfiguration(event => {
            if (event.affectsConfiguration('jvav.dependencyPaths') || event.affectsConfiguration('jvav.projectRoots')) configureDependencies();
            if (event.affectsConfiguration('jvav.server')) configureServer();
        })
    );
    configureDependencies();
    await configureServer();
}

function deactivate() {
    return shutdown?.();
}

module.exports = { activate, deactivate };
