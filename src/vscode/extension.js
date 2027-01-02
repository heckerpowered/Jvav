const lakers = require('./lakers');
const { contains } = require('./build');
const { createHash } = require('node:crypto');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const vscode = require('vscode');
const { LanguageClient, State } = require('vscode-languageclient/node');
const { registerTesting } = require('./testing');
const { registerDebugging } = require('./debug');
const { mixedTarget, indexMixedProject } = require('./cpp');

let shutdown;

function completionMiddleware(getClient) {
    let pending, preview, continuation;

    function expandImports(result) {
        const items = Array.isArray(result) ? result : result?.items;
        if (!items?.length) return result;
        const pattern = items[0].jvavImportEdit;
        if (pattern) delete items[0].jvavImportEdit;
        for (const item of items) {
            const space = item.jvavImport;
            if (space === undefined) continue;
            if (typeof space === 'string') {
                item.sortText ??= '~' + item.label;
                item.labelDetails ??= {};
                item.labelDetails.description = space;
                item.additionalTextEdits = [{ range: pattern.range, newText: pattern.prefix + space + pattern.suffix }];
            } else {
                // Older servers reference a previous item in the same module.
                const origin = items[space];
                item.additionalTextEdits = origin.additionalTextEdits;
                item.labelDetails = origin.labelDetails;
            }
            delete item.jvavImport;
        }
        return result;
    }

    // Retriggers and manual requests use the same wire format as prefetch.
    // Expand before the language client converts items for VS Code.
    function sendRequest(type, params, token, next) {
        const method = typeof type === 'string' ? type : type.method;
        if (method === 'textDocument/hover' && vscode.workspace.getConfiguration('jvav').get('expandExceptions'))
            return next(type, { ...params, jvavExpandExceptions: true }, token);
        if (method !== 'textDocument/completion') return next(type, params, token);
        return next(type, { ...params, jvavSharedImports: 'pattern' }, token)
            .then(result => token?.isCancellationRequested ? null : expandImports(result));
    }

    function discardPreview() {
        if (!preview) return;
        clearTimeout(preview.expiryTimer);
        preview.source.cancel();
        preview.source.dispose();
        preview = undefined;
    }

    // Start while VS Code schedules quick suggestions. An incomplete list
    // can also be retriggered by the very next character at the same cursor.
    function didChange(event, next) {
        discardPreview();
        const previous = continuation;
        continuation = undefined;
        const sent = next(event);
        // Record an append before the old reply can settle. The server
        // still receives the edit before the corresponding completion.
        prefetch(event, previous, sent);
        return sent;
    }

    function prefetch(event, previous, sent) {
        const { document, contentChanges, reason } = event;
        const version = document.version;
        if (reason || contentChanges.length !== 1 || document.languageId !== 'jvav') return;
        const change = contentChanges[0];
        const member = change.text === '.';
        if (change.rangeLength || (!member && !/^\w$/.test(change.text))) return;
        const editor = vscode.window.activeTextEditor;
        if (editor?.document !== document || editor.selections.length !== 1) return;
        const start = change.range.start;
        const line = document.lineAt(start.line).text;
        if (line[start.character] !== change.text || /\w/.test(line.charAt(start.character + 1))) return;
        const before = line.slice(0, start.character);
        if (before.includes('//')) return;
        if (member && !/\b[a-zA-Z_]\w*$/.test(before)) return;
        // A dot starts a distinct list. Only subsequent letters may advance
        // an outstanding member request to the newer cursor.
        const extendsWord = earlier =>
            !member && earlier && earlier.version + 1 === version &&
            earlier.position.isEqual(start) && /[\w.]$/.test(before);

        const retrigger = previous?.uri === document.uri && extendsWord(previous);
        // The first provider call can still be waiting when the next letter
        // arrives. VS Code may not request another list until that call ends.
        const following = pending?.document === document &&
            (!pending.triggerCharacter || pending.triggerCharacter === '_' || pending.triggerCharacter === '.') &&
            extendsWord(pending.latest ?? pending);

        const continuing = retrigger || following;
        if (!member && !continuing) {
            if (/[\w.]$/.test(before) || !/[a-zA-Z]/.test(change.text)) return;
        }

        const config = vscode.workspace.getConfiguration('editor', document);
        if (member) {
            if (config.get('suggestOnTriggerCharacters') === false) return;
        } else {
            const quick = config.get('quickSuggestions');
            if (quick !== true && quick?.other !== true && quick?.other !== 'on') return;
            if (config.get('quickSuggestionsDelay', 0) > 50) return;
        }

        const client = getClient();
        if (!client?.isRunning() || (pending?.document === document && pending.version === version)) return;
        const position = start.translate(0, 1);
        const source = new vscode.CancellationTokenSource();
        const kind = vscode.CompletionTriggerKind;
        const context = member ? { triggerKind: kind.TriggerCharacter, triggerCharacter: '.' }
            : { triggerKind: continuing ? kind.TriggerForIncompleteCompletions : kind.Invoke };
        const params = client.code2ProtocolConverter.asCompletionParams(document, position, context);
        const result = Promise.resolve(sent).then(async () => {
            if (source.token.isCancellationRequested || document.version !== version) return;
            const items = await client.sendRequest('textDocument/completion', params, source.token);
            if (source.token.isCancellationRequested || document.version !== version) return;
            return client.protocol2CodeConverter.asCompletionResult(items, undefined, source.token);
        }).catch(() => undefined);
        // A busy editor can ask for the list several frames late. Retain at
        // most one exact match until the next edit, consumption or timeout.
        preview = { document, version, position, member, source, result, expiryTimer: setTimeout(discardPreview, 500) };
        if (following) pending.latest = { version, position, result };
    }

    // A preview belongs to exactly one document version and cursor. A dot
    // requests members, while an underscore continues an identifier.
    function takePreview(document, version, position, triggerCharacter) {
        if (preview?.document !== document) return;
        const matchesTrigger = preview.member ? triggerCharacter === '.' : !triggerCharacter || triggerCharacter === '_';
        if (!matchesTrigger || preview.version !== version || !preview.position.isEqual(position)) return;

        const ready = preview;
        clearTimeout(ready.expiryTimer);
        preview = undefined;
        return ready;
    }

    // VS Code can cancel and reissue the same request while a project opens.
    async function provideCompletionItem(document, position, context, token, next) {
        if (token.isCancellationRequested) return;
        const version = document.version;
        const { triggerKind, triggerCharacter } = context;
        const sameRequest = pending && pending.document === document &&
            pending.version === version && pending.position.isEqual(position) &&
            pending.triggerKind === triggerKind && pending.triggerCharacter === triggerCharacter;
        if (!sameRequest) {
            const ready = takePreview(document, version, position, triggerCharacter);
            const source = ready?.source ?? new vscode.CancellationTokenSource();
            const request = { document, version, position, triggerKind, triggerCharacter, source, readers: 0 };
            pending = request;
            request.result = Promise.resolve(ready?.result).then(items => {
                if (items || source.token.isCancellationRequested || document.version !== version) return items;
                return next(document, position, context, source.token);
            }).then(async items => {
                // Only follow consecutive appends to this identifier. Never
                // apply an old import edit to a replacement or another line.
                let current = { version, position };
                while (pending === request && request.latest?.version > current.version && !source.token.isCancellationRequested) {
                    current = request.latest;
                    items = await current.result;
                }
                return { items, version: current.version, position: current.position };
            }).finally(() => {
                if (pending === request) pending = undefined;
                clearTimeout(request.cancelTimer);
                source.dispose();
            });
        }
        const request = pending;
        clearTimeout(request.cancelTimer);
        request.readers++;
        const listener = token.onCancellationRequested(() => {
            if (--request.readers) return;
            request.cancelTimer = setTimeout(() => {
                if (pending === request) pending = undefined;
                request.source.cancel();
            }, 0);
        });
        try {
            const result = await request.result;
            if (!token.isCancellationRequested && document.version === result.version) {
                continuation = result.items?.isIncomplete ? { uri: document.uri, version: result.version, position: result.position } : undefined;
                return result.items;
            }
        } finally {
            listener.dispose();
        }
    }
    return { didChange, provideCompletionItem, sendRequest };
}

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

