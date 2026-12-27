const element = id => document.getElementById(id);
const source = element("source");
const run = element("run");
const output = element("output");
const diagnostics = element("diagnostics");
const examples = element("examples");
const hints = element("hints");
const remote = element("remote");
const service = document.body.dataset.compilerService;
element("remote-option").hidden = !service;
remote.checked = false;
const tabs = [element("console-tab"), element("input-tab"), element("module-tab")];
const params = new URL(location.href).searchParams;
// Only a same-origin site can supply a lesson through its own iframe.
// Never interpret query strings or cross-origin messages as source code.
const embed = window.frameElement?.closest("dialog[data-playground]") ? window.frameElement : null;
if (embed) document.body.classList.add("embedded");
const lesson = embed?.dataset.lesson;
const language = params.get("lang") || navigator.language;
let chinese = language.startsWith("zh");
const words = {
    title: ["Jvav Playground", "Jvav 在线编译器"],
    intro: ["Write Jvav. Compile and run WebAssembly in your browser.", "在浏览器里写 Jvav，编译成 WebAssembly，直接运行。"],
    tutorial: ["Tutorial", "语言教程"],
    reference: ["Reference", "参考手册"],
    examples: ["Examples", "示例"],
    run: ["Run", "运行"],
    stop: ["Stop", "停止"],
    save: ["Save source", "保存源码"],
    resetLesson: ["Restore example", "恢复原例"],
    reset: ["Reset example", "重置示例"],
    download: ["Download", "下载"],
    output: ["Output", "输出"],
    input: ["Input", "输入"],
    stdin: ["Standard input for the next run. Include any line breaks your program expects.", "在这里输入程序运行时要读取的内容，按需添加换行。"],
    local: ["Mamba runs locally. Your source stays in this tab.", "Mamba 在本地运行，源码留在当前标签页。"],
    remote: ["Compile on local server", "使用本地服务器编译"],
    sending: ["Run sends source to ", "运行时，源码会发送到 "],
    idle: ["Ready", "就绪"],
    empty: ["Run the program to see its output.", "运行后，在这里查看输出。"],
    emptyModule: ["Run to inspect the compiled WebAssembly module.", "运行后，在这里查看模块的导入和导出。"],
    imports: ["Imports", "导入"],
    exports: ["Exports", "导出"],
    noSymbols: ["No imports or exports.", "这个模块没有导入或导出。"],
    loading: ["Loading Mamba…", "正在加载 Mamba…"],
    compiling: ["Compiling…", "正在编译…"],
    running: ["Running…", "正在运行…"],
    stopped: ["Stopped", "已停止"],
    limit: ["Time limit reached", "已达到时间上限"],
    failed: ["Compilation failed", "编译失败"],
    error: ["Run failed", "运行失败"],
    complete: ["Finished", "运行完成"],
    truncated: ["Output limited to 64 KiB.", "仅显示前 64 KiB 输出。"],
    noOutput: ["Finished without output.", "运行完成，没有输出。"],
    mainArguments: ["main takes arguments. Call it from a host.", "main 需要参数，请从宿主程序调用。"],
    library: ["Module ready. See main.wasm for exports.", "模块已生成。请在 main.wasm 中查看导出。"],
    line: ["Line", "行"],
    column: ["Col", "列"],
    hints: ["Show suggestions", "代码提示"],
    analyzing: ["Loading suggestions…", "正在加载代码提示…"],
    unavailable: ["Suggestions unavailable", "代码提示暂不可用"],
    nextProblem: ["Go to next problem", "跳到下一个问题"],
    unsaved: ["Source changed. Run again to update the module.", "源码已修改，重新运行即可更新模块。"],
    tooLarge: ["The playground accepts up to 256 KiB of source.", "在线编译器最多接受 256 KiB 源码。"],
    engineError: ["The WebAssembly worker could not start.", "无法启动 WebAssembly 工作线程。"]
};

