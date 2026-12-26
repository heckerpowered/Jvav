const fs = require('node:fs');
const path = require('node:path');
const { execFileSync } = require('node:child_process');

function packet(message) {
    const body = JSON.stringify({ jsonrpc: '2.0', ...message });
    return `Content-Length: ${Buffer.byteLength(body)}\r\n\r\n${body}`;
}

// Run the actual file we will publish. On macOS a new copy can incur
// substantial launch overhead even if the build output has already run.
function initialize(server) {
    const input = packet({ id: 1, method: 'initialize', params: { processId: null, rootUri: null, capabilities: {} } }) +
        packet({ method: 'initialized', params: {} }) +
        packet({ id: 2, method: 'shutdown', params: null }) +
        packet({ method: 'exit' });
    execFileSync(server, [], { input, timeout: 15000, windowsHide: true });
}

const [source, destination] = process.argv.slice(2);
if (!source || !destination) throw new Error('Usage: node stage-server.js <built-lsp> <watched-lsp>');
const directory = fs.mkdtempSync(path.join(path.dirname(path.resolve(destination)), '.jvav-'));
const staged = path.join(directory, path.basename(destination));
try {
    fs.copyFileSync(source, staged);
    initialize(staged);
    fs.renameSync(staged, destination);
} finally {
    fs.rmSync(staged, { force: true });
    fs.rmdirSync(directory);
}