// VS Code delays automatic signature help. Trigger its native widget as soon
// as the cursor reaches the typed delimiter, while the LSP can still preview
// the call from the previous snapshot.
function registerParameterHints(context, getClient) {
    let pending;
    context.subscriptions.push(
        vscode.workspace.onDidChangeTextDocument(({ document, contentChanges, reason }) => {
            if (!contentChanges.length || document.languageId !== 'jvav') return;
            pending = undefined;
            const editor = vscode.window.activeTextEditor;
            if (reason || editor?.document !== document || contentChanges.length !== 1 || editor.selections.length !== 1) return;
            const change = contentChanges[0];
            if (change.rangeLength || !['(', '()', ',', '[', '[]', '<', ':'].includes(change.text)) return;
            pending = { editor, position: change.range.start.translate(0, 1) };
        }),
        vscode.window.onDidChangeTextEditorSelection(({ textEditor, selections, kind }) => {
            if (pending?.editor !== textEditor) return;
            const { position } = pending;
            pending = undefined;
            if (kind !== vscode.TextEditorSelectionChangeKind.Keyboard || selections.length !== 1 ||
                !selections[0].isEmpty || !selections[0].active.isEqual(position) || textEditor !== vscode.window.activeTextEditor) return;
            if (!getClient()?.isRunning() || !vscode.workspace.getConfiguration('editor', textEditor.document).get('parameterHints.enabled')) return;
            void vscode.commands.executeCommand('editor.action.triggerParameterHints');
        })
    );
}