const samples = [
    { id: "hello", title: ["Hello, Jvav!", "Hello, Jvav!"], source: `import std.io

fun main() {
    println("Hello, Jvav!")
}` },
    { id: "pure", title: ["Pure functions", "纯函数"], source: `import std.io

pure fun sum(n: int): int {
    var total = 0
    for (i in 1..n) {
        total += i
    }
    return total
}

fun main() {
    println("1 + … + 10 = ", sum(10))
}` },
    { id: "integers", title: ["Seven bits", "七位整数"], source: `import std.io

fun next(value: ubitint(7)): ubitint(7) {
    return value + 1
}

fun main() {
    println(next(126))
    println(next(127))
}` },
    { id: "recursion", title: ["Recursion", "递归"], source: `import std.io

fun fib(n: int): int {
    if (n < 2) return n
    return fib(n - 1) + fib(n - 2)
}

for (i in 0..<10) {
    println("fib(", i, ") = ", fib(i))
}` },
    { id: "arrays", title: ["Arrays", "数组"], source: `import std.io

fun squares(n: int): int {
    val data = int[](n)
    var total = 0
    var i = 0
    while (i >= 0 && i < data.length) {
        data[i] = i * i
        total += data[i]
        i += 1
    }
    return total
}

println(squares(5))` },
    { id: "math", title: ["Standard library", "标准库"], source: `import std.io
import std.math

fun length(x: double, y: double): double {
    return sqrt(x * x + y * y)
}

println("length = ", length(3.0, 4.0))
println("cos(π) = ", cos(pi))` },
    { id: "exports", title: ["Export a function", "导出函数"], source: `pure fun twice(x: int): int = x * 2

pure fun distance(speed: double, time: double): double {
    return speed * time
}` }
];
if (lesson !== undefined) {
    samples.unshift({ id: "lesson", title: ["Tutorial example", "本节示例"], source: lesson });
    element("reset").dataset.i18n = "resetLesson";
}
const drafts = samples.map(sample => sample.source);
if (embed?.dataset.draft !== undefined) drafts[0] = embed.dataset.draft;
const art = { id: "mandelbrot", title: ["Mandelbrot set", "曼德博集合"] };
let selected = 0;
let compiler, runner, timer, binary, pending, lastResult;
let codeEditor;
let state = "idle";
const translate = key => words[key][Number(chinese)];
const isMac = navigator.platform.startsWith("Mac");

function setState(next) {
    state = next;
    const busy = Boolean(pending);
    run.classList.toggle("busy", busy);
    element("run-label").textContent = translate(busy ? "stop" : "run");
    element("status").textContent = translate(next);
    element("shortcut").textContent = (isMac ? "⌘" : "Ctrl") + " ↵ " + translate(busy ? "stop" : "run");
}

function showOutput() {
    const picture = element("picture");
    picture.hidden = !lastResult?.pixels;
    if (!picture.hidden) {
        const frame = new ImageData(lastResult.pixels, picture.width, picture.height);
        picture.getContext("2d").putImageData(frame, 0, 0);
    }
    let text = lastResult?.stdout ?? "";
    if (lastResult?.result !== undefined && !(lesson !== undefined && selected === 0 && lastResult.result === 0)) {
        text += (text && !text.endsWith("\n") ? "\n" : "") + "main() → " + lastResult.result;
    }
    output.classList.toggle("hint", !text);
    if (text) output.textContent = text;
    else if (state === "idle" || state === "unsaved") output.textContent = translate(state === "idle" ? "empty" : state);
    else if (state === "complete" && picture.hidden) {
        const key = lastResult.entry === "parameters" ? "mainArguments" :
            !lastResult.entry && binary.exports.some(item => item.kind === "function") ? "library" : "noOutput";
        output.textContent = translate(key);
    } else output.textContent = "";
}

