(() => {
  const zh = document.documentElement.lang.startsWith('zh');
  const text = (en, cn) => zh ? cn : en;
  const input = document.querySelector('#query');
  const target = document.querySelector('#target');
  const moduleSelect = document.querySelector('#namespace');
  const results = document.querySelector('#results');
  const status = document.querySelector('#matches');
  const outline = document.querySelector('#outline');
  const sidebar = document.querySelector('.ref-index');
  const filters = document.querySelector('#filters');
  const toggle = document.querySelector('#filter-toggle');
  const reset = document.querySelector('#reset-search');
  const modules = new Map();
  const modulesWithVariants = new Set();
  const symbols = new Map();
  const labels = new Set();
  const home = text('Reference', '参考手册');
  const params = new URLSearchParams(location.search);

  function element(tag, content, style) {
    const node = document.createElement(tag);
    node.textContent = content;
    if (style) node.className = style;
    return node;
  }

  function indexLibrary(library) {
    for (const [module, rows] of Object.entries(library)) {
      moduleSelect.add(new Option(module, module));
      const entries = new Map();
      modules.set(module, entries);
      if (rows.some(row => row[6] !== rows[0][6])) modulesWithVariants.add(module);
      // Overloads share a link. Each retains its own target, documentation and source.
      for (const [name, kind, signature, english, file, line, platform, chinese] of rows) {
        if (!entries.has(name)) {
          const key = module + '.' + name;
          const group = {name, kind, module, key, lower: key.toLowerCase(), entries: [], members: []};
          entries.set(name, group);
          symbols.set(key, group);
        }
        if (platform) labels.add(platform);
        const doc = zh ? (chinese || '') : english;
        entries.get(name).entries.push({signature, doc, file, line, platform, english, chinese});
      }
    }
    for (const label of Array.from(labels).sort()) target.add(new Option(label, label));

    // Only attach a qualified member when its declaring type is in the same module.
    for (const entries of modules.values()) {
      for (const group of entries.values()) {
        const dot = group.name.lastIndexOf('.');
        if (dot < 0) continue;
        group.owner = entries.get(group.name.slice(0, dot));
        if (group.owner) group.owner.members.push(group);
      }
    }
  }

  // The draft and topic index are usable without downloading the declaration catalog.
  let catalog;
  function loadCatalog() {
    if (!catalog) {
      catalog = new Promise((resolve, reject) => {
        const script = document.createElement('script');
        script.src = new URL('library.js', scriptUrl).href;
        script.onload = () => window.jvavLibrary ? resolve(window.jvavLibrary) : reject();
        script.onerror = reject;
        document.head.append(script);
      }).then(indexLibrary).catch(() => {
        catalog = undefined;
        status.className = '';
        status.textContent = text('Could not load library declarations. Reload to retry.', '标准库声明加载失败，请刷新重试。');
      });
    }
    return catalog;
  }
  const scriptUrl = document.currentScript.src;

  function addComment(parent, comment) {
    for (const paragraph of comment.split('\n\n')) {
      if (!paragraph) continue;
      const p = document.createElement('p');
      for (const part of paragraph.split(/(`[^`]+`|\*\*[^*]+\*\*)/)) {
        if (part.startsWith('`') && part.length > 1) p.append(element('code', part.slice(1, -1)));
        else if (part.startsWith('**')) p.append(element('strong', part.slice(2, -2)));
        else p.append(part);
      }
      parent.append(p);
    }
  }

  // Editorial headings and examples. Membership and links come from the generated index.
  const topics = [
    ['collections', text('Collections and algorithms', '集合与算法'), [
      ['collections', text('Containers', '容器'), 'vector list deque hash_map set'],
      ['collections.sequence', text('Sequences', '序列'), 'range sequence.map sequence.filter sequence.fold'],
      ['algorithm', text('Algorithms', '算法'), 'sort find lower_bound merge']
    ]],
    ['text', text('Text and formatting', '文本与格式化'), [
      ['text', text('String operations', '字符串操作'), 'find split trim replace join'],
      ['text.unicode', text('Unicode', 'Unicode 文本'), 'graphemes normalize'],
      ['text.encoding', text('Encoding', '编码转换'), 'base64 hex_encoding encode_utf16'],
      ['format', text('Number formatting', '数值格式化'), 'decimal hexadecimal binary']
    ]],
    ['io', text('Input, output and files', '输入输出与文件'), [
      ['io', text('Reading and writing', '读写与输出'), 'println scan_checked build_string'],
      ['io.buffer', text('Buffers', '缓冲区'), 'memory_buffer buffered_output'],
      ['io.filesystem', text('Paths and files', '路径与文件'), 'path file directory mapped_file'],
      ['io.archive', text('Archives', '归档'), 'zip_archive'],
      ['serialization', text('Serialization', '序列化'), 'record_reader decode_limits'],
      ['serialization.json', 'JSON', 'json json_reader json_value']
    ]],
    ['values', text('Numbers and time', '数值与时间'), [
      ['math', text('Arithmetic', '算术运算'), 'abs coerce_at_least coerce_at_most coerce_in ceil_div gcd'],
      ['math.random', text('Random numbers', '随机数'), 'random_engine pcg32 xoshiro256ss random_source'],
      ['math.random.system', text('System randomness', '系统随机源'), 'make_random_engine random_seed system_random'],
      ['math.complex', text('Complex numbers', '复数'), 'complex norm'],
      ['time', text('Clocks and calendars', '时钟与日历'), 'duration instant calendar_date']
    ]],
    ['utility', text('Types and memory', '类型与内存'), [
      ['utility', text('Utilities', '通用工具'), 'pair exchange make_cell'],
      ['functional', text('Functions', '函数'), 'curry'],
      ['type_traits', text('Type traits', '类型特征'), 'is_same is_integer underlying_type'],
      ['meta', text('Metaprogramming', '元编程'), 'pack_size type_index value_sum'],
      ['memory', text('Memory access', '内存访问'), 'span copy_bytes bit_cast'],
      ['memory.allocator', text('Allocators', '分配器'), 'allocator linear_allocator']
    ]],
    ['concurrency', text('Concurrency', '并发与异步'), [
      ['concurrency.async', text('Async tasks', '异步任务'), 'awaitable async_queue when_all sleep'],
      ['concurrency.thread', text('Threads', '线程'), 'thread thread_pool as_parallel'],
      ['concurrency.sync', text('Synchronization', '同步'), 'mutex protected_value lock_guard'],
      ['concurrency.atomic', text('Atomics', '原子操作'), 'atomic memory_order']
    ]],
    ['network', text('Networking and cryptography', '网络与密码学'), [
      ['network', text('HTTP and addresses', 'HTTP 与地址'), 'http http_client ip_address'],
      ['network.tcp', 'TCP', 'tcp_connect tcp_listen'],
      ['network.udp', 'UDP', 'udp_socket'],
      ['network.websocket', 'WebSocket', 'websocket'],
      ['cryptography', text('Cryptography', '密码学'), 'sha256 aes_gcm ed25519']
    ]],
    ['build', text('Projects and tools', '项目与工具'), [
      ['testing', text('Testing', '测试'), 'test assert_equals timeout'],
      ['build', text('Builds', '构建'), 'project build_context executable'],
      ['image', text('Disk images', '磁盘镜像'), 'image_buffer'],
      ['link', text('Linking', '链接'), 'symbol_address']
    ]],
    ['platform', text('Systems and platforms', '系统与平台'), [
      ['system', text('Environment', '运行环境'), 'environment stdin stdout'],
      ['system.process', text('Processes', '进程'), 'process'],
      ['intrinsic', text('Instructions', '指令与架构'), 'architecture thread_fence'],
      ['runtime', text('Runtime', '运行时'), 'fastfail'],
      ['vulkan', text('Shaders', '着色器'), 'vertex_position shader_input']
    ]]
  ];

  function link(label, href, style) {
    const a = element('a', label, style);
    a.href = href;
    return a;
  }

  function moduleLink(name) {
    return link(name, '?module=' + encodeURIComponent(name), 'identifier');
  }

  function symbolLink(group, label = group.name) {
    return link(label, '?symbol=' + encodeURIComponent(group.key), 'identifier');
  }

  function section(label, id) {
    const section = element('section', '');
    section.id = id;
    section.append(element('h2', label));
    results.append(section);
    outline.append(link(label, '#' + id));
    return section;
  }

  function heading(label, code = false) {
    document.title = label === 'Jvav ' + home ? label : label + ' — Jvav ' + home;
    results.append(element('h1', label, code ? 'code-title' : ''));
  }

  function crumbs(...parents) {
    const nav = element('nav', '', 'crumbs');
    nav.setAttribute('aria-label', text('Location', '当前位置'));
    nav.append(link(home, 'index.html'));
    for (const parent of parents) nav.append(' / ', parent);
    results.append(nav);
  }

  function moduleList(names) {
    const list = element('div', '', 'module-list');
    for (const name of names) list.append(moduleLink(name));
    return list;
  }

  function moreModules(parent, names, label) {
    if (!names.length) return;
    const details = element('details', '', 'submodules');
    details.append(element('summary', label + ' (' + names.length + ')'), moduleList(names));
    parent.append(details);
  }

  const chapters = window.jvavRules;
  const clauses = new Map();
  const issues = new Map();
  // PDF page numbers belong to the archived editions, independently of the editable draft.
  const archive = zh ? [
    ["1 如何阅读本草案", 4],
    ["2 程序与文件", 5],
    ["3 词法结构", 9],
    ["4 字面量", 11],
    ["5 绑定与类型", 13],
    ["6 函数与调用", 17],
    ["7 运算符与求值", 57],
    ["8 语句与控制流", 65],
    ["9 外部函数", 73],
    ["10 存储、访问与文本", 80],
    ["11 纯度与异常", 97],
    ["12 约定与计算", 111],
    ["13 文本与格式化", 148],
    ["14 内存、终止与顺序", 154],
    ["15 流与设备", 165],
    ["16 目标与指令接口", 322],
    ["17 补充资料", 341],
    ["18 并发内存模型", 531],
    ["19 状态转移", 538],
    ["20 状态转移的输入状态", 539],
    ["21 状态转移的组合", 540],
    ["22 延迟转移", 541],
    ["23 上下文形参", 542],
    ["24 值的表示", 543],
    ["25 目标架构", 544],
    ["26 声明语法", 557],
    ["27 表达式语法", 566],
    ["28 语言的未决问题", 569],
    ["29 状态与生存期问题", 570],
    ["30 接口与执行", 571],
    ["31 修订历史", 572]
  ] : [
    ["1 Reading the draft", 4],
    ["2 Programs and files", 6],
    ["3 Lexical structure", 11],
    ["4 Literals", 13],
    ["5 Bindings and types", 15],
    ["6 Functions and calls", 20],
    ["7 Operators and evaluation", 62],
    ["8 Statements and control flow", 71],
    ["9 Foreign functions", 79],
    ["10 Storage, access and text", 88],
    ["11 Purity and exceptions", 109],
    ["12 Conventions and computation", 125],
    ["13 Text and formatting", 162],
    ["14 Memory, termination and ordering", 168],
    ["15 Streams and devices", 180],
    ["16 Targets and instruction interfaces", 340],
    ["17 Supplementary material", 360],
    ["18 Concurrent memory model", 540],
    ["19 Transitions", 548],
    ["20 Transition input state", 549],
    ["21 Transition composition", 550],
    ["22 Deferred transitions", 551],
    ["23 Context parameters", 552],
    ["24 Value representation", 553],
    ["25 Target architectures", 554],
    ["26 Declaration syntax", 568],
    ["27 Expression syntax", 577],
    ["28 Open language issues", 580],
    ["29 State and lifetime issues", 581],
    ["30 Interfaces and execution", 582],
    ["31 Revision history", 583]
  ];
  const pdf = zh ? '../../documents/J0001R1-zh-CN.pdf' : '../documents/J0001R1.pdf';
  const groups = [
    [1, 1, text('Reading the draft', '阅读指南')],
    [2, 11, text('Language', '语言规则')],
    [12, 17, text('Standard library', '标准库')],
    [18, 25, text('Proposals', '设计提案')],
    [26, 27, text('Grammar', '语法')],
    [28, 30, text('Open issues', '未决问题')],
    [31, 31, text('Revision history', '修订历史')]
  ];
  const chapterGroup = n => groups.find(([first, last]) => n >= first && n <= last);
  for (const [i, chapter] of chapters.entries()) {
    chapter.number = i + 1;
    for (const [j, clause] of chapter.clauses.entries()) {
      clause.chapter = chapter;
      clause.number = chapter.number + '.' + (j + 1);
      clauses.set(clause.key, clause);
      for (const issue of clause.issues) issues.set(issue, clause);
    }
  }

  const language = text('Language', '语言');
  const library = text('Standard library', '标准库');
  const specification = text('Specification and drafts', '规范与草案');
  const subjects = [
    ['basics', text('Program structure', '程序结构与词法'), 'basic.scope basic intro.translation basic.namespace basic.import lex.source lex lex.comment lex.syntax lex.literal lex.float lex.string'],
    ['types', text('Bindings and types', '绑定与类型'), 'stmt.decl types.integer types.named types.general stmt.block dcl.enum types.object types.identity'],
    ['expressions', text('Expressions and operators', '表达式与运算符'), 'expr.general expr.eval expr.operator expr.compare expr.conversion expr.subscript expr.deref expr.integer expr.cast expr.bits expr.assign expr.array except.optional'],
    ['control', text('Control flow', '控制流'), 'stmt.selection expr.control stmt.iteration expr.loop stmt.jump stmt.async stmt.yield'],
    ['functions', text('Functions and calls', '函数与调用'), 'expr.call expr.args expr.name expr.method expr.struct types.function expr.indirect expr.overload expr.closure expr.capture expr.extension expr.pure expr.constant expr.inline expr.constant.time expr.constant.flow'],
    ['objects', text('Classes and structures', '类与结构体'), 'storage.handle temp.class storage.construct class.access class.friend class.dispatch class.override class.variance storage.properties access.dtor'],
    ['generics', text('Generics and reflection', '泛型与反射'), 'temp.decl temp.deduct temp.spec temp.order temp.constraints temp.interface temp.dynamic temp.inst temp.if temp.value temp.struct temp.pack temp.for temp.reflect temp.annotation temp.annotation.query temp.fold'],
    ['access', text('References and lifetimes', '引用与生存期'), 'types types.access access.view access.mut access.param access.param.mut access.source access.owner access.copy access.move'],
    ['storage', text('Storage and layout', '存储与布局'), 'storage.layout storage.array storage.bits storage.union storage.access storage.safety storage.assume text.units text.borrow text.ops'],
    ['effects', text('Purity and contracts', '纯度与契约'), 'effect.pure effect.general effect.local effect.analysis effect.checking effect.private effect.boundary effect.limits effect.return effect.contract effect.inference effect.facts effect.safety'],
    ['exceptions', text('Exceptions', '异常处理'), 'except.throw except.infer expr.noexcept except.handle'],
    ['native', text('Native code and interop', '原生代码与互操作'), 'platform.ffi platform.import platform.dynamic platform.abi lib.native lib.assembly']
  ].map(([id, title, keys]) => ({id, title, entries: keys.split(' ').map(key => clauses.get(key)).filter(Boolean)}));

  const keywords = {
    'stmt.decl': 'var val', 'basic.import': 'import', 'basic.namespace': 'namespace', 'lex.source': 'keywords 关键字 关键词',
    'types.integer': 'bitint ubitint int uint', 'expr.general': 'operators precedence 运算符优先级',
    'except.optional': '?: !! ?. null try? optional elvis 空值合并 空指针', 'storage.access': 'T* pointers 裸指针 uintptr volatile',
    'expr.deref': '* & -> 解引用', 'storage.safety': 'unsafe', 'expr.cast': 'as as? is !is', 'stmt.selection': 'if match else',
    'stmt.iteration': 'for while do', 'stmt.jump': 'return break continue', 'expr.call': 'fun',
    'effect.pure': 'pure', 'except.throw': 'throw', 'except.handle': 'try catch', 'stmt.async': 'await async',
    'temp.decl': 'template templates 泛型 模板', 'expr.constant': 'constexpr consteval', 'access.mut': 'mut',
    'access.view': 'view', 'types': 'ref', 'storage.handle': 'struct', 'temp.class': 'class', 'temp.interface': 'interface',
    'lib.native': 'native 汇编', 'platform.import': 'import C C++ cpp 互操作', 'trans.input': 'transition', 'defer.general': 'defer'
  };
  const related = {
    'stmt.decl': 'bindings', 'types.integer': 'width', 'types.named': 'distinct', 'basic.import': 'namespaces',
    'dcl.enum': 'match', 'expr.call': 'functions', 'expr.args': 'functions', 'expr.method': 'methods',
    'expr.closure': 'closures', 'expr.overload': 'overloads', 'except.optional': 'optional', 'stmt.iteration': 'loops',
    'stmt.selection': 'conditions', 'stmt.async': 'async', 'effect.pure': 'effects', 'except.infer': 'effects',
    'effect.contract': 'contracts', 'expr.cast': 'casts', 'storage.construct': 'constructors', 'storage.layout': 'layout',
    'storage.safety': 'mini-os-kernel', 'storage.access': 'mini-os', 'temp.decl': 'generics', 'temp.reflect': 'reflection',
    'temp.constraints': 'concepts', 'access.move': 'lifetime', 'access.dtor': 'lifetime', 'lib.span': 'span',
    'lib.native': 'native', 'platform.ffi': 'cinterop', 'lib.build': 'build-images', 'trans.input': 'proposals'
  };
  const contracts = {
    'std.concurrency.coroutine':'lib.coroutine lib.generator', 'std.build.link':'lib.build.link',
    'std.collections':'lib.iterable', 'std.collections.sequence':'lib.iterable', 'std.text':'lib.search',
    'std.format':'lib.format', 'std.io':'lib.stream lib.transfer lib.print',
    'std.math':'lib.numbers', 'std.math.bit':'lib.bits', 'std.memory':'lib.span lib.bytes storage.safety',
    'std.memory.allocator':'lib.allocator', 'std.type_traits':'lib.type.traits', 'std.meta':'lib.meta',
    'std.network.tcp':'lib.tcp', 'std.concurrency.async':'lib.async', 'std.concurrency.atomic':'atomics.order atomics.values',
    'std.concurrency.thread':'lib.thread', 'std.build':'lib.build', 'std.intrinsic':'lib.native lib.assembly'
  };
  const examplesByRule = {
    'lib.print': ['std.io.print', 'std.io.println'],
    'lib.search': ['std.text.find', 'std.text.split'],
    'lib.iterable': ['std.collections.iterable', 'std.collections.vector'],
    'lib.bits': ['std.math.bit.popcount', 'std.math.bit.rotate_left'],
    'lib.tcp': ['std.network.tcp.tcp_connect', 'std.network.tcp.tcp_listen'],
    'lib.span': ['std.memory.span'],
    'lib.thread': ['std.concurrency.thread.thread', 'std.concurrency.thread.thread_pool']
  };

  function ruleLink(c, label = c.title) {
    return link(label, '?clause=' + encodeURIComponent(c.key));
  }

  function chapterLink(c) {
    return link('§' + c.number + '　' + c.title, '?chapter=' + c.number);
  }

  function row(parent, title, children) {
    const box = element('div', '', 'entry-group');
    const h = element('h3', '');
    h.append(title);
    box.append(h);
    const links = element('div', '', 'entry-links');
    links.append(...children);
    box.append(links);
    parent.append(box);
  }

  function grid(parent) {
    const columns = element('div', '', 'subject-grid');
    parent.append(columns);
    return columns;
  }

  function category(title, href, hint, id) {
    const a = link('', href, 'category');
    if (id) a.id = id;
    a.append(element('strong', title));
    if (hint) a.append(element('span', hint));
    return a;
  }

  function handbook() {
    document.title = 'Jvav ' + home;
    const sections = element('nav', '', 'sections');
    sections.setAttribute('aria-label', home);
    sections.append(
      category(language, '?view=language', text('Types, expressions, functions and control flow', '类型、表达式、函数、控制流'), 'language'),
      category(library, '?view=library', text('Collections, text, files and concurrency', '集合、文本、文件、并发'), 'library'),
      category(specification, '?view=contents', text('Chapters, grammar, proposals and PDF editions', '章节、语法、设计提案、PDF 版本'), 'documents')
    );
    results.append(sections, link(text('Full topic index →', '完整主题索引 →'), '?view=topics', 'all-topics'));
  }

  function topicList(title) {
    crumbs();
    heading(title);
    const list = element('nav', '', 'topic-list');
    list.setAttribute('aria-label', title);
    results.append(list);
    return list;
  }

  function languagePage(subject) {
    if (!subject) {
      const list = topicList(language);
      for (const item of subjects) list.append(category(item.title, '?view=language&topic=' + item.id));
      return;
    }
    crumbs(link(language, '?view=language'));
    heading(subject.title);
    for (const c of subject.entries) {
      const a = ruleLink(c);
      a.className = 'pdf-line';
      a.append(element('small', '§' + c.number));
      results.append(a);
    }
  }

  function libraryPage(topic) {
    if (!topic) {
      const list = topicList(library);
      for (const [id, title] of topics) list.append(category(title, '?view=library&topic=' + id, '', id));
      list.append(category(text('Module index', '模块索引'), '?view=modules'));
      return;
    }
    const [id, title, rows] = topic;
    crumbs(link(library, '?view=library'));
    heading(title);
    const extra = new Set(Array.from(modules.keys()).filter(name => moduleTopic(name) === topic));
    for (const [path, description, examples] of rows) {
      const name = 'std.' + path;
      const entries = modules.get(name);
      if (!entries) continue;
      extra.delete(name);
      const row = element('div', '', 'module-row');
      const info = element('div', '');
      info.append(moduleLink(name), element('span', description));
      const links = element('div', '', 'examples');
      for (const example of examples.split(' ')) {
        if (entries.has(example)) links.append(symbolLink(entries.get(example)));
      }
      row.append(info, links);
      results.append(row);
    }
    if (id === 'platform') {
      const families = new Map();
      for (const name of extra) {
        const family = name.split('.').slice(0, 3).join('.');
        if (!families.has(family)) families.set(family, []);
        families.get(family).push(name);
      }
      for (const [prefix, members] of families) moreModules(results, members, prefix);
    } else moreModules(results, Array.from(extra), text('More modules', '更多模块'));
  }

  const topicsByRoot = new Map();
  for (const topic of topics) {
    for (const [path] of topic[2]) topicsByRoot.set(path.split('.')[0], topic);
  }

  function moduleTopic(name) {
    return topicsByRoot.get(name.split('.')[1]);
  }

  function topicIndex() {
    crumbs();
    heading(text('Topic index', '主题索引'));
    const lang = grid(section(text('Language', '语言'), 'language'));
    for (const item of subjects) row(lang, link(item.title, '?view=language&topic=' + item.id), item.entries.map(c => ruleLink(c)));
    const lib = grid(section(text('Standard library', '标准库'), 'library'));
    for (const [id, title, rows] of topics) {
      const choices = rows.slice(0, 3).map(([key, label]) => link(label, '?module=std.' + key));
      const [path, , examples] = rows[0];
      const name = examples.split(' ')[0];
      choices.push(link(name, '?symbol=std.' + path + '.' + name, 'identifier'));
      row(lib, link(title, '?view=library&topic=' + id), choices);
    }
    const extra = grid(section(text('Specification and design', '规范与设计'), 'documents'));
    row(extra, text('Language specification', '语言规范'), [link(text('Table of contents','全部章节'), '?view=contents'), ruleLink(clauses.get('grammar')), ruleLink(clauses.get('grammar.expression'))]);
    row(extra, text('Design record', '设计记录'), [link(text('Proposals','设计提案'), '?view=contents#ch18'), link(text('Open issues','未决问题'), '?view=contents#ch28'), chapterLink(chapters[30])]);
    row(extra, text('Working draft', '工作草案'), [link(text('PDF editions','PDF 版本'), '?view=draft'), link(text('Read J0001R1 ↗','阅读 J0001R1 ↗'), pdf)]);
  }

  function directoryPage() {
    crumbs();
    heading(specification);
    results.append(link(text('Working draft PDF →', '工作草案 PDF →'), '?view=draft', 'all-topics'));
    for (const [first, last, title] of groups) {
      const block = section(title, 'ch' + first);
      for (const chapter of chapters.slice(first - 1, last)) {
        const a = chapterLink(chapter);
        a.className = 'pdf-line';
        block.append(a);
      }
    }
  }

  function draftPage() {
    crumbs(link(specification, '?view=contents'));
    heading(text('Working draft', '工作草案'));
    const links = element('div', '', 'import-line');
    const download = link(text('Download PDF ↓', '下载 PDF ↓'), pdf);
    download.download = '';
    links.append(link('J0001R1 · ' + text('English ↗', '简体中文 ↗'), pdf), download,
      link(text('简体中文 ↗', 'English ↗'), zh ? '../../documents/J0001R1.pdf' : '../documents/J0001R1-zh-CN.pdf'));
    results.append(links, element('p', text('These links open the corresponding chapter of J0001R1. The online reference follows the editable draft.', '以下链接直接打开 J0001R1 的对应章节。在线条文随草案源码更新。')));
    for (const [first, last, title] of groups) {
      const list = section(title,'pdf' + first);
      for (const [label, page] of archive.slice(first-1,last)) {
        const a = link('§' + label, pdf + '#page=' + page, 'pdf-line');
        a.append(element('small', text('p. ', '第 ') + page + text(' ↗', ' 页 ↗')));
        list.append(a);
      }
    }
  }

  function chapterPage(c) {
    const [first] = chapterGroup(c.number);
    crumbs(link(specification, '?view=contents#ch' + first));
    heading(c.title);
    if (c.lead) {
      const lead = element('p', '');
      lead.innerHTML = c.lead;
      results.append(lead);
    }
    for (const rule of c.clauses) {
      const a = ruleLink(rule, '§' + rule.number + '　' + rule.title);
      a.search += '&from=chapter';
      a.className = 'pdf-line';
      a.append(element('small', '[' + rule.key + ']'));
      results.append(a);
    }
  }

  function rulePage(c, subject) {
    const chapter = c.chapter;
    if (subject) crumbs(link(language, '?view=language'), link(subject.title, '?view=language&topic=' + subject.id));
    else crumbs(link(specification, '?view=contents#ch' + chapterGroup(chapter.number)[0]), chapterLink(chapter));
    heading(c.title);
    const meta = element('div', '', 'import-line');
    meta.append(element('code','§' + c.number + '　[' + c.key + ']'));
    if (subject) meta.append(chapterLink(chapter));
    if (related[c.key]) meta.append(link(text('Tutorial →','配套教程 →'), '../tutorial/' + related[c.key] + '/index.html'));
    for (const [module, keys] of Object.entries(contracts)) {
      if (keys.split(' ').includes(c.key)) meta.append(moduleLink(module));
    }
    results.append(meta);
    const article = element('div', '', 'rule-body');
    // Markup is produced from escaped TeX by generate_reference.py, never from the URL.
    article.innerHTML = c.html;
    results.append(article);
    if (examplesByRule[c.key]) {
      const links = element('div', '', 'import-line');
      links.append(element('strong', text('Related declarations', '相关声明')));
      for (const key of examplesByRule[c.key]) links.append(link(key, '?symbol=' + key, 'identifier'));
      results.append(links);
    }
    const entries = subject ? subject.entries : chapter.clauses;
    outline.append(element('strong', subject ? subject.title : chapter.title));
    function sibling(rule, label) {
      const a = ruleLink(rule, label);
      if (!subject) a.search += '&from=chapter';
      return a;
    }
    for (const rule of entries) {
      const a = sibling(rule);
      if (rule === c) a.setAttribute('aria-current', 'page');
      outline.append(a);
    }
    const index = entries.indexOf(c);
    const prev = entries[index - 1] || (!subject && chapters[chapter.number - 2]?.clauses.at(-1));
    const next = entries[index + 1] || (!subject && chapters[chapter.number]?.clauses[0]);
    const pager = element('nav', '', 'rule-pager');
    if (prev) pager.append(sibling(prev, '← ' + prev.title));
    if (next) {
      const forward = sibling(next, next.title + ' →');
      forward.className = 'next';
      pager.append(forward);
    }
    results.append(pager);
  }


  function moduleIndex() {
    crumbs(link(library, '?view=library'));
    heading(text('Module index', '模块索引'));
    const letters = new Map();
    for (const name of Array.from(modules.keys()).sort()) {
      const letter = name.replace(/^std\./, '').charAt(0).toUpperCase();
      if (!letters.has(letter)) letters.set(letter, []);
      letters.get(letter).push(name);
    }
    for (const [letter, names] of letters) section(letter, 'letter-' + letter).append(moduleList(names));
  }

  const kinds = [
    ['types', text('Types', '类型'), 'class struct enum type using architecture'],
    ['interfaces', text('Interfaces and concepts', '接口与概念'), 'interface concept'],
    ['cases', text('Enumerators', '枚举值'), 'case'],
    ['construction', text('Construction and destruction', '构造与析构'), 'constructor destructor'],
    ['fields', text('Fields', '字段'), 'field'],
    ['functions', text('Functions', '函数'), 'fun'],
    ['operators', text('Operators', '运算符'), 'operator'],
    ['values', text('Constants and variables', '常量与变量'), 'val var ref'],
    ['machine', text('Architecture declarations', '架构声明'), 'instruction register address_space']
  ];

  function summary(group, entries, qualified) {
    const row = element('div', '', 'summary-row');
    const name = element('div', '');
    if (qualified) name.append(moduleLink(group.module));
    name.append(symbolLink(group, !qualified && group.owner ? group.name.slice(group.owner.name.length + 1) : group.name));
    // A target-specific definition is not an overload on every platform.
    const variants = new Map();
    for (const entry of entries) {
      if (!variants.has(entry.platform)) variants.set(entry.platform, []);
      variants.get(entry.platform).push(entry);
    }
    const desc = element('div', '', 'brief');
    const showTarget = modulesWithVariants.has(group.module) && (variants.size > 1 || !!entries[0].platform);
    const showValue = group.kind === 'val' && group.entries.some(e => e.platform !== entries[0].platform);
    if (variants.size === 1 && entries.length > 1) name.append(element('small', ' × ' + entries.length));
    const summaries = new Map();
    for (const [platform, declarations] of variants) {
      const entry = declarations.find(e => e.doc);
      const brief = !showValue && entry?.doc.split(/\n|(?<=。)|(?<=\.)\s/)[0];
      const content = brief || declarations[0].signature;
      if (!summaries.has(content)) summaries.set(content, {brief, targets: []});
      const count = variants.size > 1 && declarations.length > 1 ? ' × ' + declarations.length : '';
      summaries.get(content).targets.push((platform || text('Untagged', '未标记')) + count);
    }
    for (const [content, {brief, targets}] of summaries) {
      if (showTarget) desc.append(element('small', targets.join(' · ')));
      if (brief) addComment(desc, content);
      else desc.append(element('code', content));
    }
    row.append(name, desc);
    return row;
  }

  function paged(parent, items, render, size = 40) {
    const button = element('button', '', 'more');
    button.type = 'button';
    parent.append(button);
    let start = 0;
    function show() {
      const page = items.slice(start, start + size);
      const fragment = document.createDocumentFragment();
      for (const item of page) fragment.append(render(item));
      button.before(fragment);
      start += page.length;
      const count = items.length - start;
      button.hidden = !count;
      button.textContent = text('Show more', '显示更多') + ' (' + count + ')';
    }
    button.addEventListener('click', show);
    show();
  }

  function directory(items, categories, member = false) {
    const remaining = new Set(items);
    function list(id, label, selected) {
      if (!selected.length) return;
      for (const item of selected) remaining.delete(item);
      paged(section(label, id), selected, group => summary(group, group.entries, false));
    }
    for (const [id, label, names] of categories) {
      const selected = names.split(' ');
      list(id, label, Array.from(remaining).filter(g => selected.includes(g.name.split('.').pop())));
    }
    for (const [id, label, types] of kinds) {
      const selected = types.split(' ');
      list(id, member && id === 'functions' ? text('Member functions', '成员函数') : label, Array.from(remaining).filter(g => selected.includes(g.kind)));
    }
    list('other', text('Other declarations', '其他声明'), Array.from(remaining));
  }

  const containers = [
    ['linear', text('Sequence containers', '顺序容器'), 'vector list deque'],
    ['associative', text('Associative containers', '关联容器'), 'map set flat_map flat_set hash_map hash_set'],
    ['adaptors', text('Container adaptors', '容器适配器'), 'priority_queue queue stack'],
    ['bits', text('Bit sets', '位集合'), 'bit_set basic_bit_set']
  ];
  const moduleSections = {
    'std.collections': containers,
    'std.algorithm': [
      ['find', text('Search and comparison', '查找与比较'), 'all any find find_if count_if binary_search lower_bound upper_bound equal_range min_of max_of'],
      ['sort', text('Ordering', '排序与排列'), 'sort sort_by stable_sort partial_sort partition shuffle reverse rotate next_permutation prev_permutation is_sorted is_sorted_until'],
      ['merge', text('Merging and sets', '合并与集合运算'), 'merge set_union set_difference set_intersection set_symmetric_difference'],
      ['transform', text('Transformation', '变换与归约'), 'copy move fill transform unique remove_if sum product']
    ],
    'std.io': [
      ['output', text('Writing and formatting', '输出与格式化'), 'print println format build_string write write_all write_async scatter_write_all flush'],
      ['input', text('Reading and scanning', '读取与解析'), 'read read_async read_byte read_line read_exact read_exactly read_to_end read_some scan scan_checked lines chunks'],
      ['streams', text('Streams', '流'), 'input_stream output_stream async_input_stream async_output_stream buffered_stream']
    ],
    'std.text': [
      ['search', text('Matching', '匹配'), 'find starts_with ends_with contains'],
      ['edit', text('Splitting and building text', '拆分与拼接'), 'trim trim_view replace split join repeat']
    ]
  };
  const operations = [
    ['access', text('Element access', '元素访问'), 'front back at get entry_at data'],
    ['capacity', text('Size and capacity', '大小与容量'), 'empty size capacity reserve resize shrink_to_fit'],
    ['lookup', text('Lookup', '查找'), 'find contains count lower_bound upper_bound'],
    ['modifiers', text('Modifiers', '修改操作'), 'push_back push_front pop_back pop_front clear insert put remove remove_at swap_at swap_remove push pop erase'],
    ['iteration', text('Iteration', '迭代'), 'iterator move_iterator ref_iterator keys values entries']
  ];
  const sequenceOperations = [
    ['transform', text('Transforming elements', '转换元素'), 'map map_by map_indexed map_not_null flat_map flatten'],
    ['filter', text('Selecting elements', '筛选元素'), 'filter filter_by take take_while drop drop_while distinct distinct_by'],
    ['combine', text('Combining and grouping', '组合与分组'), 'chunked windowed zip zip_with_next concat'],
    ['aggregate', text('Consuming a sequence', '消费序列'), 'fold reduce all any count none element_at find join_to_string to_vector to']
  ];
  const lessons = {
    'std.math.random': 'random', 'std.math.random.system': 'random',
    'std.collections': 'collections', 'std.collections.vector': 'collections', 'std.collections.list': 'lists',
    'std.collections.deque': 'deque', 'std.collections.hash_map': 'maps', 'std.collections.map': 'ordered',
    'std.collections.hash_set': 'sets', 'std.collections.priority_queue': 'priority', 'std.collections.bit_set': 'bitset',
    'std.collections.sequence': 'sequence', 'std.algorithm': 'bounds', 'std.text': 'fields', 'std.text.encoding': 'encoding',
    'std.text.unicode': 'unicode', 'std.io': 'scan', 'std.io.filesystem': 'files', 'std.io.buffer': 'buffers',
    'std.serialization.json': 'json', 'std.time': 'time', 'std.math': 'numbers', 'std.memory': 'span',
    'std.network': 'http-client', 'std.network.tcp': 'tcp', 'std.concurrency.async': 'async', 'std.concurrency.thread': 'threads'
  };

  function context(module, group) {
    const ancestors = [];
    for (let parent = group?.owner; parent; parent = parent.owner) ancestors.unshift(parent);
    const topic = moduleTopic(module);
    const parents = [link(library, '?view=library')];
    if (topic) parents.push(link(topic[1], '?view=library&topic=' + topic[0]));
    else parents.push(link(text('Module index', '模块索引'), '?view=modules'));
    if (group) parents.push(moduleLink(module));
    crumbs(...parents, ...ancestors.map(g => symbolLink(g)));
    heading(group?.name || module, true);
    const meta = element('div', '', 'import-line');
    meta.append(element('code', 'import ' + module));
    for (const key of contracts[module]?.split(' ') || []) {
      if (clauses.has(key)) meta.append(ruleLink(clauses.get(key)));
    }
    const lesson = lessons[group?.key] || lessons[group?.owner?.key] || lessons[module];
    if (lesson) meta.append(link(text('Related tutorial →', '相关教程 →'), '../tutorial/' + lesson + '/index.html'));
    results.append(meta);
    if (group) outline.append(moduleLink(module));
    if (group?.owner) outline.append(symbolLink(group.owner));
    outline.append(element('strong', text('On this page', '本页内容')));
  }

  function modulePage(module) {
    context(module);
    const entries = Array.from(modules.get(module).values()).filter(g => !g.owner);
    directory(entries, moduleSections[module] || []);
    const children = Array.from(modules.keys()).filter(key => key.startsWith(module + '.'));
    if (children.length) section(text('Submodules', '子模块'), 'submodules').append(moduleList(children));
  }

  function symbolPage(group) {
    context(group.module, group);
    const declarations = section(group.entries.length > 1 ? text('Declarations', '声明与重载') : text('Declaration', '声明'), 'declaration');
    for (const entry of group.entries) {
      const block = element('div', '', 'declaration');
      const signature = element('code', '', 'signature');
      for (const part of entry.signature.split(/\b(class|struct|fun|enum|val|var|operator|const|static|mut|ref|move|view|unsafe|async|inline|constexpr|using|type|interface)\b/)) {
        if (/^[a-z]+$/.test(part)) signature.append(element('span', part));
        else signature.append(part);
      }
      block.append(signature);
      const source = element('small', entry.file + ':' + entry.line);
      if (entry.platform) source.prepend(element('b', entry.platform + '  ·  '));
      block.append(source);
      if (zh && !entry.doc && entry.english) {
        const original = element('details', '', 'source-note');
        original.append(element('summary', '查看英文原文'));
        const comment = element('div', '');
        comment.lang = 'en';
        addComment(comment, entry.english);
        original.append(comment);
        block.append(original);
      } else addComment(block, entry.doc);
      declarations.append(block);
    }
    if (group.members.length) {
      const categories = group.key === 'std.collections.sequence.sequence' ? sequenceOperations : group.module === 'std.collections' ? operations : [];
      directory(group.members, categories, true);
    }
    if (group.owner) {
      const siblings = group.owner.members.filter(item => item !== group);
      if (siblings.length) {
        const links = element('div', '', 'examples');
        for (const sibling of siblings) links.append(symbolLink(sibling, sibling.name.slice(group.owner.name.length + 1)));
        section(text('Other members of ', '其他成员 · ') + group.owner.name, 'related').append(links);
      }
    }
  }

  function searchDraft(query, words) {
    const hits = [];
    for (const chapter of chapters) {
      if (chapter.title.toLowerCase().includes(query) || query === '§' + chapter.number) {
        hits.push({rank: 1, chapter});
      }
      for (const c of chapter.clauses) {
        const names = [c.key, '[' + c.key + ']', c.number, '§' + c.number, c.title, ...c.issues, ...(keywords[c.key] || '').split(' ')];
        const terms = names.map(s => s.toLowerCase());
        let rank = 0;
        if (!terms.includes(query)) {
          if (terms.some(t => t.includes(query))) rank = 2;
          else {
            if (!c.searchText) {
              const template = document.createElement('template');
              template.innerHTML = c.html;
              c.searchText = terms.join(' ') + ' ' + template.content.textContent.toLowerCase();
            }
            if (!words.every(word => c.searchText.includes(word))) continue;
            rank = 3;
          }
        }
        const issue = c.issues.find(id => id.toLowerCase() === query);
        hits.push({rank, chapter, c, issue});
      }
    }
    return hits.sort((a,b) => a.rank - b.rank);
  }

  function search(query, module, selector) {
    const normalized = query.toLowerCase().replace(/\(\)$/, '') || query;
    const words = normalized ? normalized.split(/\s+/) : [];
    const matches = [];
    let count = 0;
    const sources = module ? [modules.get(module)] : modules.values();
    for (const entries of sources) {
      for (const group of entries.values()) {
        const terms = words.filter(word => !group.lower.includes(word));
        const selected = group.entries.filter(row => {
          if (selector && (row.platform || '-') !== selector) return false;
          if (!terms.length) return true;
          row.haystack ??= [row.signature, row.english, row.chinese, row.file, row.platform, group.kind].join(' ').toLowerCase();
          return terms.every(word => row.haystack.includes(word));
        });
        if (!selected.length) continue;
        let rank = 3;
        const name = group.name.toLowerCase();
        if (group.lower === normalized || name === normalized) rank = 0;
        else if (name.endsWith('.' + normalized) || name.startsWith(normalized)) rank = 1;
        else if (group.lower.includes(normalized)) rank = 2;
        matches.push({group, selected, rank});
        count += selected.length;
      }
    }
    if (normalized) matches.sort((a, b) => a.rank - b.rank);
    document.title = text('Search results', '搜索结果') + ' — Jvav ' + home;
    const unfiltered = !module && !selector && normalized;
    const rules = unfiltered ? searchDraft(normalized, words) : [];
    const found = unfiltered ? Array.from(modules.keys()).filter(name => name.toLowerCase().includes(normalized)) : [];
    const totals = [];
    if (rules.length) totals.push(rules.length + text(' specification results', ' 条规范结果'));
    if (found.length) totals.push(found.length + text(' modules', ' 个模块'));
    if (count) totals.push(matches.length + text(' symbols', ' 个符号'), count + text(' declarations', ' 条声明'));
    const message = totals.join(' · ') || text('No matches. Try a shorter name or clear the filters.', '没有匹配结果。试试更短的名称，或清除筛选。');
    if (modules.size) {
      status.className = 'sr-only';
      status.textContent = message;
    }
    const description = element('p', message);
    description.append('　', link(text('Back to topics', '返回总览'), 'index.html'));
    results.append(description);
    // Put an exact module or symbol first, ahead of incidental mentions in the draft.
    const exactModule = found.find(name => name.toLowerCase() === normalized);
    const exactSymbols = matches.filter(match => match.rank === 0);
    if (exactModule || exactSymbols.length) {
      const best = section(text('Exact matches', '精确匹配'), 'exact');
      if (exactModule) {
        best.append(moduleList([exactModule]));
        found.splice(found.indexOf(exactModule), 1);
      }
      if (exactSymbols.length) {
        matches.splice(0, exactSymbols.length);
        paged(best, exactSymbols, ({group, selected}) => summary(group, selected, true));
      }
    }
    if (rules.length) {
      paged(section(text('Specification', '语言规范'), 'rule-results'), rules, ({chapter, c, issue}) => {
        if (!c) {
          const entry = chapterLink(chapter);
          entry.className = 'pdf-line';
          return entry;
        }
        const a = issue ? link(issue + ' · ' + c.title, '?issue=' + issue) : ruleLink(c, '§' + c.number + '　' + c.title);
        a.className = 'pdf-line';
        a.append(element('small', '[' + c.key + ']'));
        return a;
      }, 6);
    }
    if (found.length) {
      const block = section(text('Modules', '模块'), 'module-results');
      block.append(moduleList(found.slice(0, 8)));
      moreModules(block, found.slice(8), text('More modules', '更多模块'));
    }
    if (matches.length) paged(section(text('Symbols', '符号'), 'symbols'), matches, ({group, selected}) => summary(group, selected, true));
  }

  function showFilters(open) {
    filters.hidden = !open;
    toggle.setAttribute('aria-expanded', String(open));
  }

  const destinations = [
    ['', text('Overview', '总览')],
    ['language', language],
    ['library', library],
    ['contents', text('Specification', '规范目录')],
    ['modules', text('Modules', '模块索引')],
    ['draft', text('Draft PDF', '草案 PDF')]
  ];
  const reference = sidebar.parentElement;
  const browseTitle = element('h1', 'Jvav ' + home, 'browse-title');
  document.querySelector('.lookup').before(browseTitle);
  const tabs = document.querySelector('.ref-tabs');
  for (const [value, label] of destinations) {
    tabs.append(link(label, value ? '?view=' + value : 'index.html'));
  }

  let current;
  async function render(route) {
    current = route;
    const query = route.get('q') || '';
    const module = route.get('module');
    const symbol = route.get('symbol');
    const selector = route.get('target');
    const issue = route.get('issue');
    const clause = route.get('clause');
    const chapter = route.get('chapter');
    const view = route.get('view') || '';
    const topicId = route.get('topic');
    const rule = issue ? issues.get(issue) : clauses.get(clause);
    const subject = rule && route.get('from') !== 'chapter' && subjects.find(item => item.entries.includes(rule));
    // Older library bookmarks used a fragment for each topic.
    const libraryId = topicId || (route === params ? location.hash.slice(1) : '');
    const libraryTopic = view === 'library' && topics.find(([id]) => id === libraryId);
    let active = view === 'topics' || destinations.some(([id]) => id === view) ? view : '';
    if (query || selector) active = null;
    else if (module || symbol) active = 'library';
    else if (subject) active = 'language';
    else if (chapter || clause || issue) active = 'contents';
    for (const [index, a] of Array.from(tabs.children).entries()) {
      if (active === destinations[index][0]) a.setAttribute('aria-current', 'page');
      else a.removeAttribute('aria-current');
    }
    for (const a of document.querySelectorAll('.language-options a')) a.search = route.toString();
    const browsing = active === '' || active === null;
    reference.classList.toggle('is-home', browsing);
    reference.classList.toggle('is-topics', view === 'topics' && !browsing);
    reference.classList.toggle('is-directory', !browsing && !module && !symbol && (view === 'language' || view === 'library' || !!chapter));
    if (module) input.placeholder = text('Search in ', '搜索 ') + module;
    else if (browsing) input.placeholder = text('Search for ?: or vector', '搜索语法或 API，如 ?:');
    else input.placeholder = text('Search rules, modules and symbols', '搜索规则、模块和符号');
    outline.replaceChildren(link(home, 'index.html', 'index-root'));
    results.replaceChildren();
    status.className = '';
    status.textContent = '';
    if (symbol || module || query || selector || libraryTopic || view === 'modules') {
      if (!modules.size) {
        status.textContent = text('Loading declarations…', '正在加载标准库声明…');
        await loadCatalog();
        if (current !== route) return;
        if (modules.size) status.textContent = '';
        else if (!query || module || selector) return;
      }
      moduleSelect.value = modules.has(module) ? module : '';
      target.value = labels.has(selector) || selector === '-' ? selector : '';
      if (selector || (query && module)) showFilters(true);
    }
    if ((symbol && !symbols.has(symbol)) || (module && !modules.has(module)) || ((issue || clause) && !rule) || (chapter && !chapters[chapter - 1])) {
      heading(text('Entry not found', '找不到这个条目'));
      results.append(link(home, 'index.html'));
    } else if (symbol) symbolPage(symbols.get(symbol));
    else if (query || selector) search(query, module, selector);
    else if (module) modulePage(module);
    else if (rule) rulePage(rule, subject);
    else if (chapter) chapterPage(chapters[chapter - 1]);
    else if (view === 'topics') topicIndex();
    else if (view === 'language') languagePage(subjects.find(item => item.id === topicId));
    else if (view === 'library') libraryPage(libraryTopic);
    else if (view === 'modules') moduleIndex();
    else if (view === 'contents') directoryPage();
    else if (view === 'draft') draftPage();
    else handbook();
    if (route === params && (location.hash || issue)) {
      const targetId = location.hash.slice(1) || issue;
      requestAnimationFrame(() => document.getElementById(targetId)?.scrollIntoView());
    }
  }

  let pending;
  function update() {
    clearTimeout(pending);
    const url = new URL(location.href);
    url.search = '';
    url.hash = '';
    if (input.value.trim()) url.searchParams.set('q', input.value.trim());
    if (moduleSelect.value) url.searchParams.set('module', moduleSelect.value);
    if (target.value) url.searchParams.set('target', target.value);
    // A local file can update its results even when the browser disallows URL changes.
    if (location.protocol !== 'file:') history.replaceState(null, '', url);
    render(url.searchParams);
  }

  const small = matchMedia('(max-width: 850px)');
  sidebar.open = !small.matches;
  small.addEventListener('change', () => { sidebar.open = !small.matches; });
  outline.addEventListener('click', event => {
    if (small.matches && event.target.closest('a')) sidebar.open = false;
  });
  toggle.addEventListener('click', () => {
    if (filters.hidden) loadCatalog();
    showFilters(filters.hidden);
  });
  input.addEventListener('keydown', event => {
    if (event.key !== 'Escape' || event.isComposing || !input.value) return;
    event.preventDefault();
    input.value = '';
    update();
  });
  input.addEventListener('compositionstart', () => clearTimeout(pending));
  function queueSearch(event) {
    if (event.isComposing) return;
    clearTimeout(pending);
    pending = setTimeout(update, 140);
  }
  input.addEventListener('input', queueSearch);
  input.addEventListener('compositionend', queueSearch);
  moduleSelect.addEventListener('change', update);
  target.addEventListener('change', update);
  reset.addEventListener('click', () => {
    input.value = moduleSelect.value = target.value = '';
    showFilters(false);
    update();
    input.focus();
  });
  document.addEventListener('keydown', event => {
    if (event.isComposing || event.key !== '/' || event.metaKey || event.ctrlKey || event.altKey || event.target.matches('input,select,textarea')) return;
    event.preventDefault();
    input.focus();
    input.select();
  });
  // Old device bookmarks now open the API that owns the operation.
  const device = params.has('symbol')
    ? params.get('symbol').match(/^(std\..+?)\.device\.(.+)$/)
    : params.get('module')?.match(/^(std\..+)\.device$/);
  if (device) {
    if (device[1] === 'std.io.filesystem' && /^file_(info|kind)(\.|$)/.test(device[2])) {
      params.set('symbol', device[1] + '.' + device[2]);
    } else {
      params.delete('symbol');
      params.set('module', device[1]);
    }
    if (location.protocol !== 'file:') history.replaceState(null, '', '?' + params);
  }
  input.value = params.get('q') || '';
  render(params);
})();
