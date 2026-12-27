import { editor, languages, Range, Uri } from "monaco-editor/editor/editor.api.js";
// Import the LSP client without registering Monaco's unrelated language packs.
import { MonacoLspClient, createTransportToWorker } from "./node_modules/monaco-editor/esm/external/monaco-lsp-client/out/index.js";
import "@fontsource/jetbrains-mono/400.css";
import configuration from "../../vscode/language-configuration.json";
import grammar from "../../vscode/syntaxes/jvav.tmLanguage.json";

self.MonacoEnvironment = {
    getWorker: () => new Worker(new URL("./editor.worker.mjs", import.meta.url), { type: "module" })
};

languages.register({ id: "jvav", extensions: [".jvav"], aliases: ["Jvav"] });
languages.setLanguageConfiguration("jvav", {
    ...configuration,
    wordPattern: new RegExp(configuration.wordPattern),
    surroundingPairs: configuration.surroundingPairs.map(([open, close]) => ({ open, close })),
    indentationRules: Object.fromEntries(Object.entries(configuration.indentationRules).map(([key, pattern]) => [key, new RegExp(pattern)]))
});

// Reuse the extension's lexical rules while Mamba is loading and between edits.
// Context-sensitive declarations and references come from semantic tokens.
const lexical = [];
for (const { name, match } of grammar.patterns) {
    if (!match || !name || match.includes("(?<=")) continue;
    if (name === "storage.type.primitive.jvav") lexical.push([new RegExp(match), "type"]);
    else if (name.startsWith("constant.numeric.")) lexical.push([new RegExp(match), "number"]);
    else if (name === "entity.name.function.call.jvav") lexical.push([new RegExp(match), "function"]);
    else if (/^(storage\.|keyword\.control|constant\.language|variable\.language)/.test(name)) {
        lexical.push([new RegExp(match), "keyword"]);
    }
}
languages.setMonarchTokensProvider("jvav", {
    defaultToken: "",
    tokenizer: {
        root: [
            [/\/\/.*$/, "comment"], [/\/\*/, "comment", "@comment"],
            [/"(?:\\.|[^"\\])*"?/, "string"], [/'(?:\\.|[^'\\])*'?/, "string"],
            [/#\s*\w+/, "keyword"], [/\s+/, ""], ...lexical,
            [/[a-zA-Z_]\w*/, "identifier"], [/[{}()[\]]/, "@brackets"]
        ],
        comment: [[/[^*/]+/, "comment"], [/\*\//, "comment", "@pop"], [/[*/]/, "comment"]]
    }
});

editor.defineTheme("jvav", {
    base: "vs", inherit: true,
    rules: [
        { token: "", foreground: "242933" },
        { token: "keyword", foreground: "9C3196" },
        { token: "string", foreground: "12694E" },
        { token: "number", foreground: "245ACA" },
        { token: "comment", foreground: "6E7684" },
        ...["type", "class", "interface", "enum", "struct", "typeParameter"].map(token => ({ token, foreground: "7444B4" })),
        ...["method", "function"].map(token => ({ token, foreground: "2459B8" })),
        ...["property", "parameter", "namespace"].map(token => ({ token, foreground: "176176" }))
    ],
    colors: {
        "editor.background": "#FFFFFF", "editor.foreground": "#242933",
        "editorLineNumber.foreground": "#8A909B", "editorLineNumber.activeForeground": "#313B52",
        "editor.lineHighlightBackground": "#F7F9FD", "editor.selectionBackground": "#CFE0FF",
        "editorInlayHint.background": "#F0F2F7", "editorInlayHint.foreground": "#646E7F",
        "editorWidget.background": "#FCFDFF", "editorWidget.border": "#DDE2EC",
        "editorSuggestWidget.selectedBackground": "#E3EDFF", "editorSuggestWidget.selectedForeground": "#15275C",
        "editorSuggestWidget.highlightForeground": "#2D55D9", "editorSuggestWidget.focusHighlightForeground": "#1949A8",
        "list.focusHighlightForeground": "#1949A8", "focusBorder": "#8DA7F3"
    }
});

function completionRange(model, position) {
    const word = model.getWordUntilPosition({ lineNumber: position.line + 1, column: position.character + 1 });
    return { start: { line: position.line, character: word.startColumn - 1 }, end: position };
}

function connectLanguageService(model, initialLanguage, onStatus) {
    let language = initialLanguage;
    const worker = new Worker(new URL("./language-worker.mjs", import.meta.url), { type: "module" });
    const pending = new Map();
    let listener, transport, failed = false;

    function unavailable() {
        failed = true;
        worker.terminate();
        for (const [id, { method }] of pending) {
            listener({ jsonrpc: "2.0", id, result: method === "initialize" ? { capabilities: {} } : null });
        }
        pending.clear();
        onStatus("unavailable");
    }
    worker.onerror = unavailable;

    function setLanguage(next) {
        if (failed) return;
        language = next;
        onStatus("loading");
        if (transport) worker.postMessage({ method: "jvav/locale", params: { language } });
    }

    function receive(message) {
        if (message.method === "jvav/error") {
            console.error("Jvav language service", message.params.message);
            onStatus("unavailable");
            return;
        }
        if (message.method === "textDocument/publishDiagnostics") {
            const { version, diagnostics, language: locale } = message.params;
            if (version !== model.getVersionId() || locale !== language) return;
            const errors = diagnostics.filter(item => item.severity === 1).length;
            const warnings = diagnostics.filter(item => item.severity === 2).length;
            onStatus(errors ? "errors" : warnings ? "warnings" : "ready", errors || warnings);
        }
        const entry = pending.get(message.id);
        if (entry) {
            pending.delete(message.id);
            if (entry.method !== "initialize" && (entry.version !== model.getVersionId() || entry.language !== language ||
                (message.version !== undefined && message.version !== entry.version))) {
                return listener({ jsonrpc: "2.0", id: message.id, result: null });
            }
            if (entry.range && message.result) {
                const items = message.result.items ?? message.result;
                for (const item of items) {
                    // The bundled client inserts at the cursor for a missing
                    // textEdit. Replace the typed prefix as VS Code does.
                    item.textEdit ??= { range: entry.range, newText: item.insertText ?? item.label };
                    if (item.labelDetails?.description) item.detail = [item.detail, item.labelDetails.description].filter(Boolean).join(" · ");
                }
            }
        }
        listener(message);
    }

    // Register providers after the module is ready. The first didOpen then
    // contains the latest buffer, including edits made during the download.
    worker.addEventListener("message", ({ data }) => {
        if (data.method !== "jvav/ready") return unavailable();
        transport = createTransportToWorker(worker);
        setLanguage(language);
        new MonacoLspClient(client);
    }, { once: true });
    const client = {
        get state() { return transport.state; },
        setListener(callback) {
            listener = callback;
            transport.setListener(callback ? receive : undefined);
        },
        async send(message) {
            if (failed) {
                if (message.id !== undefined) listener({ jsonrpc: "2.0", id: message.id, result: null });
                return;
            }
            if (message.id !== undefined) {
                const { method, params } = message;
                const range = method === "textDocument/completion" ? completionRange(model, params.position) : null;
                pending.set(message.id, { method, version: model.getVersionId(), language, range });
            }
            await transport.send(message);
        }
    };
    return setLanguage;
}

export function createEditor(container, { source, language, onEdit, onCursor, onStatus }) {
    const model = editor.createModel(source.value, "jvav", Uri.parse("file:///main.jvav"));
    model.updateOptions({ tabSize: 4, insertSpaces: true });
    const view = editor.create(container, {
        model, theme: "jvav", ariaLabel: "main.jvav", automaticLayout: true,
        fontFamily: "'JetBrains Mono', SFMono-Regular, Consolas, monospace",
        fontSize: 15, lineHeight: 26, padding: { top: 18, bottom: 18 },
        minimap: { enabled: false }, lineNumbersMinChars: 3, lineDecorationsWidth: 14,
        scrollBeyondLastLine: false, renderLineHighlight: "all", renderLineHighlightOnlyWhenFocus: true,
        overviewRulerLanes: 0, hideCursorInOverviewRuler: true, fixedOverflowWidgets: true,
        scrollbar: { verticalScrollbarSize: 9, horizontalScrollbarSize: 9, useShadows: false },
        wordBasedSuggestions: "off", "semanticHighlighting.enabled": true,
        inlayHints: { enabled: "on", fontSize: 12, padding: true },
        suggest: { showStatusBar: false, preview: false }, suggestFontSize: 14, suggestLineHeight: 23,
        unicodeHighlight: { ambiguousCharacters: false, invisibleCharacters: true },
        links: false
    });
    view.setSelection(Range.fromPositions(model.getPositionAt(source.selectionStart), model.getPositionAt(source.selectionEnd)));
    if (document.activeElement === source) view.focus();
    model.onDidChangeContent(() => onEdit(model.getValue()));
    view.onDidChangeCursorPosition(({ position }) => onCursor(position));
    // Measure the Latin subset used for code before laying out the cursor.
    document.fonts.load("15px 'JetBrains Mono'", "M").then(() => editor.remeasureFonts()).catch(() => {});
    let setLanguage;
    try {
        setLanguage = connectLanguageService(model, language, onStatus);
    } catch (error) {
        console.error("Jvav language service", error);
        onStatus("unavailable");
    }
    return {
        setLanguage,
        position: () => view.getPosition(),
        open(value) {
            view.setValue(value);
            view.setScrollPosition({ scrollLeft: 0, scrollTop: 0 });
        },
        showHints(problems) {
            view.focus();
            view.trigger("keyboard", problems ? "editor.action.marker.next" : "editor.action.triggerSuggest", {});
        }
    };
}