function showModule() {
    const symbols = element("symbols");
    symbols.replaceChildren();
    for (const group of ["exports", "imports"]) {
        if (!binary?.[group].length) continue;
        const heading = document.createElement("h2");
        heading.textContent = translate(group);
        const list = document.createElement("pre");
        list.textContent = binary[group].map(symbol => {
            const prefix = symbol.module ? symbol.module + "." : "";
            return prefix + symbol.name + "  ·  " + symbol.kind;
        }).join("\n");
        symbols.append(heading, list);
    }
    element("module-hint").textContent = symbols.childElementCount ? "" : translate(binary ? "noSymbols" : "emptyModule");
    element("size").textContent = binary ? binary.bytes.length.toLocaleString() + " B" : "";
    element("download").disabled = !binary;
}

function localize() {
    document.documentElement.lang = chinese ? "zh-Hans" : "en";
    document.title = translate("title");
    element("stdin").placeholder = translate("stdin");
    document.querySelectorAll("[data-i18n]").forEach(node => {
        node.textContent = translate(node.dataset.i18n);
    });
    const site = (location.pathname.startsWith("/playground/") ? "/" : "https://jvav.heckerpowered.net/") + (chinese ? "zh/" : "");
    element("home").href = site;
    for (const link of ["tutorial", "reference"]) element(link).href = site + link + "/";
    element("language").textContent = chinese ? "English" : "简体中文";
    element("language").lang = chinese ? "en" : "zh-Hans";
    showMode();
    examples.replaceChildren(...samples.map((example, i) => new Option(example.title[Number(chinese)], i)));
    examples.selectedIndex = selected;
    setState(state);
    showOutput();
    showModule();
    position();
}

function showMode() {
    element("privacy").textContent = remote.checked && service ?
        translate("sending") + new URL(service, location.href) : translate("local");
}

function position() {
    if (codeEditor) return showPosition(codeEditor.position());
    const start = source.value.slice(0, source.selectionStart);
    const lineNumber = start.split("\n").length;
    const column = Array.from(start.slice(start.lastIndexOf("\n") + 1)).length + 1;
    showPosition({ lineNumber, column });
}

function showPosition({ lineNumber, column }) {
    element("position").textContent = translate("line") + " " + lineNumber + "  ·  " + translate("column") + " " + column;
}

function hintStatus(status, count) {
    hints.hidden = false;
    hints.dataset.state = status;
    hints.disabled = status === "loading" || status === "unavailable";
    if (count) {
        const error = status === "errors";
        const noun = error ? "error" : "warning";
        hints.textContent = chinese ? count + (error ? " 个错误" : " 个警告") : count + " " + noun + (count === 1 ? "" : "s");
        hints.title = translate("nextProblem") + " (F8)";
    } else {
        hints.textContent = translate(status === "ready" ? "hints" : status === "loading" ? "analyzing" : "unavailable");
        hints.title = status === "ready" ? translate("hints") + " (Ctrl+Space)" : "";
    }
}

function scroll() {
    element("lines").style.transform = "translateY(" + -source.scrollTop + "px)";
    element("highlight").style.transform = "translate(" + -source.scrollLeft + "px," + -source.scrollTop + "px)";
}

