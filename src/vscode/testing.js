const vscode = require('vscode');
const path = require('node:path');
const { execFile } = require('node:child_process');
const { promisify } = require('node:util');
const lakers = require('./lakers');
const { toolPaths } = require('./debug');

const execute = promisify(execFile);

function registerTesting(context) {
    const controller = vscode.tests.createTestController('jvav.lakers', 'Jvav');
    context.subscriptions.push(controller);
    const projects = new Map();

    function updateProjects(builds) {
        const active = new Set();
        for (const build of builds) {
            if (!vscode.workspace.getWorkspaceFolder(build)) continue;
            const root = path.dirname(build.fsPath);
            active.add(root);
            if (projects.has(root)) continue;
            const label = vscode.workspace.asRelativePath(root, true) || path.basename(root);
            const suite = controller.createTestItem(root, label, build);
            projects.set(root, suite);
            controller.items.add(suite);
        }
        for (const root of projects.keys()) {
            if (active.has(root)) continue;
            projects.delete(root);
            controller.items.delete(root);
        }
    }

    // Only the language server scans open buffers. Listing the saved project
    // with Lakers can evaluate build.jvav, so reserve it for Refresh and Run.
    function updateDocument({ uri, version, tests }) {
        const document = vscode.workspace.textDocuments.find(doc => doc.uri.toString() === uri);
        if (!document || document.version !== version || document.uri.scheme !== 'file') return;
        let root = path.dirname(document.uri.fsPath);
        while (!projects.has(root)) {
            const parent = path.dirname(root);
            if (parent === root) return;
            root = parent;
        }
        if (!document.uri.fsPath.startsWith(path.join(root, 'src') + path.sep)) return;
        const suite = projects.get(root);
        const keep = new Set();
        for (const { name, range } of tests) {
            keep.add(name);
            const existing = suite.children.get(name);
            const item = existing?.uri?.toString() === uri ? existing : controller.createTestItem(name, name, document.uri);
            item.range = new vscode.Range(range.start.line, range.start.character, range.end.line, range.end.character);
            if (item !== existing) suite.children.add(item);
        }
        suite.children.forEach(item => {
            if (item.uri?.toString() === uri && !keep.has(item.id)) suite.children.delete(item.id);
        });
    }

    async function invoke(suite, args, signal) {
        if (!vscode.workspace.isTrusted || !vscode.workspace.getWorkspaceFolder(suite.uri) || !projects.has(suite.id))
            throw new Error('仅可在受信任的工作区内运行 Lakers。');
        const settings = vscode.workspace.getConfiguration('jvav', suite.uri);
        const tools = toolPaths(context, settings);
        const { command, env } = lakers.invocation(tools.bundled, tools.compiler, tools.linker);
        const options = settings.get('server.release') ? ['--release'] : [];
        return execute(command, ['test', ...options, ...args], { cwd: suite.id, env, windowsHide: true, signal, maxBuffer: 16 * 1024 * 1024 });
    }

    async function discover(suite, signal) {
        const { stdout } = await invoke(suite, ['--list'], signal);
        const names = stdout.split(/\r?\n/).filter(line => /^[\p{L}_][\p{L}\p{N}_.]*$/u.test(line));
        const items = names.map(name => suite.children.get(name) || controller.createTestItem(name, name));
        suite.children.replace(items);
        return items;
    }

    async function runCases(suite, cases, filter, run, signal) {
        const pending = new Map(cases.map(item => [item.id, item]));
        for (const item of cases) run.started(item);
        let output;
        try {
            output = await invoke(suite, filter ? [filter] : [], signal);
        } catch (error) {
            if (signal.aborted) {
                for (const item of cases) run.skipped(item);
                return;
            }
            // Lakers also exits with status 1 when individual cases fail.
            output = error;
        }
        const log = [output.stdout, output.stderr, output.message].filter(Boolean).join('\n');
        run.appendOutput(log.replace(/\r?\n/g, '\r\n') + '\r\n');
        for (const line of (output.stdout || '').split(/\r?\n/)) {
            const match = /^  (PASS|FAIL|SKIP)  (\S+)(?:  ([\d.]+) ms)?(?:  (.*))?$/.exec(line);
            if (!match) continue;
            const [, status, name, elapsed, reason] = match;
            const item = pending.get(name);
            if (!item) continue;
            pending.delete(name);
            if (status === 'SKIP') run.skipped(item);
            else if (status === 'PASS') run.passed(item, Number(elapsed));
            else run.failed(item, new vscode.TestMessage(reason || line), Number(elapsed));
        }
        for (const item of pending.values()) run.errored(item, new vscode.TestMessage(log || 'Lakers 没有返回此测试的结果。'));
    }

    async function withProjects(token, action, run) {
        const abort = new AbortController();
        const cancel = token.onCancellationRequested(() => abort.abort());
        try {
            for (const suite of projects.values()) {
                if (token.isCancellationRequested) break;
                suite.error = undefined;
                try {
                    await action(suite, abort.signal);
                } catch (error) {
                    if (token.isCancellationRequested) break;
                    suite.error = error.stderr || error.message;
                    run?.errored(suite, new vscode.TestMessage(suite.error));
                }
            }
        } finally {
            cancel.dispose();
            run?.end();
        }
    }

    controller.refreshHandler = token => withProjects(token, discover);
    controller.createRunProfile('Lakers', vscode.TestRunProfileKind.Run, async (request, token) => {
        const run = controller.createTestRun(request);
        const excluded = new Set(request.exclude);
        await withProjects(token, async (suite, signal) => {
            if (excluded.has(suite)) return;
            const all = !request.include || request.include.includes(suite);
            const selected = request.include?.filter(item => item.parent === suite && !excluded.has(item)) || [];
            if (!all && !selected.length) return;
            const cases = await discover(suite, signal);
            if (all && !cases.some(item => excluded.has(item))) {
                if (cases.length) await runCases(suite, cases, undefined, run, signal);
                return;
            }
            for (const item of all ? cases : selected) {
                if (signal.aborted || excluded.has(item)) continue;
                // A Lakers filter matches substrings. Never run a sibling that
                // was not selected, even if it shares the requested prefix.
                const matches = cases.filter(other => other.id.includes(item.id));
                if (matches.length !== 1 || matches[0].id !== item.id) {
                    run.errored(item, new vscode.TestMessage('无法唯一匹配已保存的测试。请保存文件并刷新，或运行整个项目。'));
                    continue;
                }
                await runCases(suite, [item], item.id, run, signal);
            }
        }, run);
    }, true);
    return { updateProjects, updateDocument };
}

module.exports = { registerTesting };