// VS Code schedules full-document requests several hundred milliseconds
// after a change. Ask the existing provider for a delta as soon as the
// language client has forwarded the edit. Coalesce rapid changes per frame.
function registerSemanticRefresh(context, getClient) {
    let timer;
    context.subscriptions.push(vscode.workspace.onDidChangeTextDocument(({ document, contentChanges }) => {
        if (!contentChanges.length || document.languageId !== 'jvav' || document !== vscode.window.activeTextEditor?.document) return;
        clearTimeout(timer);
        timer = setTimeout(() => {
            const client = getClient();
            if (!client?.isRunning() || document.isClosed || document !== vscode.window.activeTextEditor?.document) return;
            const feature = client.getFeature('textDocument/semanticTokens');
            feature?.getProvider(document)?.onDidChangeSemanticTokensEmitter.fire();
        }, 12);
    }), { dispose: () => clearTimeout(timer) });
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

function registerCustomFixes(context, getClient) {
    const zh = vscode.env.language.startsWith('zh');
    const command = 'jvav.previewFix';
    const quick = vscode.CodeActionKind.QuickFix;
    const selector = ['file', 'untitled'].map(scheme => ({ language: 'jvav', scheme }));
    const provider = vscode.languages.registerCodeActionsProvider(selector, {
        provideCodeActions(document, selection, request) {
            if (request.only && !request.only.contains(quick)) return;
            if (!getClient()?.initializeResult?.capabilities?.experimental?.previewFix) return;
            const diagnostics = request.diagnostics.filter(d => d.source === 'Jvav' && d.range.intersection(selection));
            if (!diagnostics.length) return;
            const actions = [];
            function add(title, range, issues) {
                const action = new vscode.CodeAction(title, quick);
                action.diagnostics = issues;
                const args = { uri: document.uri.toString(), version: document.version, range, original: document.getText(range), message: issues[0].message };
                action.command = { command, title, arguments: [args] };
                actions.push(action);
            }
            const focus = diagnostics.find(d => d.range.contains(selection.start)) || diagnostics[0];
            const range = focus.range;
            const line = document.lineAt(range.contains(selection.start) ? selection.start.line : range.start.line).range;
            if (range.isSingleLine && !range.isEqual(line)) {
                const title = range.isEmpty ? (zh ? '在此插入并检查…' : 'Insert here and check…') :
                    (zh ? '自定义替换并检查…' : 'Try a custom replacement…');
                add(title, range, diagnostics.filter(d => d.range.isEqual(range)));
            }
            add(zh ? '修改这一行并检查…' : 'Edit this line and check…', line, diagnostics.filter(d => d.range.intersection(line)));
            return actions;
        }
    }, { providedCodeActionKinds: [quick] });
    const apply = zh ? '应用修改' : 'Apply edit';
    const retry = zh ? '继续修改' : 'Revise';
    const handler = vscode.commands.registerCommand(command, async args => {
        const editor = vscode.window.activeTextEditor;
        const document = editor?.document;
        const client = getClient();
        if (!args || !client?.isRunning() || document?.languageId !== 'jvav' || document.uri.toString() !== args.uri) return;
        const { uri, version, range, original, message } = args;
        const current = () => client === getClient() && !document.isClosed && document.version === version &&
            vscode.window.activeTextEditor === editor && document.getText(range) === original;
        const changed = () => vscode.window.showInformationMessage(zh ? '文件已更改，请重新打开快速修复。' : 'The document changed. Open Quick Fix again.');
        let value = original;
        try {
            while (current()) {
                value = await vscode.window.showInputBox({
                    title: zh ? 'Jvav 自定义修复' : 'Jvav custom fix',
                    prompt: message,
                    value,
                    validateInput: next => next === original ? (zh ? '请输入改动内容。' : 'Enter a change to preview.') : undefined
                });
                if (value === undefined) return;
                if (!current()) return changed();
                const change = { range: client.code2ProtocolConverter.asRange(range), text: value };
                const issues = await client.sendRequest('jvav/previewFix', { textDocument: { uri, version }, change });
                if (!current()) return changed();
                if (!Array.isArray(issues)) throw new Error(zh ? '没有可用的预览。' : 'Preview unavailable.');
                const errors = issues.filter(d => d.severity === 1);
                const warnings = issues.filter(d => d.severity === 2);
                const nearby = issues.filter(d => d.range.start.line <= range.end.line && d.range.end.line >= range.start.line);
                const summary = zh ? '修改后，当前文件有 ' + errors.length + ' 个错误，' + warnings.length + ' 个警告。' :
                    'After this edit the file has ' + errors.length + ' errors and ' + warnings.length + ' warnings.';
                const detail = [JSON.stringify(original) + ' → ' + JSON.stringify(value)];
                for (const issue of (nearby.length ? nearby : errors).slice(0, 3))
                    detail.push((issue.range.start.line + 1) + '  ' + issue.message);
                const options = nearby.some(d => d.severity === 1 || d.message === message) ? [retry, apply] : [apply, retry];
                const choice = await vscode.window.showInformationMessage(summary, { modal: true, detail: detail.join('\n') }, ...options);
                if (choice === retry) continue;
                if (choice !== apply) return;
                if (!current()) return changed();
                if (!await editor.edit(edit => edit.replace(range, value))) return changed();
                return;
            }
            return changed();
        } catch (error) {
            if (!current()) return changed();
            return vscode.window.showErrorMessage((zh ? '无法预览修复。' : 'Could not preview the fix. ') + error.message);
        }
    });
    context.subscriptions.push(provider, handler);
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
    const testing = registerTesting(context);
    const stopDebugging = registerDebugging(context, () => update());
    const inactive = vscode.window.createTextEditorDecorationType({ opacity: '0.5' });
    const regions = new Map();
    function decorate(editor) {
        if (editor.document.languageId !== 'jvav') return;
        const snapshot = regions.get(editor.document.uri.toString());
        const ranges = snapshot?.version === editor.document.version ? snapshot.ranges : [];
        editor.setDecorations(inactive, ranges.map(([start, end]) =>
            new vscode.Range(start, 0, end - 1, editor.document.lineAt(end - 1).text.length)));
    }
    context.subscriptions.push(inactive,
        vscode.window.onDidChangeVisibleTextEditors(editors => editors.forEach(decorate)),
        vscode.workspace.onDidCloseTextDocument(document => regions.delete(document.uri.toString())),
        vscode.commands.registerCommand('jvav.refreshProject', () => {
            sourceSync = {};
            update();
        }),
        vscode.commands.registerCommand('jvav.selectTarget', async () => {
            const config = vscode.workspace.getConfiguration('jvav.server');
            const choices = context.extension.packageJSON.contributes.configuration.properties['jvav.server.target'].enum;
            const choice = await vscode.window.showQuickPick(choices.map(target => ({ label: target || 'No target', target })),
                { title: 'Jvav Analysis Target', placeHolder: config.get('target') || 'No target' });
            if (choice) await config.update('target', choice.target, vscode.workspace.workspaceFolders?.length ?
                vscode.ConfigurationTarget.Workspace : vscode.ConfigurationTarget.Global);
        })
    );
    const executable = process.platform === 'win32' ? 'lsp.exe' : 'lsp';
    const bundled = context.asAbsolutePath('dist/' + executable);
    let client;
    registerParameterHints(context, () => client);
    registerSemanticRefresh(context, () => client);
    registerTemplates(context, () => client);
    registerCustomFixes(context, () => client);
    registerProofs(context, () => client, readFile);
    let stateListener;
    let headerWatchers = [];
    let executableWatcher;
    let configuration;

    // Read saved files through VS Code. The server layers didOpen/didChange
    // over these snapshots and restores the disk version on didClose.
    const pattern = '**/*.jvav';
    // Only the active graph should contribute files from cached revisions.
    const cachedPackage = uri => uri.path.includes('/.lakers/git/');
    let folders = [];
    let dependencyPatterns = [];
    const indexExclusions = new Map();
    let watchers = [];
    let packageWatchers = [];
    let mixed = [];
    const decoder = new TextDecoder('utf-8');
    let pending = Promise.resolve();
    let scanQueued = false;
    let sourceSync = {};

    function rememberEditor(editor) {
        const doc = editor?.document;
        if (doc?.languageId === 'jvav' && doc.uri.scheme === 'file' && vscode.workspace.getWorkspaceFolder(doc.uri))
            void context.workspaceState.update('lastSource', doc.uri.toString());
    }
    context.subscriptions.push(vscode.window.onDidChangeActiveTextEditor(rememberEditor));
    rememberEditor(vscode.window.activeTextEditor);

    function preloadSource(paths) {
        if (!vscode.workspace.isTrusted) return;
        const recent = context.workspaceState.get('lastSource');
        if (recent && paths.has(recent) && !recent.endsWith('/build.jvav')) return recent;
        // Prefer one unambiguous entry point close to the workspace root.
        // A monorepo should never start a compiler session per example.
        let candidate;
        let depth = Infinity;
        for (const [key, uri] of paths) {
            if (!uri.path.endsWith('/main.jvav')) continue;
            const folder = vscode.workspace.getWorkspaceFolder(uri);
            if (!folder) continue;
            const level = path.relative(folder.uri.fsPath, uri.fsPath).split(path.sep).length;
            if (level > depth) continue;
            candidate = level === depth ? undefined : key;
            depth = level;
        }
        return candidate;
    }

    // Preserve discovery order while bounding outstanding reads and child processes.
    async function mapLimited(items, limit, operation) {
        const results = new Array(items.length);
        let next = 0;
        async function worker() {
            while (next < items.length) {
                const index = next++;
                results[index] = await operation(items[index]);
            }
        }
        await Promise.all(Array.from({ length: Math.min(items.length, limit) }, worker));
        return results;
    }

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

    // A file watcher can request a new scan even when only one file changed.
    // Keep one digest per saved file. Folder membership and conditional
    // definitions belong to the full snapshot, so changes to either reset it.
    async function publishSources(files, hashes, folders, definitions, preload) {
        const session = sourceSync;
        const layout = folders && JSON.stringify([folders, [...definitions], preload]);
        const reset = folders !== undefined && session.layout !== layout;
        let changes = files;
        if (!reset && session.hashes) {
            changes = files.filter(file => (!folders || hashes.has(file.uri)) && hashes.get(file.uri) !== session.hashes.get(file.uri));
            if (folders) {
                for (const uri of session.hashes.keys()) {
                    if (!hashes.has(uri)) changes.push({ uri });
                }
            }
            if (!changes.length) return;
        }
        await client.sendNotification('jvav/workspaceFiles', { reset, files: changes, folders: reset ? folders : undefined, preload });
        if (folders) {
            session.layout = layout;
            session.hashes = hashes;
        } else if (session.hashes) {
            for (const file of changes) {
                if (hashes.has(file.uri)) session.hashes.set(file.uri, hashes.get(file.uri));
                else session.hashes.delete(file.uri);
            }
        }
    }

    // Serialize reads so an earlier, slower scan cannot undo a newer save.
    function update(uri) {
        if (!uri && scanQueued) return;
        if (!uri) scanQueued = true;
        pending = pending.then(async () => {
            if (!uri) scanQueued = false;
            if (!client?.isRunning()) return;
            const roots = folders;
            const paths = uri ? new Map() : await scanSources();
            const definitions = new Map();
            if (!uri) {
                for (const root of roots) root.projectFiles = {};
                await indexPackages(roots, paths, definitions);
            }
            if (uri?.fsPath.endsWith('.jvav')) paths.set(uri.toString(), uri);
            for (const { target, compiler } of mixed) {
                if (uri && !target.includes(uri.fsPath)) continue;
                try {
                    for (const file of await indexMixedProject(target, compiler)) {
                        const binding = vscode.Uri.file(file);
                        paths.set(binding.toString(), binding);
                    }
                } catch (error) {
                    client?.warn('更新 C++ 声明失败，保留上次成功的索引。' + (error.stderr || error.message));
                }
            }
            if (uri && !paths.size) return;
            const hashes = new Map();
            const files = await mapLimited([...paths.values()].filter(path => path.scheme === 'file'), 16, async path => {
                const file = await readFile(path);
                if (file.text !== undefined) hashes.set(file.uri, createHash('sha256').update(file.text).digest('base64'));
                if (definitions.has(file.uri)) file.defines = definitions.get(file.uri);
                return file;
            });
            if (client.isRunning()) {
                const preload = uri ? undefined : preloadSource(paths);
                await publishSources(files, hashes, uri ? undefined : roots, definitions, preload);
            }
        }).catch(error => client?.error('索引 Jvav 工作区失败', error));
    }

    function excludedFromIndex(uri) {
        if (!indexExclusions.size) return false;
        const owner = folders.length === 1 ? folders[0].uri : vscode.workspace.getWorkspaceFolder(uri)?.uri.toString();
        const excluded = indexExclusions.get(owner);
        if (!excluded?.some(directory => contains(directory, uri.fsPath))) return false;
        return !dependencyPatterns.some(glob => contains(glob.baseUri.fsPath, uri.fsPath));
    }

    // Prune large output trees in VS Code's search provider, before returning
    // thousands of URIs. An explicit exclude replaces files.exclude, so keep
    // the default search for conditional patterns or multi-root workspaces.
    function discoveryExclude() {
        const roots = vscode.workspace.workspaceFolders;
        if (roots?.length !== 1) return;
        const folder = roots[0].uri;
        const excluded = indexExclusions.get(folder.toString());
        if (!excluded) return;
        const patterns = [];
        for (const directory of excluded) {
            const relative = path.relative(folder.fsPath, directory).split(path.sep).join('/');
            if (!relative || /[*,?{}[\]]/.test(relative)) return;
            patterns.push(relative + '/**');
        }
        const defaults = vscode.workspace.getConfiguration('files', folder).get('exclude', {});
        for (const [glob, enabled] of Object.entries(defaults)) {
            if (!enabled) continue;
            if (enabled !== true || /[{},]/.test(glob)) return;
            patterns.push(glob);
        }
        return patterns.length === 1 ? patterns[0] : '{' + patterns.join(',') + '}';
    }

    async function scanSources() {
        const sources = new Map();
        const exclude = discoveryExclude();
        const matches = await mapLimited([pattern, ...dependencyPatterns], 2, glob => vscode.workspace.findFiles(glob, glob === pattern ? exclude : undefined));
        for (const files of matches) {
            for (const uri of files) {
                if (!cachedPackage(uri) && !excludedFromIndex(uri)) sources.set(uri.toString(), uri);
            }
        }
        return sources;
    }

    function updateSource(uri) {
        // A build script can change the set of files even when no file moved.
        if (cachedPackage(uri) || excludedFromIndex(uri)) return;
        const file = path.basename(uri.fsPath);
        update(file === 'build.jvav' || file === 'jvav.lock' ? undefined : uri);
    }

    async function indexPackages(roots, paths, definitions) {
        for (const watcher of packageWatchers) watcher.dispose();
        packageWatchers = [];
        if (!vscode.workspace.isTrusted) return;
        const watched = new Set();
        const binary = context.asAbsolutePath(process.platform === 'win32' ? 'dist/mamba.exe' : 'dist/mamba');
        const builds = [...paths.values()].filter(uri => uri.scheme === 'file' && path.basename(uri.fsPath) === 'build.jvav');
        testing.updateProjects(builds);
        // Each metadata job can spawn both Lakers and the compiler. Leave
        // cores for the editor and cap the number of simultaneous processes.
        const jobs = Math.min(4, Math.max(1, Math.floor(os.availableParallelism() / 2)));
        const plans = await mapLimited(builds, jobs, async build => {
            const root = path.dirname(build.fsPath);
            const folder = vscode.workspace.getWorkspaceFolder(build);
            const owner = roots.find(item => item.uri === folder?.uri.toString());
            if (!owner) return;
            try {
                const compiler = vscode.workspace.getConfiguration('jvav', build).get('compiler.path');
                const plan = await lakers.metadata(root, binary, compiler, { ...configuration.options, sourcesDiscovered: true });
                return { root, owner, plan };
            } catch (error) {
                client?.warn('无法读取 Lakers 项目 ' + root + '。' + (error.stderr || error.message));
            }
        });
        for (const entry of plans) {
            if (!entry) continue;
            const { root, owner, plan } = entry;
            try {
                for (const item of [plan, ...plan.packages]) {
                    if (!item.defines) continue;
                    for (const file of item.sources) definitions.set(vscode.Uri.file(file).toString(), item.defines);
                }
                // Keep the workspace scan for standalone projects after applying defines.
                if (!plan.packages.length && !plan.missing.length) continue;

                const members = [];
                for (const file of [...plan.sources, ...plan.packages.flatMap(item => item.sources)]) {
                    if (!file.endsWith('.jvav')) continue;
                    const uri = vscode.Uri.file(file);
                    paths.set(uri.toString(), uri);
                    members.push(uri.toString());
                }
                owner.projectFiles[vscode.Uri.file(path.join(root, 'src')).toString()] = members;
                for (const item of [...plan.packages, ...plan.missing]) watched.add(item.root);
                for (const item of plan.missing) {
                    if (item.git) client?.warn('尚未缓存 Git 依赖 ' + item.route + '，请在 ' + root + ' 运行 heli install。');
                    else client?.warn('找不到本地依赖 ' + item.route + '，请检查 ' + item.root);
                }
            } catch (error) {
                client?.warn('无法读取 Lakers 项目 ' + root + '。' + (error.stderr || error.message));
            }
        }
        for (const directory of watched) {
            if (vscode.workspace.getWorkspaceFolder(vscode.Uri.file(directory))) continue;
            const glob = new vscode.RelativePattern(directory, pattern);
            const watcher = vscode.workspace.createFileSystemWatcher(glob);
            watcher.onDidCreate(() => update());
            watcher.onDidDelete(() => update());
            watcher.onDidChange(updateSource);
            packageWatchers.push(watcher);
        }
    }

    function configureDependencies() {
        for (const watcher of watchers) watcher.dispose();
        const directories = new Set();
        indexExclusions.clear();
        folders = [];
        mixed = [];
        for (const folder of vscode.workspace.workspaceFolders ?? []) {
            if (folder.uri.scheme !== 'file') continue;
            const config = vscode.workspace.getConfiguration('jvav', folder.uri);
            const paths = setting => config.get(setting, [])
                .filter(item => typeof item === 'string' && item)
                .map(item => path.resolve(folder.uri.fsPath, item));
            const dependencies = vscode.workspace.isTrusted ? paths('dependencyPaths') : [];
            const excluded = paths('indexExclude').filter(directory => contains(folder.uri.fsPath, directory));
            if (excluded.length) indexExclusions.set(folder.uri.toString(), excluded);
            if (vscode.workspace.isTrusted) {
                try {
                    const target = mixedTarget(folder.uri.fsPath, config.get('cpp.sources'), config.get('cpp.driver'));
                    if (target) {
                        const binary = context.asAbsolutePath(process.platform === 'win32' ? 'dist/mamba.exe' : 'dist/mamba');
                        const compiler = config.get('compiler.path') || (fs.existsSync(binary) ? binary : 'mamba');
                        mixed.push({ target, compiler });
                    }
                } catch (error) {
                    void vscode.window.showErrorMessage(error.message);
                }
            }
            for (const directory of dependencies) directories.add(directory);
            const uri = file => vscode.Uri.file(file).toString();
            folders.push({
                uri: folder.uri.toString(),
                projects: paths('projectRoots').map(uri),
                dependencies: dependencies.map(uri)
            });
        }
        dependencyPatterns = [...directories].map(directory => new vscode.RelativePattern(directory, pattern));
        const patterns = [pattern, '**/jvav.lock', '**/.lakers/git/*', ...dependencyPatterns];
        if (mixed.length) patterns.push('**/*.{cpp,cc,cxx,cppm,ixx,cxxm,ccm,mpp}');
        watchers = patterns.map(glob => {
            const watcher = vscode.workspace.createFileSystemWatcher(glob);
            const membership = uri => {
                if (excludedFromIndex(uri)) return;
                if (cachedPackage(uri)) {
                    // A cold locked install publishes a whole directory without
                    // changing jvav.lock. Ignore temporary checkout activity.
                    if (/\/\.lakers\/git\/[0-9a-f]{64}(?:\/build\.jvav)?$/.test(uri.path)) update();
                    return;
                }
                update(uri.fsPath.endsWith('.jvav') || path.basename(uri.fsPath) === 'jvav.lock' ? undefined : uri);
            };
            watcher.onDidCreate(membership);
            watcher.onDidChange(updateSource);
            watcher.onDidDelete(membership);
            return watcher;
        });
        update();
    }

    async function stopServer() {
        stateListener?.dispose();
        regions.clear();
        vscode.window.visibleTextEditors.forEach(decorate);
        for (const watcher of headerWatchers) watcher.dispose();
        headerWatchers = [];
        const previous = client;
        client = undefined;
        await previous?.dispose();
    }

    async function startServer(command, options) {
        if (options.cHeaders) {
            const pattern = '**/*.{h,hh,hpp,hxx,inc,inl,def,c,C,cc,cpp,cxx}';
            const patterns = [pattern];
            for (const directory of options.cIncludePaths) {
                if (!vscode.workspace.getWorkspaceFolder(vscode.Uri.file(directory)))
                    patterns.push(new vscode.RelativePattern(directory, pattern));
            }
            headerWatchers = patterns.map(glob => vscode.workspace.createFileSystemWatcher(glob));
        }
        client = new LanguageClient('jvav', 'Jvav', { command }, {
            initializationOptions: options,
            middleware: completionMiddleware(() => client),
            synchronize: { fileEvents: headerWatchers },
            documentSelector: [{ language: 'jvav', scheme: 'file' }, { language: 'jvav', scheme: 'untitled' }, { language: 'jvav', scheme: 'jvav-stdlib' }]
        });
        client.onNotification('jvav/testCases', testing.updateDocument);
        client.onNotification('jvav/inactiveRegions', snapshot => {
            regions.set(snapshot.uri, snapshot);
            for (const editor of vscode.window.visibleTextEditors)
                if (editor.document.uri.toString() === snapshot.uri) decorate(editor);
        });
        stateListener = client.onDidChangeState(({ newState }) => {
            sourceSync = {};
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
                    if (!client?.isRunning()) await startServer(bundled, settings.options);
                    return;
                }
            }
            if (settings !== configuration) return;
            await stopServer();
            if (settings !== configuration) return;
            try {
                await startServer(command, settings.options);
            } catch (error) {
                if (command === bundled) throw error;
                await stopServer();
                if (settings !== configuration) return;
                void vscode.window.showWarningMessage(`Jvav 服务 ${command} 启动失败，改用内置服务。\n${error.message}`);
                await startServer(bundled, settings.options);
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
        const cHeaders = vscode.workspace.isTrusted;
        const paths = new Set();
        if (cHeaders) {
            for (const item of config.get('cIncludePaths', [])) {
                if (typeof item !== 'string' || !item) continue;
                if (path.isAbsolute(item)) paths.add(item);
                else for (const folder of vscode.workspace.workspaceFolders ?? []) {
                    if (folder.uri.scheme === 'file') paths.add(path.resolve(folder.uri.fsPath, item));
                }
            }
        }
        const settings = { command: custom || bundled, options: {
            cHeaders, cIncludePaths: [...paths], inactiveRegions: true, testDiscovery: true,
            target: config.get('target', ''), release: config.get('release', false), defines: config.get('defines', {})
        } };
        const changed = JSON.stringify(configuration) !== JSON.stringify(settings);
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
        { dispose: () => [...watchers, ...packageWatchers].forEach(watcher => watcher.dispose()) },
        vscode.workspace.onDidChangeWorkspaceFolders(() => {
            configureDependencies();
            configureServer();
        }),
        vscode.workspace.onDidSaveTextDocument(document => {
            const uri = document.uri;
            if (!client?.isRunning() || !configuration?.options.cHeaders || uri.scheme !== 'file' ||
                document.languageId === 'jvav') return;
            // File watchers cover conventional header names. C++ also accepts
            // extensionless headers and project-specific include suffixes.
            if (/\.(h|hh|hpp|hxx|inc|inl|def|c|cc|cpp|cxx)$/i.test(uri.fsPath) &&
                (vscode.workspace.getWorkspaceFolder(uri) ||
                 configuration.options.cIncludePaths.some(directory => uri.fsPath.startsWith(directory + path.sep)))) return;
            void client.sendNotification('workspace/didChangeWatchedFiles', { changes: [{ uri: uri.toString(), type: 2 }] });
        }),
        vscode.workspace.onDidGrantWorkspaceTrust(() => {
            configureDependencies();
            configureServer();
        }),
        vscode.workspace.onDidChangeConfiguration(event => {
            if (event.affectsConfiguration('jvav.dependencyPaths') || event.affectsConfiguration('jvav.projectRoots') ||
                event.affectsConfiguration('jvav.indexExclude') ||
                event.affectsConfiguration('jvav.cpp') || event.affectsConfiguration('jvav.compiler.path')) configureDependencies();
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
