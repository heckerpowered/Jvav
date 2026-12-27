// Local, optional compiler service. Static deployments only need playground/.
import { createServer } from "node:http";
import { readFile } from "node:fs/promises";
import { Worker, isMainThread, parentPort, workerData } from "node:worker_threads";

const assets = new URL("./playground/", import.meta.url);
const files = new Map([
    ["/", "text/html; charset=utf-8"],
    ["/style.css", "text/css; charset=utf-8"],
    ["/monaco.css", "text/css; charset=utf-8"],
    ["/monaco.mjs", "text/javascript; charset=utf-8"],
    ["/editor.worker.mjs", "text/javascript; charset=utf-8"],
    ["/language-worker.mjs", "text/javascript; charset=utf-8"],
    ["/editor.mjs", "text/javascript; charset=utf-8"],
    ["/worker.mjs", "text/javascript; charset=utf-8"],
    ["/runtime.mjs", "text/javascript; charset=utf-8"],
    ["/mandelbrot.jvav", "text/plain; charset=utf-8"],
    ["/compiler.mjs", "text/javascript; charset=utf-8"],
    ["/mamba.mjs", "text/javascript; charset=utf-8"],
    ["/mamba.wasm", "application/wasm"]
]);
const port = Number(process.argv[2] ?? 4174);
const host = "127.0.0.1";
const origin = "http://" + host + ":" + port;
let active = false;

function reply(response, code, value) {
    response.writeHead(code, { "Content-Type": "application/json; charset=utf-8" });
    response.end(JSON.stringify(value));
}

async function compile(request, response) {
    // Only the same-origin editor can submit source from a browser.
    if ((request.headers.origin && request.headers.origin !== origin) ||
        (request.headers["sec-fetch-site"] && request.headers["sec-fetch-site"] !== "same-origin")) {
        return reply(response, 403, { error: "Invalid origin" });
    }
    if (request.headers["content-type"]?.split(";")[0] !== "application/json") {
        return reply(response, 415, { error: "Expected application/json" });
    }
    const chunks = [];
    let length = 0;
    for await (const chunk of request) {
        length += chunk.byteLength;
        if (length > 512 * 1024) return reply(response, 413, { error: "Request too large" });
        chunks.push(chunk);
    }
    let input;
    try {
        input = JSON.parse(Buffer.concat(chunks).toString("utf8"));
    } catch {
        return reply(response, 400, { error: "Invalid JSON" });
    }
    if (typeof input?.source !== "string" || Buffer.byteLength(input.source) > 256 * 1024) {
        return reply(response, 400, { error: "Expected a source string of at most 256 KiB" });
    }
    if (active) return reply(response, 429, { error: "Compiler busy" });
    const worker = new Worker(new URL(import.meta.url), {
        workerData: {
            source: input.source,
            language: input.language === "zh" ? "zh" : "en",
            release: input.release === true
        },
        resourceLimits: { maxOldGenerationSizeMb: 128, stackSizeMb: 8 }
    });
    active = true;
    const timer = setTimeout(() => finish(504, { error: "Compiler timed out" }), 30000);
    let done = false;
    function finish(status, result) {
        if (done) return;
        done = true;
        clearTimeout(timer);
        worker.terminate().finally(() => { active = false; });
        if (!response.destroyed) reply(response, status, result);
    }
    response.once("close", () => finish(499));
    worker.once("message", result => finish(result.bytes ? 200 : 422, result));
    worker.once("error", () => finish(500, { error: "Compiler failed" }));
    worker.once("exit", () => finish(500, { error: "Compiler stopped" }));
}

async function handle(request, response) {
    response.setHeader("Cache-Control", "no-store");
    response.setHeader("X-Content-Type-Options", "nosniff");
    response.setHeader("Content-Security-Policy", "default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; font-src 'self' data:; img-src 'self' data:; object-src 'none'; base-uri 'none'; frame-ancestors 'none'");
    if (request.headers.host !== host + ":" + port) return reply(response, 403, { error: "Invalid host" });
    const { pathname } = new URL(request.url, origin);
    if (request.method === "POST" && pathname === "/api/compile") return compile(request, response);
    if (request.method !== "GET" || !files.has(pathname)) return reply(response, 404, { error: "Not found" });
    const file = pathname === "/" ? "index.html" : pathname.slice(1);
    let contents = await readFile(new URL(file, assets));
    if (pathname === "/") contents = contents.toString().replace("<body>", '<body data-compiler-service="api/compile">');
    response.writeHead(200, { "Content-Type": files.get(pathname) });
    response.end(contents);
}

if (isMainThread) {
    if (!Number.isInteger(port) || port < 1 || port > 65535) throw new RangeError("Expected a port from 1 to 65535");
    createServer({ requestTimeout: 15000, headersTimeout: 10000 }, (request, response) => {
        handle(request, response).catch(() => reply(response, 500, { error: "Unable to serve request" }));
    }).listen(port, host, () => console.log("Jvav Playground · " + origin));
} else {
    // No native compiler process, build script or guest program is launched.
    const { createCompiler } = await import(new URL("compiler.mjs", assets));
    const compiler = await createCompiler();
    const { bytes, diagnostics } = compiler.compile(workerData.source, workerData);
    parentPort.postMessage({ bytes: bytes && Buffer.from(bytes).toString("base64"), diagnostics });
}
