const fs = require('node:fs');
const path = require('node:path');
const { execFile } = require('node:child_process');
const { promisify } = require('node:util');

function invocation(bundled, compiler, linker) {
    const name = process.platform === 'win32' ? 'lakers.exe' : 'lakers';
    const local = path.join(path.dirname(bundled), name);
    const custom = compiler && path.isAbsolute(compiler) && path.join(path.dirname(compiler), name);
    const command = custom && fs.existsSync(custom) ? custom : fs.existsSync(local) ? local : name;
    const env = { ...process.env };
    if (compiler) env.JVAV_COMPILER = compiler;
    if (linker) env.JVAV_LINKER = linker;
    return { command, args: [], env };
}

async function metadata(root, bundled, compiler, { target, release, sourcesDiscovered } = {}) {
    if (compiler && !path.isAbsolute(compiler)) throw new Error('jvav.compiler.path 必须是绝对路径。');
    const { command, args, env } = invocation(bundled, compiler);
    // With no defines or dependencies Lakers may return sources: [] and
    // reuse the editor's scan. Older binaries return a full listing.
    if (sourcesDiscovered) env.JVAV_EDITOR_HAS_SOURCES = '1';
    if (target) args.push(['jvm', 'msil', 'wasm'].includes(target) ? '--emit' : '--target', target);
    if (release) args.push('--release');
    // Indexing and saving dirty inputs must never run a package's build.jvav.
    const result = await promisify(execFile)(command, ['metadata', '--json', '--sources-only', ...args], {
        cwd: root, env, windowsHide: true, maxBuffer: 16 * 1024 * 1024, timeout: 30000
    });
    const plan = JSON.parse(result.stdout);
    if (plan.version !== 1) throw new Error('Lakers 元数据版本不匹配。');
    return plan;
}

module.exports = { invocation, metadata };
