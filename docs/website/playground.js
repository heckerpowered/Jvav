// Load the full editor only on request. Closing it also releases both Wasm workers.
const zh = document.documentElement.lang.startsWith("zh");
const title = zh ? "Jvav 在线编译器" : "Jvav Playground";
const canEmbed = typeof HTMLDialogElement !== "undefined" && typeof HTMLDialogElement.prototype.showModal === "function";
const drafts = new Map();
const playground = new URL("./playground/", import.meta.url);
playground.searchParams.set("lang", zh ? "zh" : "en");

function openEditor(url, code) {
  const dialog = document.createElement("dialog");
  dialog.dataset.playground = "";
  dialog.setAttribute("aria-label", title);
  const bar = document.createElement("div");
  const heading = document.createElement("strong");
  heading.textContent = code ? document.querySelector("article h1").textContent : title;
  const close = document.createElement("button");
  close.type = "button";
  close.ariaLabel = zh ? "关闭编辑器" : "Close editor";
  close.textContent = "×";
  close.onclick = () => dialog.close();
  bar.append(heading, close);

  const frame = document.createElement("iframe");
  frame.title = title;
  if (code) {
    const dependency = code.dataset.dependency && document.getElementById(code.dataset.dependency);
    frame.dataset.lesson = dependency
      ? code.textContent + "\n// file: " + dependency.parentElement.getAttribute("aria-label").split("/").pop() + "\n" + dependency.textContent
      : code.textContent;
    if (drafts.has(code.id)) frame.dataset.draft = drafts.get(code.id);
  }
  const loading = document.createElement("p");
  loading.role = "status";
  loading.textContent = zh ? "正在打开编辑器…" : "Opening the editor…";
  frame.addEventListener("playground-ready", () => loading.remove(), { once: true });
  frame.addEventListener("load", () => {
    if (!loading.isConnected) return;
    const link = document.createElement("a");
    link.href = url;
    link.textContent = zh ? "在独立页面打开在线编译器 ↗" : "Open the playground in a separate page ↗";
    loading.replaceChildren(link);
  });
  frame.src = url;
  dialog.append(bar, loading, frame);
  document.body.append(dialog);
  dialog.addEventListener("close", () => {
    if (code) {
      if (frame.dataset.draft === undefined) drafts.delete(code.id);
      else drafts.set(code.id, frame.dataset.draft);
    }
    dialog.remove();
  }, { once: true });
  dialog.showModal();
  close.focus();
}

const guide = document.querySelector(".guide article");
if (guide) {
  const navigation = document.querySelector("#navigation-links");
  const link = document.createElement("a");
  link.href = playground;
  link.dataset.play = "";
  link.textContent = zh ? "在线试用" : "Playground";
  navigation?.lastElementChild?.before(link);
  // Run complete examples with matching output, or a successful exit for the silent race.
  const runnable = new Set([
    "src-access", "src-addresses-1", "src-allocation-1", "src-arena-1", "src-ascii-1",
    "src-async-1", "src-async-sequence-1", "src-atomic-1", "src-binary-1", "src-bindings",
    "src-bits-1", "src-bitset-1", "src-bounds-1", "src-buffers-1", "src-bytes-1",
    "src-casts-1", "src-closures", "src-collect-1", "src-collections", "src-compile",
    "src-complex-1", "src-composition-1", "src-compression-1", "src-concepts-1", "src-conditions",
    "src-constructors-1", "src-contracts-1", "src-curry-1", "src-dates-1", "src-deque-1",
    "src-distinct-1", "src-division-1", "src-editor-3", "src-effects", "src-encoding-1",
    "src-escape-1", "src-evaluation-1", "src-fields-1", "src-flush-1", "src-fold-1",
    "src-format", "src-frames-1", "src-functions", "src-generators-1", "src-generics",
    "src-grouping-1", "src-hello", "src-interfaces-1", "src-json-1", "src-json-tree-1",
    "src-lifetime-1", "src-lists-1", "src-logging-1", "src-loops", "src-maps-1",
    "src-match", "src-merging-1", "src-methods-1", "src-namespaces-6", "src-numbers-1",
    "src-optional-1", "src-ordered-1", "src-overloads-1", "src-packages-7", "src-packs-1",
    "src-pairs-1", "src-paths-1", "src-patterns-1", "src-prefix-1", "src-priority-1",
    "src-properties-1", "src-queue-1", "src-racing-1", "src-random-1", "src-ranges",
    "src-reflection-1", "src-remove-1", "src-report", "src-representation-1", "src-scan",
    "src-search-text-1", "src-sequence-1", "src-sets-1", "src-shared", "src-span",
    "src-stopwatch-1", "src-stream-gzip-1", "src-stream-lines-1", "src-strings-1", "src-task-group-1",
    "src-time-1", "src-timeouts-1", "src-traits-1", "src-unicode-1", "src-urls-1",
    "src-utf8-1", "src-uuid-1", "src-views", "src-wide-1", "src-width",
    "src-windows-1", "src-zip-1", "src-zones-1",
  ]);
  for (const copy of guide.querySelectorAll("[data-copy]")) {
    const code = document.getElementById(copy.dataset.copy);
    if (!canEmbed || !code || !runnable.has(code.id)) continue;
    const run = document.createElement("button");
    run.type = "button";
    run.className = "run-example";
    run.textContent = zh ? "运行" : "Run";
    run.title = zh ? "在浏览器里编辑和运行" : "Edit and run in your browser";
    run.onclick = () => openEditor(playground, code);
    copy.before(run);
  }
}

for (const link of document.querySelectorAll("a[data-play]")) {
  link.addEventListener("click", event => {
    if (event.ctrlKey || event.metaKey || event.shiftKey || event.altKey || event.button || !canEmbed) return;
    event.preventDefault();
    openEditor(link.href);
  });
}
