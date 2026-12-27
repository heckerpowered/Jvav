if (document.querySelector(".guide article")) {
  import(new URL("../playground.js", document.currentScript.src).href);
}

(() => {
  const contents = document.querySelector('.contents');
  if (!contents) return;
  const current = contents.querySelector('[aria-current="page"]');
  const mobile = matchMedia('(max-width: 850px)');

  // Older bookmarks pointed to sections on the first page.
  if (current.dataset.lesson === 'kdj') {
    function followBookmark() {
      const slug = location.hash.slice(1);
      if (!slug || slug === 'kdj') return;
      const lesson = Array.from(contents.querySelectorAll('[data-lesson]')).find(link => link.dataset.lesson === slug);
      const library = new Set('imports strings format search-text fields ascii unicode utf8 encoding wide uuid scan report buffers stream-lines flush scatter logging terminal paths files directories mapped compression stream-gzip zip transfer collections maps ordered sets lists deque priority bitset sequence windows grouping collect fold bounds remove prefix merging numbers division bits random complex pairs curry traits bytes allocation arena representation pages json json-tree binary frames time stopwatch dates zones generators queue timeouts racing task-group async-sequence threads pool parallel locks atomic shared-views arguments process waiting signals libraries urls http-server http-client network-json addresses dns-packet tcp udp websocket digests auth signatures selection testing build-images images linking platform system-status interrupts stack-code shaders'.split(' '));
      if (!lesson && !library.has(slug)) return;
      const destination = new URL(lesson ? lesson.href : slug + '/index.html', location.href);
      destination.search = location.search;
      location.replace(destination.href);
    }
    followBookmark();
    window.addEventListener('hashchange', followBookmark);
  }

  function revealLesson() {
    if (!contents.open) return;
    const item = current.getBoundingClientRect();
    const panel = contents.getBoundingClientRect();
    if (item.bottom > panel.bottom || item.top < panel.top) {
      contents.scrollTop += item.top - panel.top - panel.height / 2;
    }
  }

  function adaptContents() {
    contents.open = !mobile.matches;
    revealLesson();
  }
  contents.addEventListener('toggle', revealLesson);
  mobile.addEventListener('change', adaptContents);
  adaptContents();
})();

(() => {
  const translations = {
    en: {
      openNavigation: "Open navigation",
      closeNavigation: "Close navigation",
      copied: "Copied",
      copiedLabel: "Code copied",
      selected: "Selected",
      selectedLabel: "Code selected. Use your browser to copy it.",
    },
    zh: {
      openNavigation: "打开导航",
      closeNavigation: "关闭导航",
      copied: "已复制",
      copiedLabel: "代码已复制",
      selected: "已选中",
      selectedLabel: "代码已选中，可使用浏览器复制",
    }
  };
  const text = translations[document.documentElement.lang.startsWith("zh") ? "zh" : "en"];
  const languagePicker = document.querySelector(".language-picker");
  if (languagePicker) {
    function updateLanguageLinks() {
      for (const link of languageLinks) {
        const destination = new URL(link.href);
        if (!document.getElementById('query')) destination.search = window.location.search;
        destination.hash = window.location.hash;
        link.href = destination.href;
      }
    }
    const languageLinks = languagePicker.querySelectorAll("a[hreflang]");
    languagePicker.addEventListener("toggle", updateLanguageLinks);
    window.addEventListener("hashchange", updateLanguageLinks);
    document.addEventListener("click", (event) => {
      if (!languagePicker.contains(event.target)) languagePicker.open = false;
    });
    document.addEventListener("keydown", (event) => {
      if (event.key !== "Escape" || !languagePicker.open) return;
      languagePicker.open = false;
      languagePicker.querySelector("summary").focus();
    });
    updateLanguageLinks();
  }

  // Site navigation.
  const navigationToggle = document.querySelector(".menu-toggle");
  const navigationLinks = document.querySelector("#navigation-links");
  function setNavigationOpen(open) {
    navigationToggle.setAttribute("aria-expanded", String(open));
    navigationToggle.setAttribute("aria-label", open ? text.closeNavigation : text.openNavigation);
    navigationLinks.classList.toggle("is-open", open);
  }
  navigationToggle.addEventListener("click", () => {
    setNavigationOpen(navigationToggle.getAttribute("aria-expanded") !== "true");
  });
  navigationLinks.addEventListener("click", (event) => {
    if (event.target.closest("a")) setNavigationOpen(false);
  });
  document.addEventListener("keydown", (event) => {
    if (event.key !== "Escape" || navigationToggle.getAttribute("aria-expanded") !== "true") return;
    setNavigationOpen(false);
    navigationToggle.focus();
  });
  document.documentElement.classList.add("has-js");

  // Copy only the source, leaving the expected output in place.
  for (const button of document.querySelectorAll("[data-copy]")) {
    const source = document.getElementById(button.dataset.copy);
    const label = button.querySelector("span");
    const originalText = label.textContent;
    const originalLabel = button.getAttribute("aria-label");
    let reset;
    button.hidden = false;
    button.addEventListener("click", async () => {
      try {
        await navigator.clipboard.writeText(source.textContent);
        label.textContent = text.copied;
        button.setAttribute("aria-label", text.copiedLabel);
      } catch {
        const selection = window.getSelection();
        const range = document.createRange();
        range.selectNodeContents(source);
        selection.removeAllRanges();
        selection.addRange(range);
        label.textContent = text.selected;
        button.setAttribute("aria-label", text.selectedLabel);
      }
      clearTimeout(reset);
      reset = setTimeout(() => {
        label.textContent = originalText;
        button.setAttribute("aria-label", originalLabel);
      }, 2500);
    });
  }
})();

(() => {
  const input = document.getElementById('api-filter');
  if (!input) return;

  const groups = Array.from(document.querySelectorAll('.api-group'));
  const status = document.getElementById('api-status');
  const zh = document.documentElement.lang.startsWith('zh');

  function filterTopics() {
    const query = input.value.trim().toLowerCase().replace(/\(\)$/, '');
    const words = query.split(/\s+/);
    let count = 0;
    for (const group of groups) {
      const before = count;
      for (const row of group.querySelectorAll('li')) {
        const text = (row.textContent + ' ' + row.dataset.keywords).toLowerCase();
        row.hidden = !words.every(word => text.includes(word));
        if (!row.hidden) count++;
      }
      group.hidden = before === count;
    }
    if (!count) {
      status.textContent = zh ? '没有匹配的示例。试试更短的函数名或模块名。' : 'No examples found. Try part of a function or module name.';
    } else {
      status.textContent = zh ? '共 ' + count + ' 节' : count + (count === 1 ? ' lesson' : ' lessons');
    }
  }

  input.closest('label').hidden = false;
  input.addEventListener('input', filterTopics);
  window.addEventListener('pageshow', filterTopics);
  filterTopics();
})();
