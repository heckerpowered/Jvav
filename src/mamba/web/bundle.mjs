import { build } from "esbuild";
import { copyFile, mkdir } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const source = dirname(fileURLToPath(import.meta.url));
const outdir = resolve(process.argv[2]);
await build({
    absWorkingDir: source,
    entryPoints: {
        monaco: "monaco.mjs",
        "editor.worker": "node_modules/monaco-editor/esm/vs/editor/editor.worker.js"
    },
    bundle: true,
    format: "esm",
    target: "es2022",
    minify: true,
    outdir,
    outExtension: { ".js": ".mjs" },
    // A single stylesheet keeps font subset requests from competing with
    // the worker modules during startup on small static servers.
    loader: { ".ttf": "dataurl", ".woff2": "dataurl" }
});

const licenses = {
    "monaco.txt": "monaco-editor/LICENSE",
    "monaco-notices.txt": "monaco-editor/ThirdPartyNotices.txt",
    "jetbrains-mono.txt": "@fontsource/jetbrains-mono/LICENSE",
    "diff.txt": "@vscode/diff/LICENSE",
    "dompurify.txt": "dompurify/LICENSE",
    "marked.txt": "marked/LICENSE.md"
};
await mkdir(join(outdir, "licenses"), { recursive: true });
for (const [name, file] of Object.entries(licenses)) {
    await copyFile(join(source, "node_modules", file), join(outdir, "licenses", name));
}
