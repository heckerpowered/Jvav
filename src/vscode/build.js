const lakers = require('./lakers');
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
            name: path.basename(project), cwd: project, inputs: ['--project', project], managed: true,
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

function runTool(command, args, cwd, output, signal, { env, captureStdout } = {}) {
    signal.throwIfAborted();
    output.appendLine([command, ...args].map(item => /\s/.test(item) ? JSON.stringify(item) : item).join(' '));
    return new Promise((resolve, reject) => {
        const child = spawn(command, args, { cwd, env, windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'], signal });
        let failure;
        let diagnostics = '';
        let stdout = '';
        for (const stream of [child.stdout, child.stderr]) {
            stream.setEncoding('utf8');
            stream.on('data', text => {
                if (stream === child.stdout && captureStdout) {
                    stdout += text;
                    return;
                }
                output.append(text);
                diagnostics = (diagnostics + text).slice(-4096);
            });
        }
        // Wait for the output streams to close before removing a cancelled build.
        child.on('error', error => { failure = error; });
        child.on('close', (code, reason) => {
            if (!failure && code === 0) return resolve(stdout);
            if (stdout) {
                output.append(stdout);
                diagnostics = (diagnostics + stdout).slice(-4096);
            }
            if (failure) return reject(failure);
            const error = new Error(path.basename(command) + ' 失败 (' + (reason || code) + ')。');
            error.diagnostics = diagnostics;
            reject(error);
        });
    });
}

function buildReport(stdout) {
    // A custom or older compiler can ignore the request and print ordinary text.
    try {
        const report = JSON.parse(stdout);
        const files = report?.jvavDebugOptimizations;
        const libraries = report?.jvavElfLibraries;
        const frameworks = report?.jvavMachOFrameworks;
        if (files !== undefined && (!files || typeof files !== 'object' || Array.isArray(files))) return;
        if (libraries !== undefined && (!Array.isArray(libraries) ||
            !libraries.every(item => typeof item === 'string' && /^-l:?[a-zA-Z0-9_][a-zA-Z0-9_.+-]*$/.test(item)))) return;
        if (frameworks !== undefined && (!Array.isArray(frameworks) ||
            !frameworks.every(item => typeof item === 'string' && /^[a-zA-Z0-9_][a-zA-Z0-9_.+-]*$/.test(item)))) return;
        if (files || libraries || frameworks) return { files, libraries, frameworks };
    } catch (error) {
        if (!(error instanceof SyntaxError)) throw error;
    }
}

// Header adapters must be compiled and linked by the same C++ driver.
// Inspect only leading directives, ignoring comments and quoted paths.
async function importsCpp(target) {
    for (const file of target.inputs) {
        if (!file.endsWith('.jvav')) continue;
        const text = await fs.readFile(path.resolve(target.cwd, file), 'utf8');
        // Like the compiler's directive scanner, skip trivia between tokens.
        // A standalone link directive or a C import can precede a C++ header.
        const token = /\s+|\/\/[^\n\r]*|\/\*[\s\S]*?\*\/|([\p{ID_Continue}.]+|;|"[^"\n\r]*"|<)/uy;
        let previous, current;
        for (let match; (match = token.exec(text));) {
            const word = match[1];
            if (!word) continue;
            if (previous === 'import' && current === 'cpp' && (word === '<' || word.startsWith('"'))) return true;
            if (word === '<') break;
            previous = current;
            current = word;
        }
    }
    return false;
}

function defaultLinker() {
    return process.platform === 'darwin' ? '/usr/bin/clang' : process.platform === 'win32' ? 'clang.exe' : 'cc';
}

async function build(target, directory, tools, debug, output, signal, onOptimizations) {
    const windows = process.platform === 'win32';
    const mac = process.platform === 'darwin';
    const object = path.join(directory, windows ? 'main.obj' : 'main.o');
    const program = path.join(directory, windows ? 'main.exe' : 'main');
    const compiler = tools.compiler || (await isFile(tools.bundled) ? tools.bundled : 'mamba');
    const linker = tools.linker || defaultLinker();
    const debugEnv = debug ? { MAMBA_DEBUG_EXCEPTIONS: tools.exceptionBreakpoints ?? 'uncaught' } : {};
    if (target.managed) {
        const { command, args, env } = lakers.invocation(tools.bundled, compiler, tools.linker);
        Object.assign(env, debugEnv);
        args.push('build', '--launch', '--output-dir', directory);
        if (!debug) args.push('--no-debug');
        const stdout = await runTool(command, args, target.cwd, output, signal, { env, captureStdout: true });
        const result = JSON.parse(stdout);
        if (onOptimizations) onOptimizations(result.optimizations);
        return result.program;
    }
    if (target.mixed || await importsCpp(target)) {
        const args = ['-O0', ...target.inputs, '-o', program];
        if (debug) args.unshift('-g');
        await runTool(compiler, args, target.cwd, output, signal, { env: { ...process.env, ...debugEnv } });
        return program;
    }
    const args = ['-c', '-O0', ...target.inputs, '-o', object];
    if (debug) args.unshift('-g');
    const link = [object, '-o', program];
    const linux = process.platform === 'linux';
    try {
        if (windows && !debug && !tools.linker) {
            await runTool(compiler, [...target.inputs, '-o', program], target.cwd, output, signal);
            return program;
        }
        const env = { ...process.env, ...debugEnv };
        if (debug && onOptimizations) env.MAMBA_DEBUG_OPTIMIZATIONS = '1';
        if (linux) env.MAMBA_ELF_LIBRARIES = '1';
        if (mac) env.MAMBA_MACHO_FRAMEWORKS = '1';
        const request = { env, captureStdout: linux || mac || (debug && !!onOptimizations) };
        const stdout = await runTool(compiler, args, target.cwd, output, signal, request);
        if (stdout) {
            const report = buildReport(stdout);
            if (!report) output.append(stdout);
            if (report?.files) onOptimizations?.(report.files);
            if (linux && report?.libraries) link.push(...report.libraries);
            if (mac && report?.frameworks) {
                for (const name of report.frameworks) link.push('-Wl,-needed_framework,' + name);
            }
        }
    } catch (error) {
        if (error.code === 'ENOENT') throw new Error('找不到 Mamba 编译器。请设置 jvav.compiler.path。');
        if (debug && /(?:unknown option|未知选项)\s+-g/.test(error.diagnostics))
            throw new Error('当前 Mamba 不支持 -g。请更新编译器或清空 jvav.compiler.path 以使用内置版本。');
        throw error;
    }

    if (windows && debug) link.push('-Wl,/DEBUG');
    if (linux) link.push('-lm');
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

module.exports = { selectTarget, build, contains, defaultLinker };
