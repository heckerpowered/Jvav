import createMamba from "./mamba.mjs";

const encoder = new TextEncoder();
const decoder = new TextDecoder();

function writeInput(mamba, text) {
    const input = encoder.encode(text);
    const offset = mamba._mamba_input(input.byteLength) >>> 0;
    mamba.HEAPU8.set(input, offset);
}

function readMessages(mamba) {
    const start = mamba._mamba_messages() >>> 0;
    return decoder.decode(mamba.HEAPU8.subarray(start, start + mamba._mamba_messages_size()));
}

/** A persistent single-file language service, independent of the run worker. */
export async function createLanguageService() {
    const mamba = await createMamba();
    return (method, params) => {
        writeInput(mamba, JSON.stringify({ method, params }));
        if (!mamba._mamba_language()) throw new Error(readMessages(mamba));
        const start = mamba._mamba_output() >>> 0;
        return JSON.parse(decoder.decode(mamba.HEAPU8.subarray(start, start + mamba._mamba_output_size())));
    };
}

/** Load once per worker. Each compile returns a copy independent of the compiler heap. */
export async function createCompiler(options = {}) {
    const mamba = await createMamba(options);
    return {
        compile(source, { language = "en", release = false } = {}) {
            writeInput(mamba, source);
            const success = mamba._mamba_compile(Number(language.startsWith("zh")), Number(release));
            const diagnostics = readMessages(mamba);
            if (!success) return { diagnostics, bytes: null };
            const output = mamba._mamba_output() >>> 0;
            const bytes = mamba.HEAPU8.slice(output, output + mamba._mamba_output_size());
            return { diagnostics, bytes };
        }
    };
}
