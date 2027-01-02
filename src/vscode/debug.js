const lakers = require('./lakers');
const fs = require('node:fs/promises');
const os = require('node:os');
const path = require('node:path');
const vscode = require('vscode');
const { selectTarget, build } = require('./build');
const { mixedTarget } = require('./cpp');
const { launchKey, outputStamp } = require('./launch-cache');

function exceptionBreakpoint(mode) {
    switch (mode) {
        case 'none': return;
        case 'caught': return "breakpoint set -r '^__jvav_debug_catch_' -K false";
        case 'all': return "breakpoint set -r '^__jvav_debug_(throw|check)_' -K false";
        case 'runtime': return "breakpoint set -r '^__jvav_debug_check_' -K false";
        default: return "breakpoint set -r '^__jvav_debug_uncaught_' -K false";
    }
}

async function activeSource() {
    if (!vscode.workspace.isTrusted) throw new Error('请先信任当前工作区，再运行 Jvav 程序。');
    let document = vscode.window.activeTextEditor?.document;
    if (document?.languageId !== 'jvav') throw new Error('请先打开要运行的 Jvav 文件。');
    if (document.isUntitled) {
        if (!await document.save()) return;
        document = vscode.window.activeTextEditor?.document;
    }
    if (document?.uri.scheme !== 'file' || document.languageId !== 'jvav') throw new Error('请先将 Jvav 源码保存为本地文件。');
    return document.uri;
}

async function saveInputs(target, tools) {
    let dependencies;
    if (target.managed) {
        const dirty = vscode.workspace.textDocuments.filter(document => document.isDirty && document.uri.scheme === 'file');
        const scripts = new Set(dirty.filter(document => path.basename(document.fileName) === 'build.jvav'));
        if (!scripts.size && !dirty.some(document => document.languageId === 'jvav')) return;
        let roots = [target.cwd];
        for (;;) {
            for (const document of scripts) {
                if (!roots.includes(path.dirname(document.fileName))) continue;
                if (!await document.save()) throw new Error('无法保存 ' + document.fileName);
                scripts.delete(document);
            }
            const plan = await lakers.metadata(target.cwd, tools.bundled, tools.compiler);
            roots = plan.packages.map(item => path.normalize(item.root));
            if (![...scripts].some(document => roots.includes(path.dirname(document.fileName)))) {
                dependencies = new Set(plan.packages.flatMap(item => item.sources.map(file => path.normalize(file))));
                break;
            }
        }
    }
    for (const document of vscode.workspace.textDocuments) {
        if (!document.isDirty || document.uri.scheme !== 'file' ||
            (document.languageId !== 'jvav' && !(target.mixed && document.languageId === 'cpp'))) continue;
        if ((dependencies?.has(document.uri.fsPath) || await target.includes(document.uri.fsPath)) && !await document.save()) {
            throw new Error('无法保存 ' + document.fileName);
        }
    }
}

function toolPaths(context, settings) {
    const compiler = settings.get('compiler.path');
    const linker = settings.get('linker.path');
    if (compiler && !path.isAbsolute(compiler)) throw new Error('jvav.compiler.path 必须是绝对路径。');
    if (linker && !path.isAbsolute(linker)) throw new Error('jvav.linker.path 必须是绝对路径。');
    const bundled = context.asAbsolutePath(process.platform === 'win32' ? 'dist/mamba.exe' : 'dist/mamba');
    return { compiler, linker, bundled };
}

async function offerCodeLLDB() {
    const action = '查看 CodeLLDB';
    const choice = await vscode.window.showErrorMessage('调试 Jvav 需要 CodeLLDB。按 Ctrl+F5 可直接运行。', action);
    if (choice === action) await vscode.commands.executeCommand('extension.open', 'vadimcn.vscode-lldb');
}

async function runProgram(folder, config) {
    // VS Code starts a new terminal in the home directory in an empty window.
    // Let env set the program's directory without interpreting a shell command.
    let execution;
    if (vscode.workspace.workspaceFolders?.length)
        execution = new vscode.ProcessExecution(config.program, config.args, { cwd: config.cwd });
    else if (process.platform === 'darwin' || process.platform === 'linux')
        execution = new vscode.ProcessExecution('/usr/bin/env', ['-C', config.cwd, config.program, ...config.args], { cwd: os.homedir() });
    else
        execution = new vscode.ProcessExecution(config.program, config.args, { cwd: os.homedir() });
    const task = new vscode.Task({ type: 'jvav', program: config.program }, folder ?? vscode.TaskScope.Workspace, config.name, 'Jvav', execution);
    task.presentationOptions = { reveal: vscode.TaskRevealKind.Always, focus: true, echo: false, showReuseMessage: false };
    await vscode.tasks.executeTask(task);
}

