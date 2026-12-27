import { instantiate, runMain } from "./runtime.mjs";

let compiler;

async function compile({ source, language, release, service }) {
    if (!compiler && !service) {
        const { createCompiler } = await import("./compiler.mjs");
        compiler = await createCompiler();
        postMessage({ phase: "ready" });
    }
    const start = performance.now();
    let bytes, diagnostics;
    if (service) {
        const response = await fetch(service, {
            method: "POST",
            mode: "same-origin",
            redirect: "error",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ source, language, release })
        });
        const result = await response.json();
        if (result.error) throw new Error(result.error);
        diagnostics = result.diagnostics;
        if (result.bytes) bytes = Uint8Array.from(atob(result.bytes), char => char.charCodeAt(0));
    } else {
        ({ bytes, diagnostics } = compiler.compile(source, { language, release }));
    }
    const milliseconds = performance.now() - start;
    if (!bytes) return postMessage({ phase: "diagnostics", diagnostics });
    const module = await WebAssembly.compile(bytes);
    postMessage({
        phase: "compiled", bytes, diagnostics, milliseconds,
        exports: WebAssembly.Module.exports(module),
        imports: WebAssembly.Module.imports(module)
    }, [bytes.buffer]);
}

function draw(escapeTime) {
    const width = 640, height = 480, limit = 96;
    const pixels = new Uint8ClampedArray(width * height * 4);
    for (let y = 0; y < height; y++) {
        for (let x = 0; x < width; x++) {
            const steps = escapeTime((x - 450) / 200, (y - 240) / 200, limit);
            const i = (y * width + x) * 4;
            const light = steps >= limit ? 0 : 1 - Math.exp(-steps / 15);
            pixels[i] = 13 + 240 * light ** 3;
            pixels[i + 1] = 20 + 218 * light ** 1.45;
            pixels[i + 2] = 41 + 200 * (1 - Math.exp(-light * 4));
            pixels[i + 3] = 255;
        }
    }
    return pixels;
}

async function execute(bytes, render, input) {
    const output = new Uint8Array(64 * 1024);
    let used = 0;
    let truncated = false;
    const write = bytes => {
        const length = Math.min(output.length - used, bytes.length);
        output.set(bytes.subarray(0, length), used);
        used += length;
        truncated ||= length < bytes.length;
        return !truncated;
    };
    const start = performance.now();
    let result, error, entry, pixels;
    try {
        const instance = await instantiate(bytes, write, {}, { input });
        const main = instance.exports.main;
        if (typeof main === "function") {
            entry = main.length === 0 ? "main" : "parameters";
            if (entry === "main") result = await runMain(instance);
        }
        if (render && typeof instance.exports.escape_time === "function") pixels = draw(instance.exports.escape_time);
    } catch (exception) {
        error = exception.message;
    }
    const milliseconds = performance.now() - start;
    const stdout = new TextDecoder().decode(output.subarray(0, used));
    postMessage({ phase: "finished", stdout, truncated, result, entry, error, milliseconds, pixels }, pixels ? [pixels.buffer] : []);
}

// The UI uses separate workers so stopping a looping program keeps Mamba warm.
self.onmessage = async ({ data }) => {
    try {
        if (data.bytes) await execute(data.bytes, data.render, data.input);
        else await compile(data);
    } catch (error) {
        postMessage({ phase: "error", message: error.message });
    }
};
