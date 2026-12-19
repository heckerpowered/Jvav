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
    const executable = process.platform === 'win32' ? 'lsp.exe' : 'lsp';
    const server = process.argv[2] || path.resolve('../../build/vsix', executable);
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
    fs.writeFileSync('dist/ThirdPartyNotices.txt', notices(Object.keys(bundle.metafile.inputs)) + '\nLLVM instruction data\n' + llvmLicense);
    fs.copyFileSync(server, path.join('dist', executable));
    fs.copyFileSync('node_modules/vscode-languageclient/lib/node/terminateProcess.sh', 'dist/terminateProcess.sh');
    await vsce.createVSIX({
        target: process.platform + '-' + process.arch,
        version: process.env.JVAV_VERSION,
        updatePackageJson: false,
        dependencies: false,
        skipLicense: true,
        allowMissingRepository: true
    });
}

pack().catch(error => {
    console.error(error);
    process.exitCode = 1;
});
