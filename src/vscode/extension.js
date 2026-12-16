const vscode = require('vscode');
const { LanguageClient, State } = require('vscode-languageclient/node');

let client;

async function activate(context) {
    const executable = process.platform === 'win32' ? 'jvav-lsp.exe' : 'jvav-lsp';
    client = new LanguageClient('jvav', 'Jvav', {
        command: context.asAbsolutePath('dist/' + executable)
    }, {
        documentSelector: [{ language: 'jvav', scheme: 'file' }, { language: 'jvav', scheme: 'untitled' }]
    });

    // Read saved files through VS Code. The server layers didOpen/didChange
    // over these snapshots and restores the disk version on didClose.
    const pattern = '**/*.jvav';
    const watcher = vscode.workspace.createFileSystemWatcher(pattern);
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
            const paths = uri ? [uri] : await vscode.workspace.findFiles(pattern);
            const files = [];
            for (const path of paths) {
                if (path.scheme === 'file') files.push(await readFile(path));
            }
            if (client.isRunning()) {
                await client.sendNotification('jvav/workspaceFiles', { reset: !uri, files });
            }
        }).catch(error => client.error('索引 Jvav 工作区失败', error));
    }

    context.subscriptions.push(
        watcher,
        watcher.onDidCreate(update),
        watcher.onDidChange(update),
        watcher.onDidDelete(update),
        vscode.workspace.onDidChangeWorkspaceFolders(() => update()),
        client.onDidChangeState(({ newState }) => {
            if (newState === State.Running) update();
        })
    );
    await client.start();
}

function deactivate() {
    return client?.stop();
}

module.exports = { activate, deactivate };