function sourcePath(file) {
    const normalized = path.normalize(file);
    return process.platform === 'win32' ? normalized.toLowerCase() : normalized;
}

// Observe the first frame VS Code requests for a stop. Fetching a new stack
// ourselves can race a resume and leave the adapter with stale frame IDs.
function trackOptimizations(files) {
    let warned = false;
    let stop;
    const requests = new Set();
    return {
        onWillReceiveMessage(message) {
            if (warned || !stop || message.type !== 'request' || message.command !== 'stackTrace') return;
            const args = message.arguments;
            if (!args || args.startFrame > 0 || (stop.threadId != null && stop.threadId !== args.threadId)) return;
            requests.add(message.seq);
        },
        onDidSendMessage(message) {
            if (warned) return;
            if (message.type === 'event') {
                if (message.event === 'stopped') stop = message.body;
                else if (message.event === 'continued' || message.event === 'terminated' || message.event === 'exited') stop = undefined;
                else return;
                requests.clear();
                return;
            }
            if (message.type !== 'response' || message.command !== 'stackTrace' ||
                !requests.delete(message.request_seq) || !message.success) return;
            const frame = message.body?.stackFrames?.[0];
            const file = frame?.source?.path;
            if (!file || !frame.line) return;
            const change = files.get(sourcePath(file))?.[frame.line];
            if (change !== 'inline' && change !== 'optimized') return;
            warned = true;
            const location = path.basename(file) + ' 第 ' + frame.line + ' 行';
            void vscode.window.showWarningMessage(change === 'inline'
                ? `Jvav 已将 ${location} 的函数调用内联。单步执行可能多次停在同一行，或跳过被内联的函数。`
                : `Jvav 已优化 ${location} 的代码。单步执行可能跳过部分语句，某些局部变量可能无法查看。`);
        }
    };
}

function compile(target, directory, tools, debug, output, token, controller) {
    const progress = { location: vscode.ProgressLocation.Notification, title: 'Jvav · ' + target.name, cancellable: true };
    return vscode.window.withProgress(progress, async (_, cancel) => {
        const stop = () => controller.abort();
        const cancelBuild = cancel.onCancellationRequested(stop);
        const cancelDebug = token?.onCancellationRequested(stop);
        try {
            if (token?.isCancellationRequested || cancel.isCancellationRequested) stop();
            const optimizations = new Map();
            const program = await build(target, directory, tools, debug, output, controller.signal, files => {
                for (const [file, lines] of Object.entries(files)) optimizations.set(sourcePath(file), lines);
            });
            return { program, optimizations };
        } finally {
            cancelBuild.dispose();
            cancelDebug?.dispose();
        }
    });
}