function highlight() {
    const text = source.value;
    const count = text.split("\n").length;
    element("lines").textContent = Array.from({ length: count }, (_, i) => i + 1).join("\n");
    const layer = element("highlight");
    layer.replaceChildren();
    // Keep large pastes editable without building thousands of token nodes.
    if (text.length > 64 * 1024) {
        layer.textContent = text + "\n";
        scroll();
        position();
        return;
    }
    // Render tokens as text nodes. Source never becomes executable markup.
    const pattern = /\/\/[^\n]*|\/\*[\s\S]*?\*\/|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'|\b(?:0x[0-9a-fA-F]+|\d+(?:\.\d+)?[fF]?)\b|\b(?:fun|if|else|for|in|var|val|true|false|return|pure|constexpr|consteval|import|namespace|while|as|break|continue|try|catch|throw|null|private|inline|noexcept|extern|int|int8|int16|int32|int64|uint8|uint16|uint32|uint64|usize|bitint|ubitint|float|double|bool|string|byte|char8)\b/g;
    let previous = 0;
    for (const match of text.matchAll(pattern)) {
        const token = match[0];
        const span = document.createElement("span");
        span.className = token.startsWith("/") ? "comment" : /^["']/.test(token) ? "literal" :
            /^\d/.test(token) ? "number" : /^(?:u?int\d*|usize|u?bitint|float|double|bool|string|byte|char8)$/.test(token) ? "type" : "keyword";
        span.textContent = token;
        layer.append(text.slice(previous, match.index), span);
        previous = match.index + token.length;
    }
    layer.append(text.slice(previous) + "\n");
    scroll();
    position();
}

function selectTab(tab) {
    for (const item of tabs) {
        const active = item === tab;
        item.setAttribute("aria-selected", String(active));
        item.tabIndex = active ? 0 : -1;
        element(item.getAttribute("aria-controls")).hidden = !active;
    }
}

function finish(next, message = "") {
    clearTimeout(timer);
    runner?.terminate();
    runner = pending = null;
    if (message) diagnostics.textContent += message;
    setState(next);
    showOutput();
}

function stop(next = "stopped") {
    if (!runner && pending) {
        compiler?.terminate();
        compiler = null;
    }
    finish(next);
}

function clear(next) {
    if (pending) stop();
    binary = lastResult = null;
    diagnostics.textContent = "";
    setState(next);
    showModule();
    showOutput();
}

function startWorker() {
    const worker = new Worker(new URL("./worker.mjs", import.meta.url), { type: "module" });
    worker.onerror = event => {
        if (worker !== runner && worker !== compiler) return;
        if (worker === compiler) compiler = null;
        worker.terminate();
        finish("error", event.message || translate("engineError"));
    };
    worker.onmessage = event => {
        if (!pending || (worker !== runner && worker !== compiler)) return;
        const data = event.data;
        if (data.phase === "ready") setState("compiling");
        if (data.phase === "diagnostics") finish("failed", data.diagnostics);
        if (data.phase === "error") {
            if (worker === compiler) {
                compiler.terminate();
                compiler = null;
            }
            finish("error", data.message);
        }
        if (data.phase === "compiled") {
            clearTimeout(timer);
            binary = data;
            diagnostics.textContent = data.diagnostics;
            showModule();
            setState("running");
            try {
                runner = startWorker();
                runner.postMessage({ bytes: data.bytes, input: element("stdin").value, render: samples[selected] === art });
                timer = setTimeout(() => stop("limit"), 5000);
            } catch (error) {
                finish("error", error.message);
            }
        }
        if (data.phase === "finished") {
            lastResult = data;
            if (data.truncated) diagnostics.textContent += translate("truncated") + "\n";
            finish(data.error ? "error" : "complete", data.error);
        }
    };
    return worker;
}

function runOrStop() {
    if (pending) return stop();
    clear("idle");
    selectTab(tabs[0]);
    if (new Blob([source.value]).size > 256 * 1024) return finish("failed", translate("tooLarge"));
    pending = { source: source.value, language: chinese ? "zh" : "en", service: remote.checked ? service : null };
    setState(compiler || pending.service ? "compiling" : "loading");
    showOutput();
    try {
        compiler ??= startWorker();
        compiler.postMessage(pending);
        timer = setTimeout(() => stop("limit"), 60000);
    } catch (error) {
        finish("error", error.message);
    }
}

function save(name, blob) {
    const link = document.createElement("a");
    link.href = URL.createObjectURL(blob);
    link.download = name;
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 30000);
}

function openExample(index) {
    selected = index;
    examples.selectedIndex = index;
    source.value = drafts[index];
    if (codeEditor) {
        codeEditor.open(drafts[index]);
        position();
    } else {
        source.setSelectionRange(0, 0);
        source.scrollTop = source.scrollLeft = 0;
        highlight();
    }
    clear("idle");
    selectTab(tabs[0]);
}

