const path = require('node:path');
const vscode = require('vscode');
const { LanguageClient, State } = require('vscode-languageclient/node');

let client;

async function activate(context) {
    const executable = process.platform === 'win32' ? 'lsp.exe' : 'lsp';
    client = new LanguageClient('jvav', 'Jvav', {
        command: context.asAbsolutePath('dist/' + executable)
    }, {
        documentSelector: [{ language: 'jvav', scheme: 'file' }, { language: 'jvav', scheme: 'untitled' }]
    });

    // Read saved files through VS Code. The server layers didOpen/didChange
    // over these snapshots and restores the disk version on didClose.
    const pattern = '**/*.jvav';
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
            if (!client.isRunning()) return;
            const paths = uri ? [uri] : await scanSources();
            const files = [];
            for (const path of paths) {
                if (path.scheme === 'file') files.push(await readFile(path));
            }
            if (client.isRunning()) {
                await client.sendNotification('jvav/workspaceFiles', { reset: !uri, files });
            }
        }).catch(error => client.error('索引 Jvav 工作区失败', error));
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
        for (const folder of vscode.workspace.workspaceFolders ?? []) {
            if (folder.uri.scheme !== 'file' || !vscode.workspace.isTrusted) continue;
            const config = vscode.workspace.getConfiguration('jvav', folder.uri);
            for (const directory of config.get('dependencyPaths', [])) {
                if (typeof directory === 'string' && directory) directories.add(path.resolve(folder.uri.fsPath, directory));
            }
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

    context.subscriptions.push(
        { dispose: () => watchers.forEach(watcher => watcher.dispose()) },
        vscode.workspace.onDidChangeWorkspaceFolders(configureDependencies),
        vscode.workspace.onDidGrantWorkspaceTrust(configureDependencies),
        vscode.workspace.onDidChangeConfiguration(event => {
            if (event.affectsConfiguration('jvav.dependencyPaths')) configureDependencies();
        }),
        client.onDidChangeState(({ newState }) => {
            if (newState === State.Running) update();
        })
    );
    configureDependencies();
    await client.start();
}

function deactivate() {
    return client?.stop();
}

module.exports = { activate, deactivate };