function registerDebugging(context, onProjectBuilt) {
    const output = vscode.window.createOutputChannel('Jvav Build');
    // A running session owns its directory even if a later build replaces the cache entry.
    const programs = new Map();
    const cached = new Map();
    let pending;

    async function cleanup(directory) {
        try {
            await fs.rm(directory, { recursive: true, force: true, maxRetries: 3 });
        } catch (error) {
            output.appendLine(error.message);
        }
    }

    async function release(program) {
        const files = programs.get(program);
        if (!files) return;
        programs.delete(program);
        if (cached.get(files.debug) !== files) await cleanup(files.directory);
    }

    async function prepareProgram(target, tools, debug, token, controller) {
        const key = await launchKey(target, tools, debug);
        const previous = cached.get(debug);
        if (previous && !programs.has(previous.program) && key === previous.key &&
            await outputStamp(previous.directory, previous.program) === previous.stamp) {
            output.appendLine('构建输入未变，复用 ' + previous.program);
            return previous;
        }
        if (token?.isCancellationRequested || controller.signal.aborted) return;
        const directory = await fs.mkdtemp(path.join(os.tmpdir(), 'jvav-'));
        try {
            const result = await compile(target, directory, tools, debug, output, token, controller);
            if (target.managed) onProjectBuilt();
            // Don't publish a build whose sources changed while the compiler ran.
            if (!key || key !== await launchKey(target, tools, debug)) return { ...result, directory, debug };
            const stamp = await outputStamp(directory, result.program);
            const files = { ...result, directory, debug, key, stamp };
            if (stamp) {
                cached.set(debug, files);
                if (previous && !programs.has(previous.program)) await cleanup(previous.directory);
            }
            return files;
        } catch (error) {
            await cleanup(directory);
            throw error;
        }
    }

    async function prepare(config, token, controller) {
        const uri = await activeSource();
        if (!uri) return;
        if (!config.noDebug && !vscode.extensions.getExtension('vadimcn.vscode-lldb')) {
            void offerCodeLLDB();
            return;
        }
        const folder = vscode.workspace.getWorkspaceFolder(uri);
        const settings = vscode.workspace.getConfiguration('jvav', uri);
        const tools = toolPaths(context, settings);
        const mixed = mixedTarget(folder?.uri.fsPath, settings.get('cpp.sources'), settings.get('cpp.driver'));
        const target = mixed?.includes(uri.fsPath) ? mixed :
            await selectTarget(uri.fsPath, folder?.uri.fsPath, settings.get('projectRoots', []));
        await saveInputs(target, tools);
        if (token?.isCancellationRequested || controller.signal.aborted) return;
        output.appendLine(target.cwd);
        const { exceptionBreakpoints = settings.get('debug.exceptionBreakpoints', 'uncaught'),
            recoverProtectedAccess = settings.get('debug.recoverProtectedAccess', true), ...options } = config;
        tools.exceptionBreakpoints = exceptionBreakpoints;
        const files = await prepareProgram(target, tools, !config.noDebug, token, controller);
        if (!files) return;
        const { program } = files;
        programs.set(program, files);
        try {
            if (token?.isCancellationRequested || controller.signal.aborted) {
                await release(program);
                return;
            }
            const launch = {
                ...options, type: 'lldb', request: 'launch', name: config.name || 'Jvav · ' + target.name,
                program, cwd: target.cwd, args: config.args ?? [], terminal: 'integrated'
            };
            if (!config.noDebug) {
                const commands = [...(config.preRunCommands ?? [])];
                if (recoverProtectedAccess && (process.platform === 'darwin' || process.platform === 'linux')) {
                    // The target and its symbol table exist here, before Darwin
                    // decides which Mach exceptions to intercept at launch.
                    commands.push('command script import ' + JSON.stringify(context.asAbsolutePath('jvav_faults.py')));
                }
                const breakpoint = exceptionBreakpoint(exceptionBreakpoints);
                if (breakpoint) commands.push(breakpoint);
                if (commands.length) launch.preRunCommands = commands;
            }
            return { folder, launch };
        } catch (error) {
            await release(program);
            throw error;
        }
    }

    async function start(config, resolveOnly = false, token) {
        if (pending) return null;
        output.clear();
        const controller = new AbortController();
        pending = { controller, ready: prepare(config, token, controller) };
        let prepared;
        try {
            prepared = await pending.ready;
            if (!prepared || controller.signal.aborted) return null;
            const { folder, launch } = prepared;
            if (config.noDebug) await runProgram(folder, launch);
            else if (resolveOnly) return launch;
            else if (!await vscode.debug.startDebugging(folder, launch)) await release(launch.program);
        } catch (error) {
            if (prepared) await release(prepared.launch.program);
            if (error.name !== 'AbortError') {
                output.appendLine(error.message);
                output.show(true);
                void vscode.window.showErrorMessage('Jvav 启动失败。' + error.message);
            }
        } finally {
            pending = undefined;
        }
        return null;
    }

    context.subscriptions.push(
        output,
        vscode.commands.registerCommand('jvav.debug', () => start({})),
        vscode.commands.registerCommand('jvav.run', () => start({ noDebug: true })),
        vscode.debug.registerDebugConfigurationProvider('jvav', {
            resolveDebugConfiguration: (_, config, token) => start(config, true, token)
        }),
        vscode.debug.registerDebugAdapterTrackerFactory('lldb', {
            createDebugAdapterTracker(session) {
                const files = programs.get(session.configuration.program)?.optimizations;
                if (files?.size) return trackOptimizations(files);
            }
        }),
        vscode.debug.onDidTerminateDebugSession(session => release(session.configuration.program)),
        vscode.tasks.onDidEndTask(({ execution }) => release(execution.task.definition.program))
    );

    // VS Code awaits deactivate(), but ignores promises returned by dispose().
    return async () => {
        if (pending) {
            pending.controller.abort();
            await Promise.allSettled([pending.ready]);
        }
        const files = new Set([...programs.values(), ...cached.values()]);
        cached.clear();
        programs.clear();
        await Promise.all(Array.from(files, item => cleanup(item.directory)));
    };
}

module.exports = { registerDebugging, toolPaths };
