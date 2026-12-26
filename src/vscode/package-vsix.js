const fs = require('node:fs');
const path = require('node:path');
const esbuild = require('esbuild');
const vsce = require('@vscode/vsce');

// Include notices only for packages that contributed code to the bundle.
function notices(inputs) {
    const directories = new Set();
    for (const input of inputs) {
        if (!input.startsWith('node_modules/')) continue;
        const start = input.lastIndexOf('node_modules/') + 'node_modules/'.length;
        const name = input.slice(start).match(/^(?:@[^/]+\/)?[^/]+/)[0];
        directories.add(input.slice(0, start) + name);
    }
    const texts = [];
    for (const dir of directories) {
        const license = fs.readdirSync(dir).find(name => /^license(\..+)?$/i.test(name));
        if (!license) throw new Error('Missing license in ' + dir);
        texts.push(path.basename(dir), fs.readFileSync(path.join(dir, license), 'utf8'));
    }
    return texts.join('\n\n');
}

async function pack() {
    const windows = process.platform === 'win32';
    const serverName = windows ? 'lsp.exe' : 'lsp';
    const compilerName = windows ? 'mamba.exe' : 'mamba';
    const server = process.argv[2] || path.resolve('../../build/vsix', serverName);
    const compiler = process.argv[3];
    const bundle = await esbuild.build({
        entryPoints: ['extension.js'],
        outfile: 'dist/extension.js',
        bundle: true,
        platform: 'node',
        target: 'node18',
        external: ['vscode'],
        metafile: true
    });
    const llvmLicense = fs.readFileSync('../stdlib/intrinsic/LLVM-LICENSE.txt', 'utf8');
    const licenses = [notices(Object.keys(bundle.metafile.inputs)), 'LLVM', llvmLicense];
    const reference = 'stdlib/system/windows/reference';
    const destination = path.join('dist', reference);
    fs.mkdirSync(destination, { recursive: true });
    for (const name of ['microsoft.jvd', 'Microsoft-NOTICE.txt']) {
        fs.copyFileSync(path.join('..', reference, name), path.join(destination, name));
    }
    licenses.push(fs.readFileSync(path.join(destination, 'Microsoft-NOTICE.txt'), 'utf8'));
    // A checkout shared with WSL can contain tools from both hosts.
    for (const name of ['lsp', 'mamba', 'lakers', 'heli']) {
        fs.rmSync(path.join('dist', windows ? name : name + '.exe'), { force: true });
    }
    for (const name of ['lakers', 'heli']) {
        const binary = windows ? name + '.exe' : name;
        const destination = path.join('dist', binary);
        if (compiler) fs.copyFileSync(path.join(path.dirname(compiler), binary), destination);
        else fs.rmSync(destination, { force: true });
    }
    const bundled = path.join('dist', compilerName);
    if (compiler) {
        fs.copyFileSync(compiler, bundled);
        const directory = path.resolve(path.dirname(compiler), '../licenses');
        if (fs.existsSync(directory)) {
            for (const name of fs.readdirSync(directory).sort()) {
                if (name.endsWith('.txt') && name !== 'llvm.txt') licenses.push(name, fs.readFileSync(path.join(directory, name), 'utf8'));
            }
        }
    } else {
        // A previous local package may have included the compiler.
        fs.rmSync(bundled, { force: true });
    }
    fs.writeFileSync('dist/ThirdPartyNotices.txt', licenses.join('\n\n'));
    fs.copyFileSync('../../LICENSE', 'dist/LICENSE.txt');
    fs.copyFileSync(server, path.join('dist', serverName));
    fs.copyFileSync('node_modules/vscode-languageclient/lib/node/terminateProcess.sh', 'dist/terminateProcess.sh');
    await vsce.createVSIX({
        target: process.platform + '-' + process.arch,
        version: process.env.JVAV_VERSION,
        updatePackageJson: false,
        dependencies: false
    });
}

pack().catch(error => {
    console.error(error);
    process.exitCode = 1;
});