function editSource(value) {
    drafts[selected] = value;
    if (lesson !== undefined && selected === 0) embed.dataset.draft = value;
    if (codeEditor) source.value = value;
    if (state !== "unsaved") clear("unsaved");
    if (!codeEditor) highlight();
}

source.addEventListener("input", () => editSource(source.value));
source.addEventListener("scroll", scroll);
for (const event of ["select", "keyup", "click", "selectionchange"]) source.addEventListener(event, position);
document.addEventListener("keydown", event => {
    if ((event.ctrlKey || event.metaKey) && event.key === "Enter") {
        event.preventDefault();
        event.stopPropagation();
        if (!event.repeat) runOrStop();
    }
}, true);
hints.addEventListener("click", () => codeEditor?.showHints(hints.dataset.state !== "ready"));
examples.addEventListener("change", () => {
    openExample(examples.selectedIndex);
    if (lesson !== undefined) element("reset").textContent = translate(selected === 0 ? "resetLesson" : "reset");
    if (embed) return;
    const url = new URL(location.href);
    url.searchParams.set("example", samples[selected].id);
    history.replaceState(null, "", url);
});
remote.addEventListener("change", () => {
    if (pending) stop();
    showMode();
});
element("reset").addEventListener("click", () => {
    drafts[selected] = samples[selected].source;
    if (lesson !== undefined && selected === 0) delete embed.dataset.draft;
    openExample(selected);
});
element("language").addEventListener("click", () => {
    chinese = !chinese;
    const url = new URL(location.href);
    url.searchParams.set("lang", chinese ? "zh" : "en");
    history.replaceState(null, "", url);
    localize();
    codeEditor?.setLanguage?.(chinese ? "zh" : "en");
    if (hints.dataset.state === "unavailable") hintStatus("unavailable");
});
run.addEventListener("click", runOrStop);
element("download").addEventListener("click", () => save("main.wasm", new Blob([binary.bytes], { type: "application/wasm" })));
element("save").addEventListener("click", () => save("main.jvav", new Blob([source.value], { type: "text/plain;charset=utf-8" })));
for (const tab of tabs) {
    tab.addEventListener("click", () => selectTab(tab));
    tab.addEventListener("keydown", event => {
        if (event.key !== "ArrowLeft" && event.key !== "ArrowRight") return;
        const next = tabs[(tabs.indexOf(tab) + (event.key === "ArrowLeft" ? -1 : 1) + tabs.length) % tabs.length];
        selectTab(next);
        next.focus();
    });
}
// Links can name a bundled example. Never run source supplied in a URL.
const initial = lesson !== undefined ? "lesson" : params.get("example");
localize();
openExample(Math.max(0, samples.findIndex(sample => sample.id === initial)));

if (embed) {
    embed.dispatchEvent(new Event("playground-ready"));
    document.addEventListener("keydown", event => {
        if (event.key === "Escape" && !event.defaultPrevented) embed.closest("dialog").close();
    });
    if (lesson !== undefined) runOrStop();
}

// Keep the plain editor usable during loading, including any in-progress edits.
const container = element("monaco");
hintStatus("loading");
import("./monaco.mjs").then(({ createEditor }) => {
    container.hidden = false;
    codeEditor = createEditor(container, {
        source, language: chinese ? "zh" : "en",
        onEdit: editSource, onCursor: showPosition, onStatus: hintStatus
    });
    source.closest(".code-area").hidden = true;
    position();
}).catch(error => {
    console.error("Jvav editor", error);
    container.hidden = true;
    hintStatus("unavailable");
});

// The example and the editable source have a single definition in the repository.
fetch("./mandelbrot.jvav").then(async response => {
    if (!response.ok) return;
    art.source = (await response.text()).trimEnd();
    drafts.push(art.source);
    samples.push(art);
    examples.add(new Option(art.title[Number(chinese)], samples.length - 1));
    if (initial === art.id && selected === 0 && state === "idle" && !pending && !remote.checked) {
        openExample(samples.length - 1);
        runOrStop();
    }
}).catch(() => {});
