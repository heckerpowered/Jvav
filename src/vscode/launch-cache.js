const { createHash } = require('node:crypto');
const fs = require('node:fs/promises');
const path = require('node:path');
const { defaultLinker } = require('./build');
const lakers = require('./lakers');

// Only the default executable declaration has a known, self-contained source
// tree. Arbitrary build scripts can read files, resolve packages or run tools.
const simpleProject = /^\s*import\s+std\.build\s+fun\s+build\s*\(\s*(\w+)\s*:\s*build_context\s*\)\s*\{\s*\1\.executable\s*\(\s*"[\w.-]+"\s*\)\s*(?:\{\s*(?:version\s*=\s*"[\w.+-]+"\s*)?\}\s*)?\}\s*$/;

async function treeFiles(directory) {
    const files = [];
    async function visit(root) {
        for (const entry of await fs.readdir(root, { withFileTypes: true })) {
            const file = path.join(root, entry.name);
            if (entry.isDirectory()) await visit(file);
            else if (entry.isFile()) files.push(file);
            else throw new Error('Unsupported launch input ' + file);
        }
    }
    await visit(directory);
    return files.sort();
}

async function fileStamp(file) {
    const stat = await fs.stat(file, { bigint: true });
    return [file, stat.dev, stat.ino, stat.mode, stat.size, stat.mtimeNs, stat.ctimeNs].map(String);
}

async function toolStamp(command) {
    if (path.isAbsolute(command)) return fileStamp(command);
    for (const directory of (process.env.PATH || '').split(path.delimiter)) {
        if (!path.isAbsolute(directory)) break;
        const file = path.join(directory, command);
        try {
            await fs.access(file, fs.constants.X_OK);
            return await fileStamp(file);
        } catch (error) {
            if (error.code !== 'ENOENT') throw error;
        }
    }
    throw new Error('Unresolved tool ' + command);
}

async function launchKey(target, tools, debug) {
    if (target.mixed) return;
    try {
        const hash = createHash('sha256');
        const compiler = tools.compiler || tools.bundled;
        const commands = [compiler];
        let linker = tools.linker;
        let sources = target.inputs;
        if (target.managed) {
            const script = await fs.readFile(path.join(target.cwd, 'build.jvav'), 'utf8');
            if (!simpleProject.test(script)) return;
            hash.update(script);
            sources = await treeFiles(path.join(target.cwd, 'src'));
            if (sources.some(file => /\.(cpp|cc|cxx|cppm|ixx|cxxm|ccm|mpp)$/.test(file))) return;
            sources = sources.filter(file => file.endsWith('.jvav'));
            const invocation = lakers.invocation(tools.bundled, compiler, linker);
            commands.push(invocation.command);
            linker = invocation.env.JVAV_LINKER;
        }
        if (process.platform !== 'win32' || debug || linker) commands.push(linker || defaultLinker());
        else if (process.env.MAMBA_LLD_LINK) commands.push(process.env.MAMBA_LLD_LINK);
        if (debug && process.platform === 'darwin') commands.push('/usr/bin/dsymutil');
        const stamps = await Promise.all(commands.map(toolStamp));
        hash.update(JSON.stringify([target.cwd, target.managed, debug, tools.exceptionBreakpoints, stamps, process.env]));
        for (const file of sources) {
            const bytes = await fs.readFile(file);
            // Header imports and native libraries have inputs outside this list.
            if (/\b(?:C|cpp|link|extern)\b/.test(bytes.toString('utf8'))) return;
            hash.update(JSON.stringify([file, bytes.length]));
            hash.update(bytes);
        }
        return hash.digest('hex');
    } catch {
        // Let the normal build report unreadable files and missing tools.
    }
}

async function outputStamp(directory, program) {
    try {
        const files = await treeFiles(directory);
        // Lakers canonicalizes /var to /private/var on macOS.
        const executable = path.join(directory, path.basename(program));
        if (!files.includes(executable) || await fs.realpath(executable) !== await fs.realpath(program)) return;
        return JSON.stringify(await Promise.all(files.map(fileStamp)));
    } catch {
        // A removed or incomplete temporary directory needs a fresh build.
    }
}

module.exports = { launchKey, outputStamp };
