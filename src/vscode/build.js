const { spawn } = require('node:child_process');
const fs = require('node:fs/promises');
const path = require('node:path');

function contains(directory, file) {
    const relative = path.relative(directory, file);
    return relative !== '..' && !relative.startsWith('..' + path.sep) && !path.isAbsolute(relative);
}

async function isFile(file) {
    try {
        return (await fs.stat(file)).isFile();
    } catch (error) {
        if (error.code === 'ENOENT') return false;
        throw error;
    }
}

async function enclosingProject(file, workspace) {
    let directory = path.dirname(file);
    while (true) {
        const build = path.join(directory, 'build.jvav');
        if (await isFile(build)) {
            if (file === build || contains(path.join(directory, 'src'), file)) return directory;
            // A nested build file also ends the enclosing project's source tree.
            return undefined;
        }
        const parent = path.dirname(directory);
        if (directory === workspace || directory === parent) return undefined;
        directory = parent;
    }
}

async function directorySources(root, roots) {
    const files = [];
    async function visit(directory) {
        const entries = await fs.readdir(directory, { withFileTypes: true });
        if (directory !== root && entries.some(entry => entry.name === 'build.jvav')) return;
        for (const entry of entries) {
            const file = path.join(directory, entry.name);
            if (roots.includes(file)) continue;
            if (entry.isDirectory()) await visit(file);
            else if (entry.isFile() && entry.name.endsWith('.jvav') && entry.name !== 'build.jvav') files.push(file);
        }
    }
    await visit(root);
    return files.sort();
}

async function selectTarget(file, workspace, projectRoots) {
    const roots = workspace ? projectRoots.filter(item => typeof item === 'string' && item)
        .map(item => path.resolve(workspace, item)).filter(root => contains(workspace, root)) : [];
    const explicit = roots.filter(root => contains(root, file)).sort((a, b) => b.length - a.length)[0];
    const project = await enclosingProject(file, workspace);
    if (project && (explicit !== file || path.basename(file) === 'build.jvav')) {
        return {
            name: path.basename(project), cwd: project, inputs: ['--project', project],
            includes: async candidate => contains(project, candidate) && await enclosingProject(candidate, project) === project
        };
    }
    if (explicit && explicit !== file) {
        const files = await directorySources(explicit, roots);
        if (!files.includes(file)) throw new Error('当前文件不属于指定的项目源目录。');
        return { name: path.basename(explicit), cwd: explicit, inputs: files, includes: candidate => files.includes(candidate) };
    }
    return { name: path.basename(file), cwd: path.dirname(file), inputs: [file], includes: candidate => candidate === file };
}

function runTool(command, args, cwd, output, signal) {
    signal.throwIfAborted();
    output.appendLine([command, ...args].map(item => /\s/.test(item) ? JSON.stringify(item) : item).join(' '));
    return new Promise((resolve, reject) => {
        const child = spawn(command, args, { cwd, windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'], signal });
        let failure;
        let diagnostics = '';
        for (const stream of [child.stdout, child.stderr]) {
            stream.setEncoding('utf8');
            stream.on('data', text => {
                output.append(text);
                diagnostics = (diagnostics + text).slice(-4096);
            });
        }
        // Wait for the output streams to close before removing a cancelled build.
        child.on('error', error => { failure = error; });
        child.on('close', (code, reason) => {
            if (failure) return reject(failure);
            if (code === 0) return resolve();
            const error = new Error(path.basename(command) + ' 失败 (' + (reason || code) + ')。');
            error.diagnostics = diagnostics;
            reject(error);
        });
    });
}

async function build(target, directory, tools, debug, output, signal) {
    const windows = process.platform === 'win32';
    const mac = process.platform === 'darwin';
    const object = path.join(directory, windows ? 'main.obj' : 'main.o');
    const program = path.join(directory, windows ? 'main.exe' : 'main');
    const compiler = tools.compiler || (await isFile(tools.bundled) ? tools.bundled : 'mamba');
    const linker = tools.linker || (mac ? '/usr/bin/clang' : windows ? 'clang.exe' : 'cc');
    const args = ['-c', '-O0', ...target.inputs, '-o', object];
    if (debug) args.unshift('-g');
    try {
        await runTool(compiler, args, target.cwd, output, signal);
    } catch (error) {
        if (error.code === 'ENOENT') throw new Error('找不到 Mamba 编译器。请设置 jvav.compiler.path。');
        if (debug && /(?:unknown option|未知选项)\s+-g/.test(error.diagnostics))
            throw new Error('当前 Mamba 不支持 -g。请更新编译器或清空 jvav.compiler.path 以使用内置版本。');
        throw error;
    }

    const link = [object, '-o', program];
    if (windows && debug) link.push('-Wl,/DEBUG');
    if (process.platform === 'linux') link.push('-lm');
    try {
        await runTool(linker, link, target.cwd, output, signal);
    } catch (error) {
        if (error.code === 'ENOENT') throw new Error('找不到链接工具。请安装 C 工具链或设置 jvav.linker.path。');
        if (/"_main", referenced from:|undefined (?:reference to|symbol:)\s+\W?_?main\b|LNK20(?:01|19).*\bmain\b/i.test(error.diagnostics))
            throw new Error('没有找到程序入口。请在项目或当前文件中定义全局函数 fun main(): int。');
        throw error;
    }
    if (debug && mac) await runTool('/usr/bin/dsymutil', [program, '-o', program + '.dSYM'], target.cwd, output, signal);
    signal.throwIfAborted();
    return program;
}

module.exports = { selectTarget, build };
