import { createLanguageService } from "./compiler.mjs";

const request = await createLanguageService();
let document, timer;
let language = "en";

function scheduleDiagnostics() {
    clearTimeout(timer);
    if (!document) return;
    timer = setTimeout(() => {
        try {
            const diagnostics = request("textDocument/diagnostic", { textDocument: document });
            postMessage({
                jsonrpc: "2.0", method: "textDocument/publishDiagnostics",
                params: { ...document, diagnostics, language }
            });
        } catch (error) {
            postMessage({ method: "jvav/error", params: { message: error.message } });
        }
    }, 180);
}

function localResult(method, result) {
    // Keep inferred generic arguments in hover. Inserting a type pack after
    // every call breaks up identifiers as Monaco moves anchors during edits.
    if (method === "textDocument/inlayHint" && Array.isArray(result)) {
        return result.filter(hint => hint.kind !== 1);
    }
    // Monaco can only translate locations and edits belonging to open models.
    if (method === "textDocument/definition" || method === "textDocument/references") {
        if (Array.isArray(result)) return result.filter(item => item.uri === document.uri);
        return result?.uri === document.uri ? result : null;
    }
    if (method === "textDocument/codeAction" && Array.isArray(result)) {
        return result.filter(({ edit, command }) => edit && !command &&
            Object.keys(edit.changes ?? {}).every(uri => uri === document.uri) &&
            (edit.documentChanges ?? []).every(change => change.textDocument?.uri === document.uri));
    }
    return result;
}

self.onmessage = ({ data: { method, id, params } }) => {
    try {
        if (method === "jvav/locale") {
            language = params.language;
            request(method, params);
            scheduleDiagnostics();
            return;
        }
        if (method === "textDocument/didOpen" && params.textDocument.languageId === "jvav") {
            const { uri, version } = params.textDocument;
            document = { uri, version };
            request(method, params);
            scheduleDiagnostics();
            return;
        }
        if (method === "initialize") {
            postMessage({ jsonrpc: "2.0", id, result: request(method, {}) });
            return;
        }
        if (!document || document.uri !== params?.textDocument?.uri) {
            if (id !== undefined) postMessage({ jsonrpc: "2.0", id, result: null });
            return;
        }
        if (method === "textDocument/didClose") {
            clearTimeout(timer);
            document = null;
        } else if (method === "textDocument/didChange") {
            request(method, params);
            document.version = params.textDocument.version;
            scheduleDiagnostics();
        } else if (id !== undefined) {
            const result = localResult(method, request(method, params));
            postMessage({ jsonrpc: "2.0", id, result, version: document.version });
        }
    } catch (error) {
        if (id === undefined || method === "initialize") postMessage({ method: "jvav/error", params: { message: error.message } });
        if (id !== undefined) postMessage({ jsonrpc: "2.0", id, error: { code: -32603, message: error.message } });
    }
};

postMessage({ method: "jvav/ready" });
