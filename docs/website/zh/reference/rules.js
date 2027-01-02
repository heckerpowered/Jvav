window.jvavRules = [
  {
    "title": "如何阅读本草案",
    "lead": "本草案规定 Jvav 程序的语法与行为，并另列设计提案和未决问题。",
    "clauses": [
      {
        "key": "scope",
        "title": "范围",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>语言规则规定程序满足哪些条件才是良构的，以及程序如何执行。设计提案采用暂定写法说明对这些规则的扩展。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>节次</strong></th><th><strong>部分</strong></th><th><strong>内容</strong></th></tr><tr><td>02–11</td><td>语言规则</td><td>声明、表达式、执行、存储、纯度与异常。</td></tr><tr><td>12–17</td><td>标准库</td><td>接口、行为、目标平台与资料性附录。</td></tr><tr><td>18–25</td><td>设计提案</td><td>锁保留、状态转移、延迟求值、上下文形参、值与目标架构。</td></tr><tr><td>26–27</td><td>语法</td><td>声明、语句和表达式的产生式。</td></tr><tr><td>28–31</td><td>决策记录</td><td>未决问题与本次修订的变更。</td></tr></table></div><p class=\"aside\"><b>示例</b> 计数器的值为 10。赋值可以把 11 写入计数器。按拟议设计，状态转移可以描述同一项更新。在调用方应用该转移之前，计数器的值仍为 10。</p>",
        "issues": []
      },
      {
        "key": "intro.compliance",
        "title": "要求的解释",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>陈述句用于定义术语或描述行为。<strong>必须</strong>和<strong>不得</strong>表示要求，<strong>可以</strong>表示许可，<strong>能</strong>和<strong>可能</strong>表示能力或可能性。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>违反语法规则或静态语义规则的构造是<em>非良构</em>的。除非另有规定，诊断要求尚待确定（<a href=\"?issue=O23\">O23</a>）。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>注和示例用于阐释规则。未决问题列出有待讨论的事项。</p>",
        "issues": []
      },
      {
        "key": "intro",
        "title": "引用本修订版",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>方括号内为条款标识符，其后的数字为段落号。每条的段落从 1 开始编号。</p><p class=\"aside\"><b>示例</b> <a href=\"?clause=basic.scope#p2\"><code>[basic.scope]/2</code></a> 指 <a href=\"?clause=basic.scope\">[basic.scope]</a> 的第 2 段。<a href=\"?issue=O12\">O12</a> 指一项未决问题。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "程序与文件",
    "lead": "一次编译接收一组有序的源文件。声明的可见性决定哪些文件能使用它引入的名字。",
    "clauses": [
      {
        "key": "basic.scope",
        "title": "全局声明",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>一个源文件构成一个编译单元。文件最外层的声明称为<em>全局声明</em>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>顶层绑定只在本文件中可见。函数默认为公开。公开的名字参与跨文件查找（<a href=\"?clause=basic.import\">[basic.import]</a>）。私有函数只在声明它的文件中可见。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>可见性修饰符 <code>public</code> 或 <code>private</code> 写在顶层函数定义的所有说明符之前。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>一个模板及其所有专用化只引入一个名字（<a href=\"?clause=temp.decl\">[temp.decl]</a>）。一个重载集也只引入一个名字（<a href=\"?clause=expr.overload\">[expr.overload]</a>）。同一文件中的全局名字必须互不相同。公开的名字在所属命名空间中也必须唯一。不同文件可以各自声明同名的私有名字。</p><p class=\"aside\"><b>示例</b> 两个文件都能使用 <code>scale</code>。只有 <code>scale.jvav</code> 能使用 <code>factor</code>。</p><pre tabindex=\"0\"><code>// scale.jvav\nprivate fun factor(): int = 3\npublic inline fun scale(value: int): int = value * factor()\n\n// main.jvav\nfun main(): int = scale(7)</code></pre><p>展开 <code>scale(7)</code> 时，<code>factor</code> 仍指称 <code>scale.jvav</code> 中的私有函数（<a href=\"?clause=expr.inline\">[expr.inline]</a>）。初始化完成后，<code>main()</code> 返回 21。</p>",
        "issues": []
      },
      {
        "key": "basic",
        "title": "初始化顺序",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>顶层语句按文件输入顺序执行，同一文件内的语句按源码顺序执行。函数定义不执行初始化。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>调用后续文件中定义的函数不会触发该文件顶层语句的执行。在变量初始化前访问它的行为尚未确定（<a href=\"?issue=O05\">O05</a>）。</p>",
        "issues": []
      },
      {
        "key": "intro.translation",
        "title": "并发翻译",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>文件可以并发翻译。翻译的先后不得改变名字查找的结果或初始化顺序。</p>",
        "issues": []
      },
      {
        "key": "basic.namespace",
        "title": "命名空间",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>文件开头可以有一条 <code>namespace</code> 指令。命名空间名相同的文件向同一命名空间提供声明。省略该指令的文件共享未命名的命名空间。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>全限定名由命名空间名、点号和声明引入的名字组成，从根开始查找。在指令以外使用未加 <code>::</code> 前缀的全限定名时应发出警告。通过类型名选取枚举成员本身不构成对类型名的全限定。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>表达式中的两个相邻冒号 <code>::</code> 引入显式全局查找。<code>::f</code> 跳过局部名字和隐式接收者，按通常顺序查找当前命名空间和直接导入的命名空间中的顶层名字（<a href=\"?clause=basic.import\">[basic.import]</a>）。<code>::a.b.f</code> 从根开始查找命名空间 <code>a.b</code> 中的 <code>f</code>，不把 <code>a</code> 解释为局部变量或导入路径的末段。两种写法均保留访问限制、歧义诊断和重载决议规则。标准库源码的选择见 <a href=\"?clause=lib.scope\">[lib.scope]</a>。</p>",
        "issues": []
      },
      {
        "key": "basic.import",
        "title": "导入",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>import</code> 指令指定本次编译中的一个命名空间。导入位于可选的命名空间指令之后、所有声明和语句之前。导入不转导名字。标准库源文件的选择见 <a href=\"?clause=lib.scope\">[lib.scope]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>外部声明的 <code>import</code> 子句（<a href=\"?clause=platform.import\">[platform.import]</a>）不引入命名空间，其位置遵循声明的规则。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>短名查找依次考虑局部声明、当前命名空间，以及所导入命名空间直接包含的公开声明。在第一个找到匹配的层次停止查找。若该层次有两个不同的匹配，此处的名字使用非良构。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对于形如 <code>T.f(args)</code> 的调用，依次查找接收者、全限定函数名和可见类型的静态成员函数（<a href=\"?clause=expr.method\">[expr.method]</a>）。若均不匹配，则可用直接导入的命名空间名的末段作限定符。该限定符必须唯一确定一个直接导入的命名空间，查找只考虑其中直接声明的公开函数。</p><p class=\"aside\"><b>示例</b> 导入 <code>std.io.file</code> 后，即使命名空间中也声明了函数 <code>open</code>，<code>file.open(path)</code> 仍调用类 <code>file</code> 的静态成员函数。</p><pre tabindex=\"0\"><code>namespace example\nimport std.concurrency.atomic\n\nfun publish() {\n    atomic_thread_fence(memory_order.release)\n}</code></pre>",
        "issues": []
      },
      {
        "key": "dcl.enum",
        "title": "枚举",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>enum</code> 引入一个独立类型，包含一个或多个名称互不相同的成员。<code>color.red</code> 选取 <code>color</code> 的 <code>red</code>。若所有成员都只有名称，各枚举项均为常量。这种枚举的同类型值支持相等和不等比较。枚举与整数或其他枚举之间均无隐式转换。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>若上下文唯一确定一个所有成员均无载荷的枚举类型 <code>E</code>，则 <code>.name</code> 表示 <code>E.name</code>。上下文可来自形参、带类型的变量声明、赋值目标、显式返回类型或相等与不等比较的另一操作数。可选类型提供其元素类型。对重载调用，只考虑相应形参的枚举中含该成员的候选。仍有多个可能的枚举类型或缺少目标类型时，须写明枚举名。</p><pre tabindex=\"0\"><code>enum color { red, green }\nfun is_red(c: color): bool = c == .red\nval ok = is_red(.red)</code></pre><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>有载荷的枚举为和类型。每个成员是独立类型。单一匿名分量声明字段 <code>it</code>。两个或更多分量须全部具名。成员可声明实例方法。用载荷实参构造成员。无载荷的成员无需括号。所属和类型没有直接构造函数。</p><pre tabindex=\"0\"><code>enum message {\n    quit,\n    write(string),\n    shift(x: int, y: int) {\n        fun is_origin(): bool = x == 0 &amp;&amp; y == 0\n    }\n}\n\nfun size(msg: view message): int = match (msg) {\n    message.quit -&gt; 0\n    message.write -&gt; it.size() as int\n    message.shift if is_origin() -&gt; 0\n    message.shift -&gt; this.x + y\n}</code></pre><p class=\"aside\"><b>示例</b> 最后一支的 <code>this</code> 具有类型 <code>message.shift</code>。第二支的 <code>it</code> 表示字符串载荷（<a href=\"?clause=stmt.selection\">[stmt.selection]</a>）。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>用成员构造式推导绑定时，<code>val</code> 和 <code>var</code> 都保留成员类型。赋值不能改变该类型。成员可隐式转换到所属枚举。需先后存入不同成员时，声明枚举类型。反方向使用类型测试、收窄或转换（<a href=\"?clause=expr.cast\">[expr.cast]</a>）。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>泛型枚举的成员仅依赖其载荷和方法用到的模板形参。需要完整枚举类型时，可由目标类型或其他分支补全实参。能一致确定实参时，同一枚举的不同成员以所属枚举为共同类型。</p><pre tabindex=\"0\"><code>enum result&lt;T, E&gt; { ok(T), err(E) }\nfun outcome(ready: bool): result&lt;int, string&gt; {\n    val success = result.ok(42)\n    val failure = result.err(\"later\")\n    return ready ? success : failure\n}</code></pre><p class=\"aside\"><b>示例</b> <code>success</code> 仅依赖 <code>int</code>，<code>failure</code> 仅依赖 <code>string</code>。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>和类型具有值语义。只构造、复制、移动和析构活跃成员的载荷。默认表示含标签和对齐满足各成员要求且能容纳最大载荷的存储。可利用载荷的无效表示编码标签。和类型本身无需隐式分配，不保证 C 布局。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>成员、记录、数组或可选值构成按值包含环时不合式。每种存储的载荷须有有限大小。类引用和显式间接存储可以打断环（<a href=\"?clause=storage.layout\">[storage.layout]</a>、<a href=\"?clause=lib.indirect\">[lib.indirect]</a>）。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>枚举值具有类型为 <code>string</code> 的只读属性 <code>name</code>。它返回当前枚举项声明中的标识符，保留原有大小写，不含类型名和载荷。接收者只求值一次。已声明的同名字段、属性或可见的同名扩展属性优先于该内置属性。</p><p class=\"aside\"><b>示例</b> <code>color.red.name</code> 的值为 <code>\"red\"</code>。若 <code>msg</code> 持有 <code>message.write(\"hello\")</code>，则 <code>msg.name</code> 的值为 <code>\"write\"</code>。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "词法结构",
    "lead": "换行可以分隔语句。分号可以显式标记语句边界。",
    "clauses": [
      {
        "key": "lex.source",
        "title": "标识符与关键字",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>标识符以 ASCII 字母或下划线开头，后续字符为 ASCII 字母、数字或下划线。标识符区分大小写。仅当完整拼写与下列某一项相同时，它才是关键字。</p><pre tabindex=\"0\"><code>break      catch      consteval  constexpr  continue\ndo         else       enum       extern     false      for\nforceinline fun       if         import     inline     mut\nnamespace  noexcept   struct     unsafe     pure       return\nthrow      true       try        val        var        while\nnoalloc    isolated   noreturn   nodiscard  discard    static</code></pre><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>以两个下划线开头的标识符保留给实现指令。程序声明这样的名字或将其用于实现指令调用以外的用途时，宜给出警告。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>关键字 <code>mut</code> 授予对实参的写权限。形参 <code>view T</code> 授予对实参的只读权限。对于指针，<code>view T*</code> 限定所指对象，<code>view (T*)</code> 只允许读取指针本身。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>上下文标识符仅在相应结构中有特殊含义，包括 <code>public</code>、<code>private</code>、<code>protected</code>、<code>internal</code>、<code>friend</code>、<code>using</code>、<code>distinct</code>、<code>class</code>、<code>interface</code>、<code>concept</code>、<code>union</code>、<code>pack</code>、<code>alignas</code>、<code>view</code>、<code>ref</code>、<code>move</code>、<code>delete</code>、<code>default</code>、<code>init</code>、<code>virtual</code>、<code>abstract</code>、<code>override</code>、<code>final</code>、<code>operator</code>、<code>explicit</code>、<code>constant_time</code>、<code>annotation</code>、<code>async</code>、<code>await</code>、<code>yield</code>、<code>volatile</code>、<code>requires</code> 和 <code>ensures</code>。表达式形式包括 <code>null</code>、<code>as</code>、<code>is</code>、<code>match</code>、<code>sizeof</code>、<code>alignof</code>、<code>offsetof</code> 和 <code>typeof</code>。</p>",
        "issues": []
      },
      {
        "key": "lex",
        "title": "词法单元的边界",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>空格和水平制表符分隔词法单元。CR、LF 和 CRLF 各计作一次换行。输入在文件末尾结束，即使文件中含有零字节也如此。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在词法单元的起始位置，注释起始符优先于除法运算符。其他情况下，取能构成词法单元的最长序列。</p>",
        "issues": []
      },
      {
        "key": "lex.comment",
        "title": "注释",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>行注释以 <code>//</code> 开始，至下一次换行或输入终点为止，以先到者为准。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>块注释以 <code>/*</code> 开始，以其后第一个 <code>*/</code> 结束。块注释不嵌套。未闭合的块注释非良构。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>注释分隔词法单元，并保留其中的物理换行。字符串字面量中的注释定界符是普通的字符串内容。</p><p class=\"aside\"><b>示例</b> <code>val/**/x</code> 含有两个词法单元。字符串 <code>\"a//b\"</code> 含有四个字节。</p>",
        "issues": []
      },
      {
        "key": "lex.syntax",
        "title": "语句的边界",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>块内相邻语句之间须有换行或分号。顶层成员和外部声明块中的函数头也遵循此规则，但以右花括号结尾的顶层成员除外。右花括号或文件末尾前可省略分号。连续分号不产生额外操作。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>行末的运算符要求表达式继续。圆括号内的表达式可跨行。圆括号外，只有 <code>.</code>、<code>&amp;&amp;</code> 和 <code>||</code> 可以在新行开头接续左侧表达式。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>return</code>、<code>break</code> 或 <code>yield</code> 的操作数须从该词所在行开始。紧接着换行时，该语句没有操作数。</p><p class=\"aside\"><b>示例</b> <code>val n = read(); use(n)</code> 在同一行写了两条语句。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "字面量",
    "lead": "数值字面量分为整数和浮点数。<code>true</code> 和 <code>false</code> 表示布尔值。",
    "clauses": [
      {
        "key": "lex.literal",
        "title": "整数字面量",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>起始字节决定进制。各位数字必须符合该进制。二进制和十六进制前缀后至少有一位数字。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>进制</strong></th><th><strong>起始字节</strong></th><th><strong>表示 42 的字面量</strong></th></tr><tr><td>二进制</td><td><code>0b</code> 或 <code>0B</code></td><td><code>0b101010</code></td></tr><tr><td>八进制</td><td><code>0</code> 后接一位八进制数字</td><td><code>052</code></td></tr><tr><td>十进制</td><td>其他十进制数字序列</td><td><code>42</code></td></tr><tr><td>十六进制</td><td><code>0x</code> 或 <code>0X</code></td><td><code>0x2A</code></td></tr></table></div><p class=\"aside\"><b>示例</b> <code>08</code> 是十进制字面量。八进制字面量 <code>078</code> 和二进制字面量 <code>0b102</code> 均非良构。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>整数字面量的类型依次取 <code>int</code>、<code>int64</code> 中第一个能表示该值的类型。更大的值取能表示该值的最窄有符号整数类型。若只有支持的最宽无符号整数类型能表示该值，则取该类型。超出支持范围的值使程序非良构。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>当 2147483648 直接作为一元负号的操作数时，表达式 <code>-2147483648</code> 的类型为 <code>int</code>。</p>",
        "issues": []
      },
      {
        "key": "lex.float",
        "title": "浮点字面量",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>后缀为 <code>f</code> 或 <code>F</code> 的浮点字面量具有 <code>float</code> 类型，其余浮点字面量具有 <code>double</code> 类型。它采用十进制，含有小数点或指数，或两者兼有。有效数部分至少含一位数字。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>指数由 <code>e</code> 或 <code>E</code>、可选的正负号和至少一位数字组成。有效数乘以 10 的相应次幂即为字面量的精确值。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>精确值舍入到字面量所属格式中最近的可表示值，恰好居中时取尾数为偶数的值。溢出的字面量非良构。</p><p class=\"aside\"><b>示例</b> <code>.5</code>、<code>0.50</code> 和 <code>5e-1</code> 表示同一个值。<code>-2.</code> 中的负号是一元运算符。</p>",
        "issues": []
      },
      {
        "key": "lex.string",
        "title": "字符串字面量",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>字符串字面量可带编码前缀（<a href=\"?clause=text.units\">[text.units]</a>），随后以双引号开始，至同一物理行内第一个未经转义的双引号结束。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>c\"...\"</code>, <code>cu\"...\"</code> 和 <code>cU\"...\"</code> 分别产生指向静态只读 UTF-8、UTF-16 和 UTF-32 码元的 <code>view char*</code>、<code>view char16*</code> 和 <code>view char32*</code>。内容使用字符字面量的转义规则，十六进制转义 <code>\\x</code> 后须有两位十六进制数字。内容不得含零码元。实现追加一个零码元，相同内容可共享存储。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>对于普通字符串，反斜杠转义紧随其后的一个字节。该字节的值原样计入字符串，反斜杠本身不计入。反斜杠不能转义换行或输入终点。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>源码</strong></th><th><strong>解释</strong></th></tr><tr><td><code>\"a\\\"b\"</code></td><td>三个字节，依次为 <code>a</code>、双引号和 <code>b</code>。</td></tr><tr><td><code>\"a\\\\\"</code></td><td>两个字节，依次为 <code>a</code> 和反斜杠。</td></tr><tr><td><code>\"a\\n\"</code></td><td>两个字节，依次为 <code>a</code> 和字母 <code>n</code>。</td></tr><tr><td><code>\"a\"\"b\"</code></td><td>两个独立的字符串词法单元。</td></tr></table></div>",
        "issues": []
      }
    ]
  },
  {
    "title": "绑定与类型",
    "lead": "变量声明引入名字、确定类型并给出初值。绑定决定能否对变量重新赋值。",
    "clauses": [
      {
        "key": "stmt.decl",
        "title": "变量声明",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>局部变量和文件级变量须有初始化式。<code>val</code> 固定所存的值，<code>var</code> 允许重新赋值。通过绑定访问所存值的规则见 <a href=\"?clause=types.access\">[types.access]</a>，字段初始化见 <a href=\"?clause=storage.construct\">[storage.construct]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>若声明省略类型，则变量的类型与初始化式的类型相同。否则，初始化式必须能转换为所声明的类型（<a href=\"?clause=types.general\">[types.general]</a>）。</p><pre tabindex=\"0\"><code>val width = 6\nvar area: int = width * width\narea += width\nval estimate: double = area</code></pre><p class=\"aside\"><b>示例</b> <code>width</code> 的类型为 <code>int</code>。赋值使 <code>area</code> 从 36 增至 42。初始化 <code>estimate</code> 时，42 转换为 <code>double</code>。对 <code>width</code> 赋值将使程序非良构。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>类型</strong></th><th><strong>值与限制</strong></th></tr><tr><td><code>int</code></td><td>32 位有符号整数类型 <code>int32</code>（<a href=\"?clause=types.integer\">[types.integer]</a>）。</td></tr><tr><td><code>float</code></td><td>单精度二进制浮点值，采用 binary32 格式。</td></tr><tr><td><code>double</code></td><td>双精度二进制浮点值，采用 binary64 格式。</td></tr><tr><td><code>bool</code></td><td>取值为 <code>true</code> 或 <code>false</code>。条件必须具有此类型。</td></tr><tr><td><code>string</code></td><td>不可变的字节序列。判等时比较长度和内容。</td></tr><tr><td><code>void</code></td><td>表示无结果。变量和形参不能具有此类型。</td></tr></table></div>",
        "issues": []
      },
      {
        "key": "types.integer",
        "title": "整数类型",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>整数类型的位宽是该类型的总位数，含符号位（如有）。对于十进制正整数 <i class=\"math\">N</i>，<code>bitint(<i class=\"math\">N</i>)</code> 表示有符号整数类型，<code>ubitint(<i class=\"math\">N</i>)</code> 表示无符号整数类型。语言不为 <i class=\"math\">N</i> 规定统一上限。实现须说明各目标支持的位宽范围，并诊断超出该范围的位宽。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>有符号类型的取值范围为 <i class=\"math\">-2<sup>N-1</sup></i> 至 <i class=\"math\">2<sup>N-1</sup>-1</i>，无符号类型为 <i class=\"math\">0</i> 至 <i class=\"math\">2<sup>N</sup>-1</i>，均含两端。有符号整数采用二进制补码表示。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>位宽和符号性共同确定整数类型。下表列出相应的内建类型名。<code>int</code> 表示 <code>int32</code>。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>位宽</strong></th><th><strong>有符号</strong></th><th><strong>无符号</strong></th></tr><tr><td>8</td><td><code>int8</code></td><td><code>uint8</code></td></tr><tr><td>16</td><td><code>int16</code></td><td><code>uint16</code></td></tr><tr><td>32</td><td><code>int32</code></td><td><code>uint32</code></td></tr><tr><td>64</td><td><code>int64</code></td><td><code>uint64</code></td></tr></table></div><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对于位宽至多为 64 的内建整数类型名 <code>T</code>，<code>T.min_value</code> 和 <code>T.max_value</code> 是类型为 <code>T</code> 的编译期常量，分别表示该类型能表示的最小值和最大值。</p><p class=\"aside\"><b>示例</b> <code>int.min_value</code> 和 <code>int32.min_value</code> 均表示 <i class=\"math\">-2147483648</i>。<code>uint64.max_value</code> 的值为 <i class=\"math\">18446744073709551615</i>。</p><p class=\"aside\"><b>示例</b> <code>bitint(123)</code> 有 122 个数值位和一个符号位。<code>ubitint(16)</code> 与 <code>uint16</code> 是同一类型。</p>",
        "issues": []
      },
      {
        "key": "types.named",
        "title": "类型别名与具名标量",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>每个 <code>distinct</code> 声明为内置整数或浮点类型引入独立的类型身份。用类型名调用单参数构造式，实参须能隐式转换为底层类型。同一类型的值可以复制、判等和判不等。显式转换为底层类型可取出原值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>该类型与底层类型的大小、对齐和表示相同。字段、数组元素、可选值的载荷、引用、指针所指对象和函数签名均保留其类型身份。扩展成员查找和模板实参推导使用该身份。表示相同不产生隐式转换。例如，<code>port&lt;uint8&gt;*</code> 不能隐式转换为 <code>uint16*</code> 或 <code>port&lt;uint32&gt;*</code>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>不带区间的 <code>using</code> 为已有类型引入别名。右侧使用与类型标注相同的类型语法，包括指针、固定数组、函数类型和模板实例。例如，<code>using Buffer = uint8[16]</code> 为含十六个元素的固定数组引入别名。别名链不得形成循环。别名与目标类型具有相同的类型身份和取值约束。通过原名或别名多次导入同一枚举时，仍只指代一个类型。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>不带区间的 <code>using</code> 也可以用以 <code>typeof</code> 开头的编译期表达式指称类型（<a href=\"?clause=temp.reflect\">[temp.reflect]</a>）。结果必须是类型描述。例如，<code>using item&lt;T&gt; = typeof(T).element_type</code> 指称元素类型。别名右侧的模板实参、整数位宽和固定数组长度也可使用这类表达式，结果须满足对应位置的要求。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>带区间的 <code>using</code> 声明闭区间。底层类型是至多 64 位的内置整数类型。端点可以是十进制整数或内建整数类型的极值（<a href=\"?clause=types.integer\">[types.integer]</a>）。省略的端点取底层类型对应的极值。至少写出一个端点，区间必须非空且在底层类型范围内。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>范围值可作为底层整数使用。初始化、赋值、传参及返回时，转换到范围类型须静态证明值位于区间内，或使用 <a href=\"?clause=except.checked\">[except.checked]</a> 的检查。算术产生普通整数。范围类型沿用底层表示，限于按值传递的标量绑定和函数结果。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>distinct</code> 和 <code>using</code> 均可声明模板形参。代入模板实参后，在声明所在的作用域解析右侧类型。不带区间的别名指称所得类型，并保留其访问限制。对同一个 <code>distinct</code> 模板，补齐默认实参后实参相同的实例指称同一类型。实参不同的实例指称不同类型，即使底层表示相同。</p><p class=\"aside\"><b>示例</b> 以下两个重载接收不同的端口类型。<code>io_port&lt;uint8&gt;</code> 是第一个重载的形参类型的别名。<code>buffer</code> 的整数实参指定数组长度。</p><pre tabindex=\"0\"><code>distinct port&lt;T&gt; = uint16\nusing io_port&lt;T&gt; = port&lt;T&gt;\nusing buffer&lt;T, val N: int&gt; = T[N]\n\nfun width(p: port&lt;uint8&gt;): int = 8\nfun width(p: port&lt;uint32&gt;): int = 32\nfun port&lt;T&gt;.number&lt;T&gt;(): uint16 = this as uint16\nstruct uart(var data: io_port&lt;uint8&gt;)\nval serial = uart(port&lt;uint8&gt;(0x3f8))\nval bits = width(serial.data)\nval number = serial.data.number()</code></pre><pre tabindex=\"0\"><code>using Octet = byte\ndistinct UserId = uint64\nusing Percentage = int[0..100]\nusing Positive = int[1..]\nval owner = UserId(100)\nval progress: Percentage = 50</code></pre>",
        "issues": []
      },
      {
        "key": "types.general",
        "title": "隐式转换",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>初始化、赋值、传参和返回允许恒等转换。目标整数范围包含源整数范围时允许隐式转换。整数常量的值在目标范围内时也允许转换。内置整数不能用作 <code>bool</code> 条件。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>float</code> 可隐式转换为 <code>double</code>。整数仅在该处所有可能取值均可精确表示时才能隐式转换为浮点类型。按有符号和无符号类型的完整取值范围计算，binary32 的上限分别为 25 位和 24 位，binary64 分别为 54 位和 53 位。常量或已证明的范围可独立于声明位宽确定精确性。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>两个浮点操作数的算术运算使用较宽的格式。整数与浮点数混合运算时，将整数转换到已有浮点操作数的类型。若不能证明无损，须显式转换。不得为使该转换成立而隐式扩大两个操作数的类型。</p><p class=\"aside\"><b>示例</b> <code>int16</code> 与 <code>float</code> 相加得到 <code>float</code>。取值未受限的 <code>int32</code> 与 <code>float</code> 相加不合式。常量 16777216 和 16777218 可精确转换为 <code>float</code>，16777217 不可。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>其他转换包括成员转入枚举（<a href=\"?clause=dcl.enum\">[dcl.enum]</a>）、类和接口转换（<a href=\"?clause=class.dispatch\">[class.dispatch]</a>、<a href=\"?clause=class.variance\">[class.variance]</a>）、类型擦除（<a href=\"?clause=types.object\">[types.object]</a>）、包装为可选值（<a href=\"?clause=except.optional\">[except.optional]</a>）和转换运算符（<a href=\"?clause=expr.conversion\">[expr.conversion]</a>）。仅有构造函数不提供隐式转换。</p>",
        "issues": []
      },
      {
        "key": "stmt.block",
        "title": "名字查找",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>每个块引入一个作用域。名字查找向外逐层进行，直到所在文件，再按 <a href=\"?clause=basic.import\">[basic.import]</a> 继续查找。在声明变量的文件内，变量名从初始化式之后起可见。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>局部绑定可以遮蔽同一作用域或外层作用域的变量。先解析初始化式，再引入新绑定。新绑定的类型和权限可以不同。遮蔽不结束原绑定的生存期（<a href=\"?clause=access.owner\">[access.owner]</a>）。其他同一作用域内的同名声明须属于同一重载集（<a href=\"?clause=expr.overload\">[expr.overload]</a>）或模板（<a href=\"?clause=temp.decl\">[temp.decl]</a>），或属于允许的重复声明。</p><p class=\"aside\"><b>示例</b> 两个同级的块可以各自声明名为 <code>area</code> 的变量。一个块中的声明在另一个块中不可见。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>局部声明、迭代变量、闭包形参和匹配分支可以用绑定模式拆分非联合的结构体值。圆括号按字段声明顺序绑定，位置数必须与字段数相同。方括号按名称选取字段，顺序任意，可以省略其他字段。<code>[x: left]</code> 将字段 <code>x</code> 绑定到局部量 <code>left</code>。两种模式可以混合嵌套。每一层按名选取的字段不得重复，同一模式中的局部名不得重复。<code>_</code> 只占位，不引入局部量，也不复制该值。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>源表达式只求值一次。每个绑定按通常的成员访问和初始化规则推导类型，依次产生独立的局部量。只有 <code>var</code> 声明产生可变绑定。局部声明中，源为已有存储位置时直接读取字段，源为临时结构体时在绑定结束后销毁该临时量。</p><pre tabindex=\"0\"><code>struct point(val x: int, val y: int)\nstruct box(val low: point, val high: point)\n\nfun width(b: box): int {\n    val [low: (left, _), high: [x: right]] = b\n    return right - left\n}</code></pre>",
        "issues": []
      }
    ]
  },
  {
    "title": "函数与调用",
    "lead": "调用方可按位置或名字传递实参，也可省略有默认值的形参所对应的实参。",
    "clauses": [
      {
        "key": "expr.call",
        "title": "形参与返回值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>形参名须互不相同。函数定义中每个既无默认实参又无显式类型的普通形参都引入独立的类型形参（<a href=\"?clause=temp.deduct\">[temp.deduct]</a>）。闭包可从上下文获得形参类型（<a href=\"?clause=expr.closure\">[expr.closure]</a>）。普通形参授予只读权限（<a href=\"?clause=access.param\">[access.param]</a>）。声明为 <code>ref T</code> 或 <code>mut ref T</code> 的结果按 <a href=\"?clause=access.source\">[access.source]</a> 别名与生存期存储。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>异步函数和含 <code>yield</code> 的函数分别见 <a href=\"?clause=stmt.async\">[stmt.async]</a> 和 <a href=\"?clause=stmt.yield\">[stmt.yield]</a>。其他函数定义省略返回类型时，从该函数的所有返回语句推导，忽略嵌套闭包及编译期舍弃的分支。每个模板实例分别推导。若没有返回语句带操作数，返回类型为 <code>void</code>。同时存在带操作数和不带操作数的返回语句时，程序非良构。返回类型为非 <code>void</code> 的函数必须在每条正常结束的路径上返回一个值。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>返回操作数须按 <a href=\"?clause=types.general\">[types.general]</a> 具有共同类型。保留相同的具名标量类型，否则采用区间的底层类型。独立类型须一致。整数取覆盖全部操作数类型的最小位宽，任一类型有符号时采用有符号类型。若有浮点操作数，其余操作数须能精确转换到已有的最宽浮点格式。对象指针合并限定符，目标类型不同时采用 <code>void</code> 并遵守 <a href=\"?clause=types.identity\">[types.identity]</a>。<code>null</code> 遵循上下文。枚举成员适用 <a href=\"?clause=dcl.enum\">[dcl.enum]</a>，不返回的分支适用 <a href=\"?clause=expr.control\">[expr.control]</a>。不存在共同类型时不合式。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>递归调用可使用从能独立确定类型的返回值推导出的候选返回类型，返回语句的顺序不影响推导。若返回值依赖另一声明，可继续从该声明推导类型。使用候选类型重新检查所有返回语句。若循环依赖中没有独立的类型来源，或重新检查所得的共同类型发生变化，则推导失败。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>在未指定命名空间的文件中，若公开的全局函数 <code>main</code> 的返回类型为 <code>int</code>，则控制流到达函数体的右花括号等同于在该处执行 <code>return 0</code>。此规则适用于具有运行时入口的非模板函数。显式写出的 <code>return</code> 仍须带有操作数。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>函数定义可以用 <code>= expression</code> 代替块，称为表达式函数体。表达式按 <a href=\"?clause=lex.syntax\">[lex.syntax]</a> 确定边界。每次调用对表达式求值一次。<code>void</code> 表达式按表达式语句执行，函数返回类型为 <code>void</code>。有值的表达式按返回操作数处理，适用相同的转换和推导规则。函数模板及专用化也可使用此形式。</p><pre tabindex=\"0\"><code>pure inline fun twice(value: int): int = value + value\nfun ratio(a: double, b: double): double = a / b\nfun first(a, b) = a\nfun choose(flag: bool, left: int, right: uint32) {\n    if (flag) return left\n    return right\n}</code></pre><p class=\"aside\"><b>示例</b> <code>ratio(1, 2)</code> 先转换实参，得到二分之一。<code>ratio(1 / 2, 1)</code> 先做整数除法，得到零。</p><p class=\"aside\"><b>示例</b> <code>first(7, true)</code> 的类型为 <code>int</code>。<code>choose</code> 的返回类型为 <code>bitint(33)</code>，能表示两种输入类型的所有值。</p>",
        "issues": []
      },
      {
        "key": "expr.struct",
        "title": "结构体形参与字段访问",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>对于结构体 <code>S</code>，<code>x: S</code> 接收值，<code>x: view S</code> 允许直接读取原值，<code>x: mut S</code> 要求存储可写。引用或视图可以指向派生结构体的基类子对象，无需复制（<a href=\"?clause=class.dispatch\">[class.dispatch]</a>）。调用返回的引用继续受 <a href=\"?clause=access.source\">[access.source]</a> 约束。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>val</code> 字段只读。通过可写路径访问结构体时，<code>var</code> 字段可写。声明为 <code>mut var</code> 的结构体字段还可通过只读路径写入，包括 <code>view S</code> 形参、运行时 <code>val</code> 绑定和类型为 <code>view S*</code> 的指针。此例外只适用于选中的字段，保留易失限定，也不提供同步保证。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>通过可写路径赋值会修改调用方的对象。只读字段不得传给要求可写存储的形参。对其取址得到指向只读对象的指针。对于指针字段，替换指针的权限与通过指针写入的权限相互独立。</p><pre tabindex=\"0\"><code>struct Counter {\n    var data: int\n    val limit: int\n    mut var reads: int\n    view fun full(): bool {\n        reads += 1\n        return data &gt;= limit\n    }\n    fun advance() {\n        if (!full()) data += 1\n    }\n}</code></pre><p class=\"aside\"><b>示例</b> 通过只读路径调用 <code>full()</code> 时仍可更新 <code>reads</code>。对 <code>data</code> 的赋值使 <code>advance()</code> 被推导为可写成员函数。两个函数都不能给 <code>limit</code> 赋值。</p>",
        "issues": []
      },
      {
        "key": "expr.method",
        "title": "成员函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>结构体、类、枚举成员和接口可声明方法。用 <code>static</code> 声明的方法没有接收者，其他方法为实例方法。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>x.f(args)</code> 中，<code>x</code> 是接收者。方法体内的 <code>this</code> 表示该接收者。未限定的字段或实例方法名可以使用隐式接收者。方法在调用期间直接访问结构体接收者的原存储（<a href=\"?clause=expr.struct\">[expr.struct]</a>）。方法选择和虚分派见 <a href=\"?clause=class.dispatch\">[class.dispatch]</a>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>view fun</code> 可通过只读或可写接收者调用。<code>mut fun</code> 要求接收者可写，即使函数体没有写操作。需要可写接收者的位置不得使用只读接收者。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>实例成员函数省略接收者修饰符时，若函数体向接收者的普通存储赋值、获取其可写地址、将其传给可写形参或通过它调用要求可写访问的成员函数，则推导为 <code>mut</code>。上述规则沿调用关系传递。仅形成递归调用环不要求可写访问。单独修改局部副本、<code>mut var</code> 字段或通过自身允许写入的指针修改目标，不要求接收者可写。接收者权限与纯度（<a href=\"?clause=effect.pure\">[effect.pure]</a>）分别判定。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>静态成员函数没有接收者，声明中不得使用接收者修饰符 <code>view</code> 或 <code>mut</code>。函数体内没有隐式的 <code>this</code>，访问字段和调用实例成员函数时必须显式给出对象。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>结构体或类 <code>T</code> 的静态成员函数可通过 <code>T.f(args)</code> 调用（<a href=\"?clause=basic.import\">[basic.import]</a>）。不得通过对象调用静态成员函数。在 <code>T</code> 的成员函数内，可省略类型名调用同一类型的静态成员函数，即使其声明出现在调用之后。</p><pre tabindex=\"0\"><code>struct point {\n    val x: int\n    val y: int\n    static fun origin(): point = point(0, 0)\n}\nval start = point.origin()</code></pre>",
        "issues": []
      },
      {
        "key": "types.function",
        "title": "函数类型",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>类型 <code>(A, B) -&gt; R</code> 表示函数按值接收两个实参并返回类型为 <code>R</code> 的结果。空形参列表写作 <code>()</code>。箭头右结合，<code>-&gt;</code> 的两个字符必须相邻。要让函数值本身可空，先用圆括号括住函数类型，再加 <code>?</code>。给定 <code>using F = (int) -&gt; int</code>，<code>F?</code> 与 <code>((int) -&gt; int)?</code> 表示同一类型。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>T.(A) -&gt; R</code> 是接收者类型为 <code>T</code> 的函数类型。接收者须满足普通值形参的类型要求。<code>T.() -&gt; R</code> 除接收者外不接收实参。接收者函数类型与 <code>(T, A) -&gt; R</code> 等普通函数类型有别，且不得用作原生回调。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>若局部绑定或形参 <code>f</code> 具有接收者函数类型 <code>T.(A) -&gt; R</code>，则 <code>x.f(a)</code> 与 <code>f(x, a)</code> 调用同一函数。先求得函数值，再依次对 <code>x</code> 和 <code>a</code> 各求值一次。接收者占据第一个实参位置。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>接收者类型（若有）、形参类型及其顺序、返回类型和调用约定共同决定函数类型。函数类型中的形参名仅供说明。原生回调默认使用 C 调用约定，写作 <code>extern \"C\"</code> 或 <code>extern \"\"</code>。<code>extern \"system\"</code> 是独立的调用约定，即使目标平台对两者采用相同的调用序列（<a href=\"?clause=platform.ffi\">[platform.ffi]</a>）。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>函数值可以携带捕获的绑定（<a href=\"?clause=expr.capture\">[expr.capture]</a>）。原生回调（<a href=\"?clause=platform.abi\">[platform.abi]</a>）接受 <code>bool</code>、<code>float</code>、<code>double</code>、宽度为 8、16、32 或 64 的整数、原始指针和原生回调。结果允许使用相同类型或 <code>void</code>。显式 <code>extern</code> 要求使用这样的原生签名。Jvav 函数值还允许类引用、其他 Jvav 函数值和上述非 <code>void</code> 类型的可选形式。在 <code>(int?) -&gt; int?</code> 中，参数与结果都是可选值，函数本身必定存在。函数类型转换遵循 <a href=\"?clause=class.variance\">[class.variance]</a>。</p><pre tabindex=\"0\"><code>using unary = (value: int) -&gt; int\nusing selector = (int) -&gt; unary\n\nfun next(x: int): int = x + 1\nfun previous(x: int): int = x - 1\nfun step(direction: int): unary {\n    if (direction &lt; 0) return previous\n    return next\n}</code></pre><p class=\"aside\"><b>示例</b> <code>selector</code> 与 <code>(int) -&gt; (int) -&gt; int</code> 是同一类型。表达式 <code>step(1)(41)</code> 先选出 <code>next</code>，再调用它，得到 42。</p>",
        "issues": []
      },
      {
        "key": "expr.indirect",
        "title": "函数值与间接调用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在值表达式中，函数名指称函数入口。该函数的签名必须固定且能用函数类型表示，不得有接收者、按引用或视图传递的形参、编译期常量形参或逸出的异常。函数模板、指令以及声明为 <code>unsafe</code>、<code>consteval</code> 或 <code>forceinline</code> 的函数不能用作函数值。函数具有前置条件、显式内存契约或所有权契约时，也不能用这种方式省略相应的约束。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>重载名称用于绑定、赋值、传参、返回或显式 <code>as</code> 转换时，上下文须提供恰好选中一个普通定义的函数类型。通过所选函数值调用之前，先按签名完成重载决议（<a href=\"?clause=class.variance\">[class.variance]</a>）。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>若有预期的函数类型，Jvav 定义采用其调用约定。外部声明保留声明的约定。已有类型的函数值保留其调用约定。同类型的原生回调支持相等和不等比较。空函数指针与 <code>null</code> 相等。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>间接调用先对函数表达式求值一次，再按源码顺序对各实参分别求值一次。每个形参必须恰好对应一个位置实参，且实参必须能转换为相应的形参类型。若目标为空函数指针，执行在转入函数前终止。若 <code>f</code> 具有可选函数类型且为空，<code>f?.(x)</code> 跳过 <code>x</code> 的求值（<a href=\"?clause=except.optional\">[except.optional]</a>）。已证明 <code>f</code> 有值时可以直接调用 <code>f(x)</code>。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>若形参或返回类型为原始指针，间接调用须位于 <code>unsafe</code> 中。间接调用是非纯的，可能分配存储或访问外部状态。取得函数值本身不会调用该函数。</p><pre tabindex=\"0\"><code>struct callbacks {\n    var done: extern \"system\" (int) -&gt; void\n}\n\nnoexcept fun finish(code: int) {}\nvar hooks = callbacks(finish)\nhooks.done(0)</code></pre><p class=\"aside\"><b>示例</b> 初值中 <code>finish</code> 的调用约定由字段类型确定。在实参求值期间替换字段中的函数值，只会影响后续调用。</p>",
        "issues": []
      },
      {
        "key": "expr.name",
        "title": "直接调用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>直接调用中的名字指称函数、函数模板（<a href=\"?clause=temp.deduct\">[temp.deduct]</a>）或实现定义的指令。局部绑定可能隐藏函数。函数可在同一文件内先调用后声明，也可通过其他文件中的公开声明调用。<a href=\"?clause=arch.call\">[arch.call]</a> 的提案还允许调用已声明的目标指令。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>按 <a href=\"?clause=expr.args\">[expr.args]</a> 确定实参与形参的对应关系。每个实参和默认值必须能转换为相应形参的类型。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>返回类型为 <code>void</code> 的调用能构成表达式语句。通过函数值调用的规则见 <a href=\"?clause=expr.indirect\">[expr.indirect]</a>。</p>",
        "issues": []
      },
      {
        "key": "expr.overload",
        "title": "函数重载",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>同一作用域中名字和可见性相同的普通函数构成一个<em>重载集</em>。同一命名空间中不同文件的公开声明可以属于同一重载集。名字查找先确定一个重载集（<a href=\"?clause=basic.import\">[basic.import]</a>），再匹配实参。无名命名空间的入口函数 <code>main</code> 和外部声明不能重载。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>同一重载集内，各普通函数按声明顺序排列的显式形参类型列表必须互不相同。类型别名指称其目标类型，范围类型取底层类型，<code>distinct</code> 类型保留独立身份。形参名、传递方式、默认值、返回类型、说明符和契约均不能区分定义。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>接收者查找完成后，同一类型的成员函数和同一接收者类型的扩展函数各自遵循上述规则（<a href=\"?clause=expr.method\">[expr.method]</a>、<a href=\"?clause=expr.extension\">[expr.extension]</a>）。同一成员重载集不能混合静态成员和实例成员。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对每个普通候选函数，分别按 <a href=\"?clause=expr.args\">[expr.args]</a> 匹配位置实参、具名实参和省略的实参。每个显式实参必须能进行相应的转换或直接绑定到形参。依赖语境的函数值必须与对应形参兼容（<a href=\"?clause=expr.indirect\">[expr.indirect]</a>、<a href=\"?clause=expr.closure\">[expr.closure]</a>）。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>各实参的匹配优先级依次为类型精确匹配、其他标准隐式转换、整数到浮点数的无损转换、要求已知取值在目标范围内的整数转换、用户定义转换。匹配标签后按实参源码顺序比较。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>若一个候选在每个实参上的匹配都不差于另一个候选，且至少有一个更优，则该候选更优。若每个实参的匹配等级都相同，优先选择省略实参较少的候选。存在可行的普通候选时，必须有一个候选优于其余所有可行候选。预期返回类型、声明顺序和契约是否成立均不能消除歧义。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>命名空间作用域中，一个主函数模板及其专用化和约束重载可与普通函数同名。同一类型可以声明多个同名的主方法模板，要求推导签名不同。仅更改模板形参名或函数形参名不能区分签名。每个主方法模板有自己的专用化和约束。专用化须根据模板实参和替换后的函数签名确定唯一的主模板。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>显式给出模板实参时选择模板。否则，只有在没有可行的普通候选时才进行推导（<a href=\"?clause=temp.deduct\">[temp.deduct]</a>）。实例调用从接收者取得所属类型的实参。静态调用中，所属类型的实参排在方法实参之前，如 <code>A&lt;T&gt;</code> 的 <code>f&lt;U&gt;</code> 可写作 <code>A.f&lt;int, bool&gt;(true)</code>。对各主模板独立匹配实参。代换后的可行签名与继承的重载一同按前述转换和省略实参规则排序。须有唯一最佳定义。只对该定义求值默认实参并检查调用契约。</p><pre tabindex=\"0\"><code>fun code(n: int64) = 1\nfun small() = code(3)\nfun code(n: int) = 2\nfun code(flag: bool) = 3\nval transform: (bool) -&gt; int = code\n\nstruct Scale() {\n    fun f&lt;T&gt;(x: T): T = x\n    fun f&lt;T&gt;(x: T, n: int): T = x * n\n}\nval answer = Scale().f(n: 2, x: 21)</code></pre><p class=\"aside\"><b>示例</b> 尽管完全匹配的定义出现在调用之后，<code>small()</code> 仍返回 2。<code>transform</code> 的类型选中 <code>code</code> 的布尔重载。两个具名实参选中第二个方法模板，<code>answer</code> 为 42。若两个候选的形参类型列表分别为 <code>(int, int64)</code> 和 <code>(int64, int)</code>，传入两个 <code>int</code> 就会产生歧义。</p>",
        "issues": []
      },
      {
        "key": "expr.closure",
        "title": "闭包表达式",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>当闭包直接初始化未标注类型的 <code>val</code>，作为推导返回类型的函数的表达式体，或被推导为模板类型实参时，若捕获布局静态已知，该闭包具有独立的具体类型。不同闭包表达式即使签名和捕获相同，具体类型也不同。复制保留类型及创建时捕获的值。函数模板形参 <code>F: (T) -&gt; U</code> 保留实参的具体类型并要求其满足指定签名。该签名为闭包提供形参类型，还可从结果推导 <code>U</code>。转换为显式函数签名会保留已捕获的值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>具体类型的闭包还可接受及返回字段均可按值捕获的简单结构体。该结构体的布局须能直接表示，不得含非拥有型引用字段、隐含的生存期操作，也不得要求间接返回。签名约束和类型查询可描述此类调用。转换为擦除具体类型的函数值时仍须满足函数类型的限制。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>闭包表达式在运行时创建一个函数值。花括号内的 <code>-&gt;</code> 将形参列表与闭包体分开。闭包体是独立的语句作用域（<a href=\"?clause=grammar.closure\">[grammar.closure]</a>）。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>return</code> 只结束当前闭包的调用。末尾的表达式语句可提供隐式返回值，末尾分号不影响结果。若预期返回类型为 <code>void</code>，接收者闭包求值并丢弃末尾表达式的结果，其他闭包的末尾隐式返回表达式须为 <code>void</code> 类型。对于返回值类型非 <code>void</code> 的闭包，所有正常结束的路径都必须返回值。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>调用的最后一个形参为函数类型时，相应闭包可以紧跟在实参列表的右括号之后，左花括号与右括号须在同一行。若无其他显式实参，可以省略圆括号。<code>apply(2) { x -&gt; x + 1 }</code> 在安全上下文中等价于 <code>apply(2, { x -&gt; x + 1 })</code>。尾随闭包可以跟在具名实参之后，仍绑定到最后一个形参。直接初始化变量或直接返回闭包时，若声明显式写出函数类型，也可省略箭头，如 <code>val inc: (int) -&gt; int = { it + 1 }</code>。省略箭头时，使用隐式形参 <code>it</code> 的闭包接收一个实参，否则不接收实参。原生回调的捕获限制仍然适用（<a href=\"?clause=platform.abi\">[platform.abi]</a>）。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>预期类型为接收者函数类型的闭包称为接收者闭包。调用时，<code>this</code> 指代本次调用的接收者，不能重新绑定。箭头前的形参列表仅列出其余形参。隐式形参 <code>it</code> 也只对应这些形参。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>在接收者闭包体内，词法查找和命名空间查找未解析的非限定字段名或方法调用使用隐式接收者。可用 <code>this.</code> 显式选择接收者的成员。成员访问遵守通常的访问控制和可变性规则。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>尾随闭包继承调用处显式的 <code>unsafe</code> 上下文。其他闭包不继承外层的 <code>unsafe</code>，需要在闭包体内显式标注不安全操作。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>预期函数类型可由绑定声明、赋值目标、调用的对应形参或返回类型提供。形参数量和显式指定的形参类型必须与之匹配。省略的类型取自对应形参。闭包体的结果必须能转换为预期返回类型。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>调用函数模板时，显式模板实参和从其他实参推导出的类型可以确定闭包的形参类型（<a href=\"?clause=temp.deduct\">[temp.deduct]</a>）。若返回类型仍未确定，可从闭包体推导。推导不改变求值顺序。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a>若无预期函数类型，每个形参都必须显式指定类型。闭包体的类型决定返回类型。两种情况下，签名都必须符合 <a href=\"?clause=types.function\">[types.function]</a>。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a>创建闭包时取得捕获值（<a href=\"?clause=expr.capture\">[expr.capture]</a>）。每次调用按 <a href=\"?clause=expr.indirect\">[expr.indirect]</a> 对闭包体求值一次。闭包体的副作用发生在调用时。通过 Jvav 闭包间接调用时，计入所有可能目标的异常集的并集（<a href=\"?clause=except.infer\">[except.infer]</a>）。闭包用作原生函数指针时，异常不得逸出。</p><pre tabindex=\"0\"><code>class counter {\n    var value: int\n}\n\nfun update(item: counter, action: counter.() -&gt; void) {\n    item.action()\n}\n\nfun example(): int {\n    val item = counter(1)\n    update(item) { value = value + 2 }\n    val add_to: counter.(int) -&gt; int = { n -&gt; this.value + n }\n    return item.add_to(4)\n}</code></pre><p class=\"aside\"><b>示例</b> 调用 <code>update</code> 后，<code>item.value</code> 为 3。<code>example()</code> 返回 7。</p><pre tabindex=\"0\"><code>fun add(x: int): (int) -&gt; int = { y -&gt; x + y }\nval f: (int) -&gt; (int) -&gt; int = { x -&gt; { y -&gt; x + y } }\nval sum = { x: int, y: int -&gt; x + y }\nval answer = { -&gt; 42 }</code></pre><p class=\"aside\"><b>示例</b> <code>add(2)(3)</code> 和 <code>f(2)(3)</code> 的结果均为 5。<code>f</code> 的外层返回类型为内层闭包提供预期类型。<code>sum</code> 和 <code>answer</code> 的调用签名分别为 <code>(int, int) -&gt; int</code> 和 <code>() -&gt; int</code>。</p>",
        "issues": []
      },
      {
        "key": "expr.capture",
        "title": "按值捕获",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>闭包形参在闭包体内隐藏外层同名绑定。创建闭包时，为它使用的每个外层局部变量或形参保存一份只读副本。即使只有最内层的闭包体使用某个值，中间每层闭包也都捕获该值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对全局绑定的访问发生在闭包体执行时。全局绑定不参与捕获。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>闭包可捕获 <a href=\"?clause=types.function\">[types.function]</a> 中的布尔值和数值、无载荷的枚举值、函数，以及载荷允许捕获的可选值。结构体的每个字段都须允许捕获，且复制和析构均无需运行用户代码。具有函数类型或接收者函数类型的闭包还可按值捕获拥有存储的字符串或非不透明类的句柄，包括符合上述要求的结构体中的这些值。复制句柄保持对象的身份，并使对象在捕获值的生存期内保持有效。闭包不能直接或间接按引用捕获、指针、联合体、引用字段、视图、数组或自身。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>复制、传递或返回闭包时，保留其捕获值。原绑定离开作用域后，这些值仍然有效。带捕获的闭包只可在 Jvav 内使用。它不能用作原生回调（<a href=\"?clause=platform.abi\">[platform.abi]</a>），也不得对它进行比较或取址。</p><pre tabindex=\"0\"><code>fun snapshot(): () -&gt; int {\n    var n = 3\n    val read = { -&gt; n }\n    n = 8\n    return read\n}</code></pre><p class=\"aside\"><b>示例</b> <code>snapshot()()</code> 的结果为 3。对 <code>n</code> 赋值不影响已捕获的值。</p>",
        "issues": []
      },
      {
        "key": "expr.args",
        "title": "实参与默认值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>调用已声明的函数时，位置实参从第一个显式形参起依次对应。形如 <code>x: e</code> 的<em>命名实参</em>将表达式 <code>e</code> 传给名为 <code>x</code> 的形参。所有位置实参必须先于命名实参。命名实参之间的顺序不限。<code>x = e</code> 仍为赋值表达式。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>每个实参必须对应一个形参，同一形参不得接收两个实参。接收者、形参包和包展开不得指定实参名。构造函数遵循 <a href=\"?clause=storage.construct\">[storage.construct]</a>。内建操作和指令只接受位置实参。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在实参列表中，<code>a..b</code> 传入 <code>(a).range_to(b)</code> 的结果，<code>a..&lt;b</code> 传入 <code>(a).range_until(b)</code> 的结果。按第一个操作数的类型查找成员或扩展函数（<a href=\"?clause=expr.extension\">[expr.extension]</a>）。从左到右对两个操作数各求值一次。结果占一个实参位置，可指定实参名。迭代和位选取分别见 <a href=\"?clause=stmt.iteration\">[stmt.iteration]</a> 和 <a href=\"?clause=expr.bits\">[expr.bits]</a>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>按值传递的非包形参可在类型后写 <code>= e</code> 以指定默认值。后续形参仍可要求显式实参。省略实参的每个固定形参都必须有默认值。显式实参取代该形参的默认值。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>默认值可以是任意符合类型和访问规则的表达式。名字在声明处查找。表达式可引用前置形参，包括由默认值初始化的形参。当前形参和后续形参尚未引入作用域。<code>constexpr</code> 形参的实参仍须在编译期求值。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>调用方先对接收者（若有）求值，再按源码顺序从左到右对显式实参各求值一次，最后按形参声明顺序对省略的实参所对应的默认表达式各求值一次。引用前置形参时使用转换后的值，原实参表达式不会再次求值。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>仅实际使用的默认表达式对调用产生副作用和异常。若求值抛出未处理的异常，其余默认表达式和函数体均不执行。参数名和默认值不改变函数的调用约定。通过外部接口调用时，调用方须提供完整的运行时参数列表。</p><pre tabindex=\"0\"><code>fun area(width: int, height: int = width, scale: int = 1): int\n    = width * height * scale\n\nval square = area(5)\nval scaled = area(5, scale: 2)\nval rectangle = area(height: 4, width: 3)</code></pre><p class=\"aside\"><b>示例</b> 三个结果依次为 25、50 和 12。<code>area(5, width: 4)</code> 重复指定了 <code>width</code>，<code>area(height: 4)</code> 缺少 <code>width</code>，<code>area(width: 3, 4)</code> 在命名实参后使用位置实参。三者均非良构。</p><p class=\"aside\"><b>示例</b> 在 <code>area(height: first(), width: second())</code> 中，先调用 <code>first()</code>。在 <code>area(first())</code> 中，两个维度共用一次调用的结果。</p><p class=\"aside\"><b>示例</b> 设 <code>screen_width()</code> 返回当前屏幕宽度。以下函数头允许按宽度计算高度。</p><pre tabindex=\"0\"><code>fun resize(width: int = screen_width(), height: int = width * 9 / 16)\nresize()\nresize(width: 800)\nresize(height: 600, width: 800)</code></pre><p class=\"aside\"><b>示例</b> 第一次调用读取一次屏幕宽度。后两次都跳过读取，分别传入 <code>(800, 450)</code> 和 <code>(800, 600)</code>。若只有读取操作可能抛出异常，<code>noexcept(resize())</code> 为假，<code>noexcept(resize(width: 800))</code> 为真。</p>",
        "issues": []
      },
      {
        "key": "expr.extension",
        "title": "扩展函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>顶层定义 <code>fun R.f(...)</code> 声明接收者类型为 <code>R</code> 的扩展函数。接收者是具名类型、记录模板实例或模板类型形参。扩展属于声明它的命名空间，不改变接收者类型的声明、布局或成员集合。外部声明和类型体内的函数不得声明扩展。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>x.f(a)</code> 中，按 <code>x</code> 的静态类型选择函数。先查找该类型的成员和内建操作，再依次查找接收者类型完全相同的扩展、匹配该记录模板的扩展和适用于任意类型的扩展。同一级内依次查找本文件的私有声明、当前命名空间和导入的命名空间。多个导入提供同等匹配时，调用有歧义。接收者不进行隐式转换，选定名字后的实参错误不触发重新查找。普通函数与扩展可以同名。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>接收者先于显式实参求值且只求值一次，按普通值形参传递。结构体传入副本，类传入对象引用。函数体中的 <code>this</code> 指称该形参，不能重新绑定。局部名字优先于省略接收者的字段访问。未找到普通函数或构造器时，未限定调用可省略 <code>this.</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>模板形参列表仍写在函数名之后。对于 <code>fun T.f&lt;T&gt;()</code>，从接收者推导 <code>T</code>。记录模板接收者可以混用固定类型和模板形参。每个固定类型必须与接收者对应位置的实参完全匹配，其余实参按顺序对应函数模板的前几个形参。对于 <code>fun Pair&lt;string, T&gt;.item&lt;T&gt;()</code>，第一个实参必须是 <code>string</code>，第二个实参决定 <code>T</code>。显式实参遵循 <a href=\"?clause=temp.deduct\">[temp.deduct]</a>，必须与接收者一致。</p><pre tabindex=\"0\"><code>fun int.twice(): int = this + this\nfun T.identity&lt;T&gt;(): T = this\n\nstruct Box&lt;T&gt; { val value: T }\nfun Box&lt;T&gt;.get&lt;T&gt;(): T = value\n\nval answer = Box&lt;int&gt;(21).get().twice()</code></pre>",
        "issues": []
      },
      {
        "key": "expr.pure",
        "title": "纯度声明",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>标有 <code>pure</code> 的函数定义必须满足 <a href=\"?clause=effect.pure\">[effect.pure]</a> 的要求。内联不改变纯度。</p><p class=\"aside\"><b>示例</b> <code>twice(read_sample())</code> 只读取一次样本。读取的副作用属于调用方。</p>",
        "issues": []
      },
      {
        "key": "expr.constant",
        "title": "编译期求值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>编译期求值在翻译期间进行。要求在编译期完成的求值必须在实现说明的限制内完成。无效运算、断言失败或未能完成求值均使程序非良构。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>函数定义可以指定 <code>constexpr</code> 或 <code>consteval</code>。二者均须满足下述编译期求值限制。显式声明为 <code>pure</code> 的函数还须满足 <a href=\"?clause=effect.pure\">[effect.pure]</a>。除非要求编译期求值，否则对 <code>constexpr</code> 函数的调用可以在运行时执行。<code>consteval</code> 函数的每次调用都必须在翻译期间完成。此类函数没有运行时入口。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>constexpr val</code> 声明的初始化式和对应于 <code>constexpr</code> 形参的实参必须在编译期求值。此类形参只读，其值可用作另一调用的常量实参。其余实参可以在运行时求值。外部声明不得指定常量形参。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>constexpr</code> 块在翻译期间执行。块内对 <code>assert</code> 的非限定调用检查布尔条件。条件为假时断言失败。控制转移不得跳出该块。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>assert(condition, message)</code> 指定断言失败时的诊断消息。消息必须是非空的 UTF-8 字符串字面量。末尾的具名实参 <code>en</code> 和 <code>zh</code> 可各提供一条遵循相同规则的译文。实现优先采用与诊断语言对应的译文，缺少译文时采用按位置给出的消息。这些实参不影响重载选择和条件的求值结果。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在函数模板中，<code>assert(condition, message, input)</code> 可在译文之前指定一个形参或形参包中的单个元素。指定形参不读取它的值。直接转发形参时，诊断指向原始实参。此形式下，消息中的 <code>{function}</code>、<code>{position}</code> 和 <code>{type}</code> 分别表示调用名称、不计接收者且从 1 开始的实参序号和实参类型。其余文本按原文显示。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>编译期求值可以调用普通函数、修改局部绑定和动态分配存储。同一次求值中的各次调用共享本次分配的存储。在类型和访问路径允许的范围内，可以通过任一别名读写生存期内的元素或字段。求值期间不得访问运行时状态、执行内存屏障或调用外部函数。选择、迭代和短路求值遵循通常规则。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>求值完成时，从结果可达且仍然有效的所有分配均保留供后续常量求值使用，包括经由字段、元素和指针可达的分配。指向同一对象的别名仍指向该对象。后续各次独立求值可以读取这些存储。只有创建分配的那次求值可以写入该存储、在其中开始或结束元素的生存期，或释放该存储。此限制适用于所有别名，包括经由 <code>mut var</code> 字段的访问。不可达的分配被丢弃。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>读取未初始化的槽位、访问已释放的存储、重复释放同一分配或在结果中保留指向已释放存储的指针均使求值失败。持久化结果中的分配不得构成循环引用。指向求值期间分配的存储的指针和求值期间创建的类句柄可以出现在编译期结果中。若要在运行时使用，必须先求得可在运行时表示且不含此类指针或句柄的值。</p><p class=\"aside\"><b>示例</b> 函数可以构造 <code>vector&lt;int&gt;</code>，追加元素，再返回该向量以初始化一个 <code>constexpr val</code>。后续初始化式可以读取其中的元素，也可以将元素复制到新向量中。通过原向量句柄的副本向原向量追加元素使程序非良构。</p><pre tabindex=\"0\"><code>constexpr fun square(x: int): int = x * x\nconsteval fun twice_width(n: int): int = n * 2\n\nfun scale(x: int, constexpr n: int): int {\n    constexpr val factor = twice_width(n)\n    return x * factor\n}\n\nconstexpr { assert(square(3) == 9) }</code></pre><p class=\"aside\"><b>示例</b> 在 <code>scale(input, 3)</code> 中，翻译期间即可确定 <code>factor</code> 为 6。<code>input</code> 的值可以到运行时才确定。</p>",
        "issues": []
      },
      {
        "key": "expr.inline",
        "title": "内联函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>函数至多指定 <code>inline</code> 和 <code>forceinline</code> 之一。函数定义还可指定一次 <code>pure</code> 和一个求值说明符（<a href=\"?clause=expr.constant\">[expr.constant]</a>）。各说明符的顺序不限。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>内联以函数体替换直接调用。跨文件调用适用同一规则。宿主仍可调用导出的函数。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>展开保留实参求值次序和定义处的名字绑定。每次调用都有独立的形参和局部变量。<code>return</code> 只退出本次调用。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对 <code>inline</code> 函数的每个调用，实现都必须尝试展开，不得以开销为由放弃。无法展开时保留普通调用，不为此给出诊断。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对 <code>forceinline</code> 函数的每个调用都必须展开。若函数缺少函数体或有调用无法展开，则程序非良构，实现必须给出诊断。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>仅由 <code>forceinline</code> 函数构成的调用环无法展开。其余环可保留对 <code>inline</code> 函数的调用。</p>",
        "issues": []
      },
      {
        "key": "expr.constant.time",
        "title": "恒定时间函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>上下文说明符 <code>constant_time</code> 要求编译器在原生目标上检查函数体。在函数定义中至多出现一次，不得与函数说明符 <code>inline</code>、<code>forceinline</code>、<code>constexpr</code>、<code>consteval</code> 或 <code>unsafe</code> 同用。专用化须与主模板的声明一致。编译器检查每个实例化后的函数体。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>受检查的值可以是 <code>bool</code>、8、16、32、64 位整数，以及由这些类型组成的定长数组和结构体。允许局部绑定、赋值、引用绑定、构造和固定字段访问。字节区间形参可以按下标访问或直接传给允许调用的函数。存储地址和区间长度视为公开输入。从公开位置读取的内容仍可能是秘密。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在区间遍历中，两个端点均须为常量。在三段式 <code>for</code> 循环中，须以常量初始化局部计数器，并与常量边界比较。使用 <code>&lt;</code> 或 <code>&lt;=</code> 时以 <code>+= 1</code> 更新，使用 <code>&gt;</code> 或 <code>&gt;=</code> 时以 <code>-= 1</code> 更新。比较须保持计数器类型，循环退出前的更新不得回绕。循环体不得给计数器赋值或通过引用或视图传递它。若运行时条件的两个后继都直接返回标量名称或字面量，则允许该条件选择，两个值均可无条件求值。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>允许内置整数转换、加减、乘法、按位运算、逻辑取反、比较和移位。内置整数除法和取余须满足 <a href=\"?clause=expr.constant.flow\">[expr.constant.flow]</a>。禁止短路求值、其他运行时控制流、异常、全局变量、指针操作和内联汇编。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>可以调用其他受检查的函数定义和随编译器提供的 <code>std.cryptography.primitives</code> 原语。受检查的函数之间不得形成调用环。字节比较时，长度不同可以立即返回，长度相同则须读取全部字节对。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>检查限制函数内部的控制流、寻址方式和算术运算（<a href=\"?clause=expr.constant.flow\">[expr.constant.flow]</a>），不保证实际耗时或处理器周期数。调用方须另行考虑实参求值、返回值的使用方式及目标处理器的时序特性。</p>",
        "issues": []
      },
      {
        "key": "expr.constant.flow",
        "title": "公开值与运算",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>常量和符合要求的循环计数器是公开值。普通运行时数据形参、从数组或字节区间读出的值以及运行时调用的返回值均按秘密数据处理。许可的内置标量运算的结果公开，当且仅当其所有操作数均公开。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>局部标量公开，当且仅当其初始值和赋给它的所有值均公开，且没有调用通过引用或视图访问它。须考虑所有写入，包括复合赋值和其他循环轮次中的写入。复合赋值依赖目标的旧值和右操作数。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>下标、移位量和循环条件必须公开。公开输入不变时，改变秘密数据不得改变所走的分支序列和访问的内存地址序列。在两个返回值间作许可的选择时，不得依据秘密条件跳转。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>实现必须保持每项许可的内置运算所规定的结果。所用指令序列的控制流、访问地址以及目标时序模型下的指令耗时均不得依赖秘密操作数。若无法满足这些要求，实现必须拒绝该定义。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对内置整数运算 <code>/</code>、<code>%</code>、<code>/=</code> 和 <code>%=</code>，编译器必须能根据 <a href=\"?clause=effect.inference\">[effect.inference]</a> 证明在每条到达该运算的路径上除数均非零，否则程序非良构。除数可以是秘密数据。商向零截断，余数及回绕规则遵循 <a href=\"?clause=expr.integer\">[expr.integer]</a>。</p><p class=\"aside\"><b>示例</b> <code>a / 7</code> 满足非零要求。若函数声明了 <code>requires d != 0</code>，则可用形参 <code>d</code> 的入口值计算 <code>a % d</code>。该前置条件不使 <code>d</code> 公开。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>重载运算符须先按 <a href=\"?clause=expr.operator\">[expr.operator]</a> 选定定义，再检查调用。选定的定义本身必须带有 <code>constant_time</code>。复合赋值所用的二元运算也适用本条。重载的 <code>/</code> 属于函数调用，其函数体内的内置除法仍须证明除数非零。</p>",
        "issues": []
      },
      {
        "key": "temp.decl",
        "title": "函数模板",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在全局函数定义中，函数名后的非空尖括号列表给出<em>模板模式</em>。列表的每一项占一个位置。外部声明不得带模板模式。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>函数定义中每个省略类型的形参各引入一个新的无名类型形参。这些类型形参按声明顺序排在显式给出的非参数包模式之后、末尾的参数包之前。含有此类形参的定义即使没有尖括号也是模板。外部函数、接口要求及运算符函数须显式标注所有形参的类型。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在定义所在的作用域中，先按 <a href=\"?clause=basic.import\">[basic.import]</a> 查找类型名。可见的类型名指称该类型，包括同一次编译中稍后声明的类型。查找有歧义或限定名查找失败时，程序非良构。未指称类型且前面没有 <code>val</code> 的非限定标识符引入类型形参。该标识符在同一模式中再次出现时指称同一个形参。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>声明值形参时须依次写出 <code>val</code>、新标识符和类型标注，如 <code>val N: int</code>。其类型和值的身份遵循 <a href=\"?clause=temp.value\">[temp.value]</a>。对于用 <code>&lt;T, val N: int&gt;</code> 声明的模板，写 <code>&lt;int, 16&gt;</code> 即可提供两个实参。字面量及枚举项匹配给定的值。类型形参后可以带一个或多个 <code>*</code>，逐层匹配无修饰的指针。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>在函数模板中，<code>C&lt;class E&gt;</code> 声明一个接收类模板或结构体模板的形参。内层列表中的每个 <code>class</code> 声明一个类型形参，可接受包括基础类型和结构体类型在内的任意类型。形参名可省略，其作用域限于该内层列表。同一列表中的名字不得重复。因此，<code>C&lt;class&gt;</code> 与 <code>C&lt;class E&gt;</code> 等价，<code>C&lt;class K, class V&gt;</code> 则要求两个类型实参。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>调用时须显式给出模板名，按调用方作用域查找。函数内每次使用 <code>C</code> 时，所给类型实参的数量须与声明一致。所传模板的其余形参可使用默认值。例如，给定 <code>fun make&lt;C&lt;class&gt;, T&gt;(): C&lt;T&gt; = C&lt;T&gt;()</code>，调用 <code>make&lt;vector, int&gt;()</code> 会构造 <code>vector&lt;int&gt;</code>。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>若每一项都单独声明一个新形参，该定义是<em>主模板</em>。其余定义是<em>专用化</em>。每个模板必须恰有一个主模板，但函数模板可依 <a href=\"?clause=temp.constraints\">[temp.constraints]</a> 声明约束重载。只有主模板引入全局名字（<a href=\"?clause=basic.scope\">[basic.scope]</a>）。函数模板可按 <a href=\"?clause=expr.overload\">[expr.overload]</a> 与普通函数同名。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>模板形参在函数签名和函数体中可见。值形参是只读常量。函数形参和局部变量不得与模板形参同名。模板实参不占用函数实参的位置。</p><pre tabindex=\"0\"><code>fun max&lt;T&gt;(a: T, b: T): T {\n    if (a &gt; b) return a\n    return b\n}</code></pre><p class=\"aside\"><b>示例</b> 若 <code>color</code> 是可见的枚举类型，<code>max&lt;color&gt;</code> 指定该类型的专用化。改变类型形参的拼写不会引入另一个主模板。</p>",
        "issues": []
      },
      {
        "key": "temp.deduct",
        "title": "显式实参与推导",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>推导前，按主模板的函数形参名和默认值匹配函数实参（<a href=\"?clause=expr.args\">[expr.args]</a>）。省略的函数实参不参与类型推导。专用化不改变调用处使用的形参名和默认值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在调用中，紧接被调用名字的 <code>&lt;</code> 开始一个非空模板实参列表，条件是与它配对的 <code>&gt;</code> 后的下一个词法单元是 <code>(</code>。括号内的比较符不参与配对。在概念应用 <code>C&lt;T&gt;</code> 中，右尖括号可直接结束表达式。其他情形按运算符解析。值实参中的尖括号比较必须加圆括号。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>先查找主模板。显式实参从左到右对应主模板形参的一个前缀。类型实参在调用处查找。值实参必须在实例化前求得常量，并按 <a href=\"?clause=types.general\">[types.general]</a> 转换为所声明的类型。转换后的值参与匹配。实参过多、种类不符或转换失败均使程序非良构。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对于值形参 <code>val N: int</code>，可从类型为 <code>bitint(N)</code> 或 <code>ubitint(N)</code> 的函数形参推导位宽。实参的符号性必须匹配，位宽取调用转换前的静态整数位宽。字符、独立的具名类型和非整数类型不参与匹配。各处推导的位宽必须一致。仅凭返回类型不能推导位宽。其他值形参必须显式给出。</p><p class=\"aside\"><b>示例</b> 对于 <code>fun test&lt;val N: int&gt;(x: bitint(N)): bitint(N) = x</code>，类型为 <code>bitint(123)</code> 的实参选取 <code>test&lt;123&gt;</code>。显式指定位宽时，代入后允许通常的实参转换。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对其余类型形参，将主模板的函数形参类型与对应实参在调用转换前的静态类型匹配。<code>T</code> 推导出整个类型，<code>T*</code> 先去掉一层无修饰指针再推导，依此类推。对函数类型，递归匹配各对应形参类型和返回类型。同一模板的实例可按对应的模板实参匹配。每个待推导形参必须得到唯一且一致的类型。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>若显式模板实参和已知的调用实参尚未确定某个类型形参，可将声明的返回类型与调用的预期类型匹配。带类型标注的初始化、简单赋值、已知返回类型的返回语句以及已确定类型的形参均可提供预期类型。已知的形参类型可以继续约束内层调用、闭包的形参和返回值。其他实参以及条件表达式的其他分支也可提供独立的类型信息。条件语句和循环的条件要求布尔类型。对两侧操作数类型相同的内建数值或布尔运算，已知的一侧可为另一侧提供预期类型。移位运算不适用此规则。传播类型信息不改变求值顺序，亦不能仅凭预期返回类型选定重载。</p><p class=\"aside\"><b>示例</b> 若 <code>zero&lt;T&gt;()</code> 返回 <code>T</code>，<code>pass&lt;T&gt;(x: T)</code> 返回 <code>T</code>，则在 <code>val n: int = pass(zero())</code> 中，两次调用均推导出 <code>T = int</code>。若没有其他约束，<code>val n = zero()</code> 非良构。</p><p class=\"aside\"><b>示例</b> <code>max(1, 2)</code> 推导出 <code>int</code>。<code>max(1, 2.0)</code> 的两次推导冲突。<code>max&lt;double&gt;(1, 2.0)</code> 已指定类型，选定定义后将 1 转换为 <code>double</code>。</p>",
        "issues": []
      },
      {
        "key": "temp.spec",
        "title": "全特化与偏特化",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>专用化必须与主模板属于同一命名空间并具有相同的可见性。私有模板的所有定义必须在同一文件中。查找主模板时一并考虑本次编译中属于它的所有专用化。文件顺序和声明顺序不影响选择。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>无参数包时专用化与主模板的模式长度必须相同。类型位置只能匹配类型。值位置只能匹配可转换为该位置类型的常量或同类型的值形参。仍含形参的专用化是<em>偏特化</em>，其余为<em>全特化</em>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>模式逐项匹配完整实参列表。具体类型要求类型相同，常量要求转换后的值相同。同一形参的每次出现必须得到相同的替换。只改变形参名或将类型换成同一类型的另一种拼写，所得模式等价。同一模板不得有两个等价模式，约束重载见 <a href=\"?clause=temp.constraints\">[temp.constraints]</a>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对所选专用化和主模板分别代入匹配结果。两者的函数形参类型序列、各形参的常量要求、返回类型以及调用所需的安全条件必须一致。其余函数说明符按所选定义解释。</p><pre tabindex=\"0\"><code>constexpr fun scale&lt;T, val N: int&gt;(x: T): T = x + scale&lt;T, N - 1&gt;(x)\nconstexpr fun scale&lt;T, 0&gt;(x: T): T = x - x\nconstexpr fun scale&lt;int, 0&gt;(x: int): int = 0</code></pre><p class=\"aside\"><b>示例</b> <code>scale&lt;int, 2&gt;(7)</code> 依次需要值实参为 2、1 和 0 的实例，结果为 14。最后一步选择全特化。<code>scale&lt;double, 0&gt;(2.5)</code> 选择偏特化。</p>",
        "issues": []
      },
      {
        "key": "temp.order",
        "title": "专用化的偏序",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>若模式 B 能匹配模式 A，而 A 不能匹配 B，则 A 比 B 更专用。比较时，将被匹配模式中各个不同的形参视为互不相同的未知类型或未知值。它们只与自身相同，并保留外围的指针层次。每次比较独立进行。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>若没有专用化匹配，从主模板及其约束重载中选择（<a href=\"?clause=temp.constraints\">[temp.constraints]</a>）。否则必须有一个匹配的专用化比其余每个匹配的专用化都更专用。若不存在这样的定义，调用有歧义，程序非良构。函数体是否有效不参与排序。</p><p class=\"aside\"><b>示例</b> 对主模板 <code>f&lt;T, U&gt;</code>，<code>f&lt;int, U&gt;</code> 和 <code>f&lt;T, int&gt;</code> 都匹配 <code>f&lt;int, int&gt;</code>，但彼此不能匹配。加入全特化 <code>f&lt;int, int&gt;</code> 可以消除该歧义。偏特化 <code>f&lt;T, T&gt;</code> 只匹配相同类型的实参对。</p>",
        "issues": []
      },
      {
        "key": "temp.constraints",
        "title": "要求表达式、概念与约束重载",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>requires { E }</code> 是类型为 <code>bool</code> 的常量表达式。依当前作用域及替换结果检查 E 的名字查找、可访问性、类型和调用匹配。E 不求值，不产生副作用，不要求 E 的类型为 <code>bool</code>。<code>requires { false }</code> 为真。<code>E: R</code> 另要求 E 的静态类型与 R 相同，不作隐式转换。多项要求用换行或分号分隔，依次检查，首项不满足即为假。空列表及语法错误使程序非良构。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>若要求中的表达式不能成立（包括无匹配或有歧义的调用），该要求为假。检查调用只需要所选声明的签名，不检查被调用函数体。不得以要求表达式掩盖独立声明中的错误。此检查不证明运行时前置条件，也不授权执行不安全操作。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>concept</code> 在命名空间作用域声明具名约束。概念形参为一个或多个互不重名的类型形参，按位置替换。应用概念须显式给出每个类型实参。函数模板另可在 <code>where</code> 中直接比较值形参。圆括号中的局部形参只提供假想对象的类型，不创建对象。要求表达式可以引用函数形参的静态类型，即使其值在编译期未知。定义为布尔常量表达式，或以要求列表简写。概念引用 <code>C&lt;T&gt;</code> 是布尔常量表达式。循环定义非良构。合取和析取从左到右短路。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在模板形参列表中，若冒号后为可见的概念应用，则 <code>T: C&lt;T&gt;</code> 声明类型形参 T 并附加约束 <code>C&lt;T&gt;</code>。省略 <code>val</code> 时，冒号后的标注必须表示约束。函数模板可在返回类型之后、契约之前用 <code>where</code> 引入编译期布尔条件，例如 <code>where C&lt;T&gt; &amp;&amp; N &gt; 0</code> 或 <code>where requires { x.size(): int }</code>。各约束取合取。函数头中的 <code>requires x != 0</code> 是调用契约，永不参与候选选择。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>同名函数模板可以在相同推导模式及函数形参类型序列上提供不同约束，允许一个无约束后备定义。类和结构体模板也可使用类型形参约束。先推导实参，再排除约束不满足的候选。匹配的专用化按 <a href=\"?clause=temp.order\">[temp.order]</a> 排序。等价模式间，若一个候选包含另一个的全部约束原子且至少多一个，则优先选择前者。展开命名概念中的合取，同一概念的同一实参应用共享其要求。独立书写的要求表达式各自构成原子，不对任意布尔公式作逻辑证明。无唯一最佳候选时报告歧义，无可行候选时报告未满足的要求。选定后函数体中的错误不得触发回退。</p><pre tabindex=\"0\"><code>concept Weighted&lt;T&gt;(x: T) = requires { x.weight: int }\nfun weight&lt;T&gt;(x: T): int = 0\nfun weight&lt;T: Weighted&lt;T&gt;&gt;(x: T): int = x.weight\n\nfun positive&lt;val N: int&gt;(x: int): int where N &gt; 0 requires x != 0 = x\n\nconcept Comparable&lt;T&gt;(a: T, b: T) { a &gt; b: bool }\nfun max&lt;T: Comparable&lt;T&gt;&gt;(a: T, b: T): T {\n    if (a &gt; b) return a\n    return b\n}</code></pre>",
        "issues": []
      },
      {
        "key": "temp.interface",
        "title": "接口与结构匹配",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>命名空间作用域的 <code>interface</code> 声明实例方法。没有方法体的方法提出要求，有方法体的方法提供默认实现。接口可有类型形参，也可继承多个接口。<code>Self</code> 表示接收者的具体类型。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>类或结构体在基类列表中各列出一次显式实现的接口。具体类型在声明时检查该列表，模板在实例化时检查。普通接口要求显式实现，既可用作约束，也可用作运行时类型（<a href=\"?clause=temp.dynamic\">[temp.dynamic]</a>）。<code>concept interface</code> 允许结构匹配，仅提供编译期约束。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>普通接口要求公开实现满足 <a href=\"?clause=class.override\">[class.override]</a>。每项结构要求都须匹配一个公开实例方法，名称、参数个数、传递方式以及代换后的形参和结果类型均须一致，不应用隐式转换。同名重载逐项检查。方法模板须对要求允许的所有实参成立，模板形参按位置比较。静态方法和接口默认实现不能满足结构要求。实现须保持安全性、纯度和不抛出保证。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>type I: P&lt;T&gt;</code> 声明关联类型。从必需成员签名中推导 I，再以 I 检查接口 P。未指定的类型实参可以由这些签名推导。所有推导结果必须一致，不得循环依赖自身。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>T is P</code> 是布尔常量表达式。模板形参 <code>T: P</code> 等价于对 T 施加该约束。接口判断可参与 <a href=\"?clause=temp.constraints\">[temp.constraints]</a> 的合取、析取和否定。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>成员查找先考虑接收者自身和继承的成员，再考虑显式实现的接口提供的默认方法，最后考虑调用点可见且满足结构约束的接口提供的默认方法。普通接口的默认实现冲突须显式重写解决。同级结构接口默认实现同时匹配时有歧义。按需实例化所选方法体。当结构接口提供唯一的默认方法时，将接收者确定的接口实参和关联类型代入回调签名，再推导闭包形参的类型。省略结果类型且返回值的默认方法在实例化时从方法体推导结果类型。</p><pre tabindex=\"0\"><code>concept interface sized {\n    fun size(): usize\n    fun empty(): bool = size() == 0\n}\n\nstruct buffer {\n    val count: usize\n    fun size(): usize = this.count\n}\n\nconcept SizedSource&lt;S&gt; = S is sized\nfun test_empty&lt;S: sized&gt;(value: S): bool = value.empty()</code></pre><p class=\"aside\"><b>注</b> <code>buffer</code> 无须列出 <code>sized</code> 即可使用 <code>empty()</code>。若将声明改成普通接口，则须写 <code>struct buffer : sized</code>。</p>",
        "issues": []
      },
      {
        "key": "temp.dynamic",
        "title": "接口的运行时使用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>实现类型的值可以通过普通接口使用。类引用保留对象身份，结构体保留值语义，非拥有型引用继续指向同一存储。通过接口发起的调用遵循 <a href=\"?clause=class.dispatch\">[class.dispatch]</a>，类型测试和转换遵循 <a href=\"?clause=expr.cast\">[expr.cast]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对关联类型或 <code>Self</code> 的使用逐项检查。若调用依赖未知的具体类型且无法静态检查，则该调用不合式。其他成员仍可使用。</p><pre tabindex=\"0\"><code>interface shape { fun area(): int }\nclass square(val side: int) : shape {\n    override fun area(): int = side * side\n}\nfun measure(s: shape): int = s.area()\nfun as_square(s: shape): square? = s as? square</code></pre><p class=\"aside\"><b>示例</b> <code>measure(square(3))</code> 返回 9。<code>as_square</code> 成功时，结果指向原对象。</p>",
        "issues": []
      },
      {
        "key": "class.dispatch",
        "title": "继承与分派",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>类可继承一个类，结构体可继承一个结构体。两者均可实现多个普通接口。继承关系不得成环。未声明 <code>final</code> 的类型允许派生。<code>abstract</code> 类型可留有未实现的方法。直接构造抽象类型不合式。具体类型须提供全部必需的实现。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>派生类引用可转换为基类引用并保留对象身份。对派生结构体的 <code>ref</code> 或 <code>view</code> 绑定可指向其基类子对象。成员查找使用绑定的声明类型。初始化、赋值、传参或返回时，不能仅凭继承关系隐式复制该子对象以获得独立的基类值。显式复制基类部分须有可访问且可用的复制构造函数。</p><pre tabindex=\"0\"><code>struct point2d(val x: int, val y: int)\nstruct point3d(x: int, y: int, val z: int) : point2d(x, y)\n\nfun use_point() {\n    val p = point3d(1, 2, 3)\n    val copy = point2d(p)\n    ref part: point2d = p\n}</code></pre><p class=\"aside\"><b>示例</b> <code>copy</code> 自有两个字段，<code>part</code> 指向 <code>p</code> 的两个字段。写成 <code>val copy: point2d = p</code> 则不合式。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>普通方法静态分派。<code>virtual</code> 或 <code>abstract</code> 方法、它们的重写及普通接口中不声明自身模板形参的实例方法采用虚分派。所选实现为接收者实际类型上的最终重写。直接调用能保持该结果和全部可观察效果时，允许直接调用。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>super.f(...)</code> 选择基类实现，<code>super&lt;I&gt;.f(...)</code> 选择接口 <code>I</code> 的默认实现。指定的这次调用跳过虚分派。所选方法体中的调用各自遵循相应的分派规则。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>构造或析构期间，对该对象的虚分派以当前层为上限，包括经其他函数发起的调用。访问尚未初始化的字段或调用当前层尚无具体实现的方法不合式。构造与展开见 <a href=\"?clause=storage.construct\">[storage.construct]</a> 和 <a href=\"?clause=access.dtor\">[access.dtor]</a>。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>虚方法可使用所属类型的模板形参。声明自身模板形参的方法采用静态分派，不能声明为 <code>virtual</code>、<code>abstract</code> 或 <code>override</code>。普通接口须为这类方法提供方法体，结构接口可以只提出要求。调用继承的方法模板时，从声明该方法的基类型或接口确定所属类型的模板实参。调用点显式给出的模板实参只对应方法自身的形参（<a href=\"?clause=expr.overload\">[expr.overload]</a>）。</p><pre tabindex=\"0\"><code>interface reader&lt;out T&gt; {\n    fun read(): T\n    fun read_as&lt;U&gt;(): U = read() as U\n}\nclass box&lt;T&gt;(val value: T) : reader&lt;T&gt; {\n    override fun read(): T = value\n}\nfun read_number(r: reader&lt;int&gt;): double = r.read_as&lt;double&gt;()</code></pre><p class=\"aside\"><b>示例</b> <code>read_as&lt;double&gt;</code> 静态选定，其中的 <code>read()</code> 按接收者虚分派。</p>",
        "issues": []
      },
      {
        "key": "class.override",
        "title": "重写",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>实现接口方法和重写虚方法须写 <code>override</code>。<code>final override</code> 禁止进一步重写。方法不得隐藏同签名的非虚方法。不同签名的重载与继承的重载共同参与查找。字段不可重写。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>重写须保留形参数量、顺序和传递方式。类型可按 <a href=\"?clause=class.variance\">[class.variance]</a> 变化。同一重写可同时满足多个虚方法声明，须分别满足每一个声明的要求。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>接收者的静态类型决定重载集、实参名称和默认值。重写声明可更改形参名，继承默认值且不得重新声明默认值。继承的默认值冲突见 <a href=\"?issue=O21\">O21</a>。虚分派在实参绑定后选择实现，不重新进行重载决议。</p><pre tabindex=\"0\"><code>class food {}\nclass meat : food() {}\nclass vegetable : food() {}\nclass animal {\n    virtual fun eat(portion: meat) {}\n    virtual fun eat(greens: vegetable) {}\n}\nclass dog : animal() {\n    override fun eat(item: food) {}\n}</code></pre><p class=\"aside\"><b>示例</b> 给定 <code>val d = dog()</code> 和 <code>val a: animal = d</code>，调用 <code>a.eat(portion: meat())</code>、<code>a.eat(greens: vegetable())</code> 和 <code>d.eat(item: food())</code> 均执行 <code>dog.eat</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>重写须保留可见范围及 <code>pure</code>、<code>view</code>、<code>noexcept</code> 保证，不得扩大逃逸异常集合。重写继承每个被重写声明的契约。可放宽前置条件，加强后置条件。实现须满足全部继承的保证，包括返回的引用和视图的来源限制。</p>",
        "issues": []
      },
      {
        "key": "class.variance",
        "title": "变体",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>模板实参默认不变。只有普通接口可声明协变类型形参 <code>out T</code> 或逆变类型形参 <code>in T</code>。前者允许输出位置，后者允许输入位置。同时接收和提供值的位置要求不变。嵌套的输入位置反转变体方向。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>若 <code>D</code> 到 <code>B</code> 有安全的引用转换，<code>producer&lt;out T&gt;</code> 允许 <code>producer&lt;D&gt;</code> 转为 <code>producer&lt;B&gt;</code>，<code>consumer&lt;in T&gt;</code> 允许 <code>consumer&lt;B&gt;</code> 转为 <code>consumer&lt;D&gt;</code>。每个实参须分别满足其方向要求。对象的完整类型身份保留。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>函数替代和方法重写允许更宽的形参类型和更窄的结果类型。相应方向上须有安全的子类型转换。<code>mut ref</code> 目标的类型须一致。切片、数值转换和用户定义转换均不能建立变体关系。</p>",
        "issues": []
      },
      {
        "key": "types.object",
        "title": "object 的持有与引用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>object</code> 是通用类型。满足相应的生存期和复制要求时，可通过它持有或直接访问标量、结构体、类、枚举、数组和函数类型的值。原类型无需声明基类或为此添加对象头。类型擦除保留实际类型、值语义和类对象身份。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>将值存入持有型 <code>object</code> 须有可访问且可用的复制构造函数或可复制的内置值，即使采用移动、直接构造、赋值或容器插入也如此。复制时构造所存值的副本。通过多态基类引用取得副本时，按完整对象的实际类型复制。类引用继续指向同一对象。释放所存值遵循 <a href=\"?clause=access.dtor\">[access.dtor]</a>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>通过 <code>view object</code>、<code>ref object</code> 或 <code>mut ref object</code> 访问载荷无需复制或持有它。这些访问方式保留来源的存储、权限和生存期。产生持有型副本时须执行与直接存入相同的检查，包括由被调用方复制的情形。对具体值的可写引用不能将该值替换成 <code>object</code>。替换整个槽位要求来源本身就是 <code>object</code> 存储。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>object</code> 不提供内置的相等、不等、哈希或字符串转换操作。重载决议采用操作数的静态类型，不能按两个已擦除值的运行时类型查找运算符。</p><pre tabindex=\"0\"><code>fun read_int(x: view object): int = (x as? int) ?: 0</code></pre><p class=\"aside\"><b>示例</b> 给定 <code>val a: object = 42</code> 和 <code>val b: object = 42</code>，<code>read_int(a)</code> 返回 42。若无可见且适用的相等运算符，<code>a == b</code> 不合式。</p><p class=\"aside\"><b>注</b> 试行表示用一个机器字指向共享的类型描述，另一字保存内联小值、已有引用或独立存储地址。大小、对齐及移动语义限制能否内联。动态分配受 <code>noalloc</code> 约束。此表示不规定外部 ABI。</p>",
        "issues": []
      },
      {
        "key": "types.identity",
        "title": "运行时身份和擦除指针",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>类型身份由所属包、模块、声明和包含值实参的完整模板实参决定。同一实例跨模块使用时，<code>is</code>、<code>as</code> 和 <code>as?</code> 的判断须一致。独立声明的名称或布局相同不能使其成为同一类型。互操作须有兼容的二进制接口。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>object*</code> 指向可取得载荷类型的 <code>object</code> 存储。<code>void*</code> 保存无类型地址。两者均占一个指针大小。二者之间的双向转换都须在 <code>unsafe</code> 中显式进行。地址、所存类型、权限和生存期保持不变。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>通过转换所得 <code>object*</code> 访问时须有有效且正确对齐的 <code>object</code> 存储。经 <code>void*</code> 转换地址不能创建该存储或补充缺失的类型信息（<a href=\"?clause=storage.access\">[storage.access]</a>）。</p><pre tabindex=\"0\"><code>fun round_trip(): bool {\n    var value: object = 42\n    val p: object* = &amp;value\n    unsafe {\n        val raw = p as void*\n        val restored = raw as object*\n        return (*restored) is int\n    }\n}</code></pre>",
        "issues": []
      },
      {
        "key": "temp.inst",
        "title": "按需实例化",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>翻译时检查每个定义的语法、模板模式及其与主模板的归属关系。调用确定完整模板实参后，按 <a href=\"?clause=temp.order\">[temp.order]</a> 选择一个定义。先按约束剔除不可行的候选，只实例化所选定义。将类型代入类型位置，将值代入常量位置及值表达式。其余名字按该定义所在的作用域查找。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>检查替换后的签名、函数体及调用。运算符、转换、返回路径、纯度和常量求值分别遵循普通函数的规则。替换失败或所选定义非良构时，调用非良构。不得退回其他定义。未实例化的函数体不要求其运算对所有类型均有效。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>同一主模板族与相同的有序模板实参列表确定同一个函数实例。类型按类型身份比较，值按转换后的值比较。显式指定或推导、调用所在的文件及运行时实参均不影响实例身份。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>实例的签名在检查其函数体前可用。递归调用可指称同一实例。需要不同实参列表时，重新进行专用化选择。实现必须说明实例化的资源限制，并在超过限制时给出诊断。编译期求值的限制另见 <a href=\"?clause=expr.constant\">[expr.constant]</a>。</p>",
        "issues": []
      },
      {
        "key": "temp.if",
        "title": "编译期分支与类型判断",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>if constexpr</code> 的条件须为编译期 <code>bool</code>，需要替换时按替换后的条件判断。导入 <code>std.type_traits</code> 后可以用 <code>is_same&lt;T, U&gt;()</code> 测试类型身份（<a href=\"?clause=lib.type.traits\">[lib.type.traits]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>条件为真时选择第一分支，否则选择 <code>else</code> 分支。若所选分支不存在，该语句不执行任何操作。两个分支均须符合语法。未选分支不进行名字查找、类型检查或实例化，也不参与返回路径、副作用和常量求值的判定。普通 <code>if</code> 的两个分支均须通过语义检查。</p><pre tabindex=\"0\"><code>consteval fun factorial&lt;val N: int&gt;(): int {\n    if constexpr (N == 0) return 1\n    else return N * factorial&lt;N - 1&gt;()\n}</code></pre><p class=\"aside\"><b>示例</b> <code>factorial&lt;5&gt;()</code> 在翻译期间得到 120。在 <code>factorial&lt;0&gt;</code> 中，递归调用所在的分支被舍弃，不会请求 <code>factorial&lt;-1&gt;</code>。</p>",
        "issues": []
      },
      {
        "key": "temp.value",
        "title": "非类型模板实参",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>值形参的类型可以是整数、字符、布尔、浮点、枚举、字符串、结构体或指针类型。<code>val N: auto</code> 采用实参的静态类型。每个实参必须是常量表达式。指定类型时先按该类型转换，转换失败、整数越界或依赖运行时状态均使程序非良构。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在类型标注中，<code>sizeof(T)</code> 和 <code>alignof(T)</code> 可以用作值实参。在替换 <code>T</code> 后按目标平台的布局求值。被查询类型的存储大小须已知且非零。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>实参的身份由转换后的类型和值共同决定。整数、字符、布尔和枚举按值比较。浮点数按目标类型的位表示比较，故正零和负零不同。字符串按编码和全部码元比较，包括内嵌零。结构体按类型及声明顺序逐字段递归比较，忽略填充字节。每个字段都必须满足本条的要求。不得调用用户定义的相等运算符。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>指针实参可以为空，或指称具有静态存储期的具名对象。非空指针按所指对象的声明身份比较。临时量、局部自动对象、字符串字面量的地址以及由整数构造的地址不得作为实参。实例身份不依赖编译器进程中的地址。</p><pre tabindex=\"0\"><code>enum Color { Red, Green, Blue }\n\nfun channel&lt;val C: Color&gt;(): int = 0\nfun channel&lt;Color.Green&gt;(): int = 1\nfun channel&lt;Color.Blue&gt;(): int = 2\n\nfun factor&lt;val K: double&gt;(x: double): double = K * x\nfun label&lt;val S: string&gt;(): string = S</code></pre><p class=\"aside\"><b>示例</b> <code>factor&lt;0.5&gt;(8.0)</code> 的值为 4.0。两次使用内容相同的字符串调用 <code>label</code> 选择同一实例。</p>",
        "issues": []
      },
      {
        "key": "temp.struct",
        "title": "结构体模板",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>类型实参可带前缀 <code>view</code> 或 <code>mut</code>。省略修饰符的具体类型实参与相应的 <code>mut</code> 实参具有相同身份。<code>view</code> 实参具有不同身份。将只读类型实参代入 <code>T</code> 时，类型为 <code>T</code> 的字段只读，<code>T*</code> 成为指向只读对象的指针。继续传递该类型形参时保留只读限制。</p><p class=\"aside\"><b>示例</b> 在 <code>view span&lt;int&gt;</code> 中，区间描述符只读，元素可写。在 <code>span&lt;view int&gt;</code> 中，元素只读。后者与 <code>span&lt;mut int&gt;</code> 是不同类型。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>结构体名后的模板模式按 <a href=\"?clause=temp.decl\">[temp.decl]</a> 引入主模板、全特化或偏特化。构造调用可省略模板实参列表。若预期类型为同一模板的实例，使用该实例的实参。否则，对逐字段构造，可按 <a href=\"?clause=temp.deduct\">[temp.deduct]</a> 将主模板的字段类型与对应实参匹配。显式模板实参不受预期类型影响。按 <a href=\"?clause=temp.order\">[temp.order]</a> 选定唯一定义后才代入字段类型。专用化可以改变字段的数量、名字、顺序和类型。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>同一主模板与相同的有序实参确定同一类型。不同实例即使具有相同布局也属于不同类型。构造遵循 <a href=\"?clause=storage.construct\">[storage.construct]</a>。字段类型必须满足普通结构体的存储规则，按值递归包含自身的实例非良构。</p><pre tabindex=\"0\"><code>struct Pair&lt;T, U&gt; { val first: T, val second: U }\nstruct Pair&lt;T, T&gt; { val left: T, val right: T }\n\nfun first(p: Pair&lt;int, double&gt;): int = p.first</code></pre><p class=\"aside\"><b>示例</b> <code>Pair&lt;int, int&gt;(3, 4)</code> 选择偏特化，字段为 <code>left</code> 和 <code>right</code>。</p>",
        "issues": []
      },
      {
        "key": "temp.pack",
        "title": "参数包、展开与遍历",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>模板模式列表的末项可以用 <code>T...</code> 声明类型形参包，或用 <code>val N: int...</code> 声明值形参包。包可以为空。函数形参列表的末项 <code>args: T...</code> 为类型包的每一项声明一个独立形参。省略类型实参时按对应函数实参逐项推导，保留顺序和重复项。显式给出的类型前缀只约束对应位置。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>args: view T...</code> 中每个形参按 <a href=\"?clause=access.view\">[access.view]</a> 只读访问对应实参。指针保留对所指对象的访问权限。经此形参取得的地址及其副本的生存期不得超出允许的来源。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>末尾形参 <code>args: mut T...</code> 授予对每一项实参的写权限。各实参必须满足替换后相应类型的访问要求，且各实参的存储范围不得重叠。通过包中某一项赋值会更新对应的实参。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在函数实参或模板实参列表中，<code>args...</code> 在原位置依次插入各项。空包插入零项。<code>args.length</code> 是类型为 <code>int</code> 的编译期常量。包本身没有运行时数组表示。未展开的包不能用作单个值或类型。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>for (x in args)</code> 语句按 <a href=\"?clause=temp.for\">[temp.for]</a> 依次为各实参展开一次。名称 <code>x</code> 表示当前元素，保留其类型。原调用只对各实参求值一次。各值可在运行时提供。</p><pre tabindex=\"0\"><code>fun forward&lt;T...&gt;(args: T...): int = count(args...)\nfun count&lt;T...&gt;(args: T...): int = args.length\n\nfun total&lt;T...&gt;(args: T...): int {\n    var result = 0\n    for (x in args) result += x\n    return result\n}</code></pre>",
        "issues": []
      },
      {
        "key": "temp.for",
        "title": "编译期循环",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>for constexpr (name in source)</code> 展开整数范围、形参包、反射序列、标准库的 <code>sequence</code> 或使用默认分配器的 <code>vector</code>。遍历顺序和元素须在编译期确定。惰性序列在展开前收集一次。按顺序为每一项在独立作用域内实例化循环体。空序列不实例化循环体。遍历函数形参包的 <code>for (x in args)</code> 也适用此规则。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>遍历普通值时，绑定为编译期常量。遍历类型包时，绑定表示当前类型。遍历描述序列时，绑定表示当前描述。各次迭代的类型可以不同。展开所得的语句仍可在运行时执行。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>break</code>、<code>break expression</code>、<code>continue</code> 和 <code>return</code> 遵循 <a href=\"?clause=stmt.jump\">[stmt.jump]</a>。编译期确定必达的跳转阻止被跳过的语句实例化。必达的 <code>break</code> 阻止后续迭代的实例化。必达的 <code>continue</code> 跳过本次迭代的剩余部分。依赖运行时条件的跳转不抑制实例化。</p><pre tabindex=\"0\"><code>fun prefix_sum(n: int): int {\n    var total = 0\n    for constexpr (i in 0..&lt;8) {\n        if constexpr (i == 4) break\n        if (i &gt;= n) break\n        total += i\n    }\n    return total\n}</code></pre><p class=\"aside\"><b>示例</b> 仅 <code>i</code> 从 0 到 3 的迭代实例化加法。<code>prefix_sum(2)</code> 返回 1，<code>prefix_sum(8)</code> 返回 6。</p>",
        "issues": []
      },
      {
        "key": "temp.reflect",
        "title": "编译期反射",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>typeof(T)</code> 表示指定类型的编译期描述，保留模板实例的完整实参。<code>typeof(expr)</code> 检查表达式而不求值，描述其静态类型。两种形式均不查询值的运行时类型。<code>T.fields</code> 保留静态成员查找的通常含义。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>类型描述提供 <code>name</code>、<code>size</code>、<code>alignment</code>、直接基类 <code>base</code>、实现的 <code>interfaces</code> 和 <code>template_arguments</code>。<code>fields</code>、<code>methods</code>、<code>constructors</code> 包含查询点可见的声明，包括按 <a href=\"?clause=class.friend\">[class.friend]</a> 授权的声明。<code>all_fields</code>、<code>all_methods</code>、<code>all_constructors</code> 取消可见性过滤。序列提供 <code>length</code>，并支持 <a href=\"?clause=temp.for\">[temp.for]</a>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>每个反射序列都满足 <code>std.collections</code> 中的 <code>iterable&lt;T&gt;</code>（<a href=\"?clause=lib.iterable\">[lib.iterable]</a>）。空序列也保留元素类型。函数、字段、方法、构造函数及参数各有对应的描述符类型。接口、变体、模板实参和未按类型筛选的注解按类型描述符遍历。展开循环时，值实参和注解仍绑定为各自的常量。<code>annotations.get_all&lt;T&gt;()</code> 直接以 <code>T</code> 为元素类型。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>反射序列、描述符以及保留它们的迭代器和惰性序列只能在编译期使用。<code>filter</code> 和 <code>map</code> 按需调用回调。<code>for constexpr</code> 按遍历顺序展开结果，<code>to_vector()</code> 立即收集元素。常量求值结束后，后续常量求值只能读取保留的存储。名称、计数等可在运行期表示的结果可用于普通表达式。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>类型描述可作调用的显式类型模板实参，也可在 <code>using</code> 中指称类型（<a href=\"?clause=types.named\">[types.named]</a>）。例如，在枚举字段的 <code>for constexpr</code> 中，<code>is_same&lt;field.type, int&gt;()</code> 比较字段的声明类型与 <code>int</code>。其他种类的描述不能作类型实参。描述无需运行期存储。此规则不授予访问被描述对象的权限。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>别名声明中的 <code>typeof</code> 查询操作数的静态类型，不对操作数求值。若操作数为调用，则按实参选择重载。变量或函数可在别名之后声明。若其类型依赖该别名，则先从初始化式或返回操作数推导候选类型（<a href=\"?clause=expr.call\">[expr.call]</a>），再用该类型检查声明和查询。查询结果须与候选类型一致。此规则不允许读取尚未初始化的值。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>例如，给定 <code>using T = typeof(get_value())</code>，定义 <code>fun get_value(): T = 42</code> 确定 <code>T</code> 为 <code>int</code>。若仅有定义 <code>fun get_value(): T = get_value()</code>，则没有类型来源，程序非良构。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>对 <code>typeof(T)</code> 可按 <code>T</code> 推导模板实参。仅从反射属性的结果不能反推其输入类型。例如，<code>element_type&lt;T&gt;</code> 不能单独确定 <code>T</code>。若从其他实参推导出 <code>T</code>，则代入后检查所得类型。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a><code>kind</code> 给出解析别名后的类型类别字符串。可能的取值为<code>void</code>、<code>bool</code>、<code>character</code>、<code>integer</code>、<code>float</code>、<code>distinct</code>、<code>enum</code>、<code>pointer</code>、<code>function</code>、<code>fixed_array</code>、<code>array</code>、<code>optional</code>、<code>string_view</code>、<code>string</code>、<code>class</code>、<code>interface</code>、<code>data_enum</code>、<code>union</code>、<code>struct</code>和<code>other</code>。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a><code>is_scalar</code>、<code>is_struct</code>、<code>is_distinct</code>、<code>is_unsigned</code>、<code>is_polymorphic</code>、<code>has_base</code>、<code>is_complete</code> 和 <code>has_storage</code> 分别查询标量、普通结构体、独立类型、无符号性、多态性、直接基类、定义完整性和已知的非零存储大小。<code>contains_reference</code> 递归检查是否含有引用字段。整数及字符的 <code>bit_width</code> 给出位宽。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a>谓词 <code>has_fieldwise_constructor</code> 标识具有下述构造方式的无基类普通结构体。每个存储字段均可由相应实参直接初始化，无须执行 <code>init</code> 块。此查询不授予字段访问权限。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a><code>underlying_type</code> 给出独立类型的底层类型或普通枚举的 <code>int</code> 类型。<code>element_type</code> 给出指针的目标类型、数组元素类型或可选类型的载荷类型。<code>extent</code> 给出固定数组的元素数。<code>variants</code> 按声明顺序列出数据枚举的各分支类型，对其他类型为空。<code>variant_name</code> 给出具体分支类型的非限定标识符，对其他类型（包括所属的数据枚举类型）返回空字符串。独立类型模板的 <code>template_arguments</code> 保留其类型实参和值实参。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a>对完整的非 <code>void</code> 值类型，<code>copy_constructor</code>、<code>move_constructor</code> 和 <code>destructor</code> 分别描述该值的复制构造、移动构造和析构操作。操作描述提供 <code>declaring_type</code>、<code>is_implicit</code>、<code>is_defaulted</code>、<code>is_explicit</code>、<code>is_deleted</code> 和 <code>is_trivial</code>。隐式声明的操作仍可能因子对象而删除或非平凡。显式要求默认实现与隐式声明有别。对类类型，查询针对所存引用的生存期。操作描述不能调用。</p><p id=\"p14\"><a class=\"para\" href=\"#p14\">14</a>字段的 <code>is_reference</code> 表示字段是否引用存储位置。结构体或联合体字段的 <code>offset</code> 是相对于声明该字段的类型起始位置的字节偏移。不适用于该描述的属性查询非良构。</p><p id=\"p15\"><a class=\"para\" href=\"#p15\">15</a>字段包含继承字段和静态字段。先枚举基类，同一类型内按声明顺序枚举。方法包含继承的方法、方法模板和每个不同的重载。每个方法模板声明只列一次，与实例化次数无关。重写取代被重写的声明，同时重写多个声明也只列一次。基类描述保留原声明。构造函数仅限所查询类型自身。隐式字段构造函数的可见性要求所有必须显式传参的字段均可访问。</p><p id=\"p16\"><a class=\"para\" href=\"#p16\">16</a>字段描述提供 <code>name</code>、<code>type</code>、<code>declaring_type</code>、<code>is_static</code> 和 <code>is_mutable</code>。方法描述提供 <code>name</code>、<code>return_type</code>、<code>parameters</code>、<code>declaring_type</code>、<code>is_virtual</code> 和 <code>is_static</code>。形参描述提供 <code>name</code>、<code>type</code> 和 <code>has_default</code>。具有访问控制的声明提供 <code>visibility</code>。</p><p id=\"p17\"><a class=\"para\" href=\"#p17\">17</a><code>field.get(obj)</code>、<code>field.set(obj, value)</code>、<code>method.invoke(obj, args...)</code> 和 <code>constructor.invoke(args...)</code> 在编译期解析为相应的字段访问、调用或构造。静态方法省略接收者。对方法模板调用 <code>invoke</code> 时，可按普通调用规则显式指定或推导模板实参。查询未实例化签名中的类型时，该类型须能独立于方法自身的模板形参确定。保留普通求值规则、副作用和虚分派。查询元数据无需 <code>unsafe</code>，本身不授予访问权限。仅作查询无需运行时成员表或名称字符串。</p><p id=\"p18\"><a class=\"para\" href=\"#p18\">18</a>在操作位置检查访问权限。显式 <code>unsafe</code> 可绕过反射访问的可见性检查，不改变普通具名成员查找、类型检查、写权限、别名限制或生存期。不能用反射改写已初始化的 <code>val</code>。</p><pre tabindex=\"0\"><code>fun print_fields&lt;T&gt;(obj: view T) {\n    for constexpr (field in typeof(T).fields) {\n        if constexpr (!field.is_static) {\n            println(field.name, \" = \", field.get(obj))\n        }\n    }\n}</code></pre><p class=\"aside\"><b>示例</b> 当 <code>println</code> 可见时，各调用输出 <code>T</code> 的可见实例字段。编译期完成字段选择。字段读取和输出发生在执行 <code>print_fields</code> 时。</p>",
        "issues": []
      },
      {
        "key": "temp.annotation",
        "title": "编译期注解",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>注解给声明附加一个有类型的常量。<code>annotation struct</code> 必须有主构造函数，字段只能是公开的 <code>val</code>，不能有类型参数或结构体主体。空参数列表声明标记注解。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>每组注解用方括号括起，写在所修饰的声明或参数之前。注解用可带限定的名字指明类型，按 <a href=\"?clause=expr.args\">[expr.args]</a> 提供常量实参。省略实参列表等同于传入零个实参。各组内及组间的注解均保留源码顺序。只有定义时标有 <code>[repeatable]</code> 的注解类型才可在同一声明上重复出现。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>内置注解 <code>[primitive]</code> 不接受实参，可用于顶层函数或命名空间指令。标在命名空间上时，它适用于本次编译中直接属于该命名空间的所有顶层函数，包括其他文件中的声明，不传递到子命名空间。该注解只影响编辑器的候选推荐，不改变可见性、重载决议、调用约定或代码生成，也不产生可反射的注解实例。</p><p class=\"aside\"><b>注</b> 编辑器默认不为原语函数推荐自动导入。直接导入其命名空间后，或显式输入 <code>::</code> 和命名空间路径时，编辑器可列出这些函数。若同名重载中有普通函数，仍可推荐该名字。</p><pre tabindex=\"0\"><code>annotation struct route(val path: string, val method: string = \"GET\")\nannotation struct body()\n\n[route(\"/demo\")]\nclass demo {\n    [route(method: \"POST\", path: \"/upload\")]\n    fun post([body] value: int): int = value\n}</code></pre><p class=\"aside\"><b>示例</b> <code>typeof(demo).annotations.get&lt;route&gt;().method</code> 为 <code>\"GET\"</code>。成员函数有自己的路由，方法为 <code>\"POST\"</code>。其参数描述符带有 <code>body</code> 注解。</p>",
        "issues": []
      },
      {
        "key": "temp.annotation.query",
        "title": "查询注解",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>类型、字段、方法、构造函数、参数和顶层函数的描述符提供编译期序列 <code>.annotations</code>（<a href=\"?clause=temp.reflect\">[temp.reflect]</a>）。其 <code>length</code> 统计全部注解，重复项分别计数。<code>has&lt;T&gt;()</code> 判断是否至少有一个类型为 <code>T</code> 的注解。<code>get&lt;T&gt;()</code> 返回唯一匹配的常量，匹配零项或多项时程序非良构。<code>get_all&lt;T&gt;()</code> 按源码顺序给出全部匹配项，结果可以为空。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>current_package.functions</code> 枚举当前模块的普通顶层函数定义。私有函数仅包括查询所在文件中的定义。枚举跳过模板、扩展函数、运算符和外部声明。在函数描述符上调用 <code>invoke</code> 遵循普通调用规则。编译期查询无需运行时注册表。</p><pre tabindex=\"0\"><code>import std.collections\n\n[repeatable]\nannotation struct tag(val name: string)\n\n[tag(\"math\"), tag(\"fast\")]\nfun addition(): int = 2 + 2\n\nfun main(): int {\n    var result = 0\n    constexpr val tagged = current_package.functions.filter { it.annotations.has&lt;tag&gt;() }\n    for constexpr (fn in tagged) {\n        for constexpr (label in fn.annotations.get_all&lt;tag&gt;()) {\n            if constexpr (label.name == \"fast\") result += fn.invoke()\n        }\n    }\n    return result\n}</code></pre><p class=\"aside\"><b>示例</b> 循环在编译期展开（<a href=\"?clause=temp.for\">[temp.for]</a>）。只有第二个标签选中对 <code>addition</code> 的调用。程序运行时，<code>main</code> 返回 4。</p>",
        "issues": []
      },
      {
        "key": "temp.fold",
        "title": "折叠表达式",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>设包 <code>p</code> 依次含有 a、b、c，<code>op</code> 表示同一个二元运算符。圆括号是语法的一部分。运算符按普通表达式的类型、求值顺序及短路规则解释。</p><pre tabindex=\"0\"><code>(... op p)        // (a op b) op c\n(p op ...)        // a op (b op c)\n(z op ... op p)   // ((z op a) op b) op c\n(p op ... op z)   // a op (b op (c op z))</code></pre><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>有初值的空包折叠产生初值。无初值且只有一项时产生该项。无初值的空包仅允许逻辑与和逻辑或，结果分别为真和假。不同位置的运算符必须相同。</p><pre tabindex=\"0\"><code>fun sum&lt;T...&gt;(args: T...): int = (0 + ... + args)\nconsteval fun product&lt;val N: int...&gt;(): int = (1 * ... * N)</code></pre><p class=\"aside\"><b>示例</b> <code>sum()</code> 得到 0，<code>product&lt;2, 3, 4&gt;()</code> 得到 24。</p>",
        "issues": []
      },
      {
        "key": "temp.class",
        "title": "类、对象与类模板",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>class</code> 声明具名引用类型。每次成功的逐字段构造产生具有独立身份的新对象（<a href=\"?clause=storage.construct\">[storage.construct]</a>）。引用非空；构造、赋值和传参不隐式复制对象。只要仍可通过有效的持有引用到达类对象，其生存期就自动延长。非拥有型引用的有效期遵循 <a href=\"?clause=storage.access\">[storage.access]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>类内字段名须唯一。<code>val</code> 字段只在构造期间初始化。通过可写路径可以写入 <code>var</code> 字段。<code>val b = a</code> 固定 <code>b</code> 保存的引用，保留对对象的原有权限。无重载时，同一类的引用用 <code>==</code> 比较对象身份，<code>!=</code> 取反。类引用不能用作值模板实参。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>类模板采用 <a href=\"?clause=temp.struct\">[temp.struct]</a> 的身份、特化与替换规则。主模板与各特化均须为类。类模板形参不变。基类列表可以传递或固定模板实参。分配和访问可变状态受 <a href=\"?clause=effect.pure\">[effect.pure]</a> 约束。</p><pre tabindex=\"0\"><code>class Box&lt;T&gt; { var value: T }\nclass Box&lt;bool&gt; { var flag: bool }\n\nfun shared(): int {\n    val a = Box&lt;int&gt;(1)\n    val b = a\n    b.value = 2\n    return a.value\n}</code></pre><p class=\"aside\"><b>示例</b> <code>shared()</code> 返回 2。另一次构造 <code>Box&lt;int&gt;(2)</code> 所得对象与 a 不同。<code>Box&lt;bool&gt;</code> 的字段名为 <code>flag</code>。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "运算符与求值",
    "lead": "优先级和结合性决定分组。求值规则决定对哪些操作数求值。",
    "clauses": [
      {
        "key": "expr.general",
        "title": "优先级与结合性",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>优先级自上而下递减。前缀运算符、<code>?:</code>、条件选择和赋值自右向左结合。同一行的其他二元运算符自左向右结合。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>层次</strong></th><th><strong>运算符</strong></th><th><strong>含义</strong></th></tr><tr><td>后缀</td><td><code>() [] . ?. ?[i] !! ++ --</code></td><td>调用、访问、检查或更新。</td></tr><tr><td>前缀</td><td><code>+ - ! ~ &amp; * ++ --</code> <code>unsafe</code> <code>await</code></td><td>一元运算、不安全上下文或等待。</td></tr><tr><td>转换</td><td><code>as as?</code></td><td><a href=\"?clause=expr.cast\">[expr.cast]</a></td></tr><tr><td>乘性</td><td><code>* / %</code></td><td>取余要求整数。</td></tr><tr><td>加性</td><td><code>+ -</code></td><td>数字运算或字符串拼接。</td></tr><tr><td>移位</td><td><code>&lt;&lt; &gt;&gt;</code></td><td>结果采用左侧类型。</td></tr><tr><td>比较</td><td><code>== != &lt; &lt;= &gt; &gt;=</code> <code>&lt;=&gt; is !is</code></td><td>比较或类型测试。</td></tr><tr><td>合取</td><td><code>&amp; &amp;&amp;</code></td><td>仅 <code>&amp;&amp;</code> 短路。</td></tr><tr><td>析取</td><td><code>| ^ ||</code></td><td>仅 <code>||</code> 短路。</td></tr><tr><td>空值合并</td><td><code>?:</code></td><td><a href=\"?clause=except.optional\">[except.optional]</a></td></tr><tr><td>条件选择</td><td><code>? :</code></td><td><a href=\"?clause=expr.control\">[expr.control]</a></td></tr><tr><td>赋值</td><td><code>= += -= *= /= %=</code> <code>&lt;&lt;= &gt;&gt;= &amp;= |= ^=</code></td><td><a href=\"?clause=expr.assign\">[expr.assign]</a></td></tr></table></div>",
        "issues": []
      },
      {
        "key": "expr.eval",
        "title": "操作数类型与求值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>除移位外，内置算术和比较使用共同操作数类型。整数常量的值在另一整数操作数类型的范围内时可采用该类型。其他情形适用 <a href=\"?clause=types.general\">[types.general]</a> 和 <a href=\"?clause=expr.conversion\">[expr.conversion]</a>。普通比较产生 <code>bool</code>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>两个操作数均须类型正确。<code>&amp;&amp;</code> 的左操作数为假或 <code>||</code> 的左操作数为真时，跳过右操作数。其他条件求值见 <a href=\"?clause=expr.control\">[expr.control]</a> 和 <a href=\"?clause=except.optional\">[except.optional]</a>。</p>",
        "issues": []
      },
      {
        "key": "expr.operator",
        "title": "运算符声明",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>命名空间和类型均可声明 <code>operator</code>（<a href=\"?clause=grammar.operator\">[grammar.operator]</a>）。按源码顺序将操作数声明为带类型的形参。类型内的 <code>[]</code>、<code>[]=</code> 和 <code>()</code> 可以使用隐式接收者。命名空间作用域须显式声明接收者。运算符模板和约束遵循 <a href=\"?clause=temp.decl\">[temp.decl]</a> 和 <a href=\"?clause=temp.constraints\">[temp.constraints]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>前缀运算符接受一个操作数，二元运算符接受两个操作数。至少一个操作数须涉及用户类型。除 <code>&lt;=&gt;</code> 外的比较和逻辑非 <code>!</code> 返回 <code>bool</code>。普通赋值、取地址、短路逻辑、成员选择、可选值操作和条件选择保留内置语义。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>按 <a href=\"?clause=expr.overload\">[expr.overload]</a> 将可见的类型内声明和命名空间声明纳入同一候选集。声明位置不提供优先级。精确匹配优先于转换。无法消除歧义时不合式。操作数顺序有意义。交换顺序须有适用于该顺序的声明。</p><pre tabindex=\"0\"><code>struct vector2(val x: double, val y: double) {\n    operator *(v: vector2, s: double): vector2 = vector2(v.x * s, v.y * s)\n    operator *(s: double, v: vector2): vector2 = v * s\n}</code></pre><p class=\"aside\"><b>示例</b> 第二个方法体中的 <code>v * s</code> 调用第一个重载。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>结合规则见 <a href=\"?clause=expr.general\">[expr.general]</a>。按源码顺序对每个操作数求值一次。适用所选声明的形参、结果、契约规则和调用上下文的限制。用运算符语法调用声明。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>存在适用的显式重载时优先于派生操作。<code>==</code> 通过取反提供 <code>!=</code>。算术、位运算和移位运算符按 <a href=\"?clause=expr.assign\">[expr.assign]</a> 提供相应的复合赋值。不能由复合赋值反推二元运算，也不能由加减推导 <code>++</code> 或 <code>--</code>。</p>",
        "issues": []
      },
      {
        "key": "expr.compare",
        "title": "相等与排序",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>以 <code>= default</code> 结尾的显式 <code>operator ==</code> 定义先比较基类，再按声明顺序比较实例字段。遇到首个不等分量时停止。每个比较都须可用，失败时指出基类或字段。对模板在实例化比较时检查此要求。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>排序须有声明。用户定义的 <code>&lt;=&gt;</code> 返回 <code>ordering</code>。<code>less</code> 使 <code>&lt;</code> 和 <code>&lt;=</code> 成立，<code>equal</code> 使 <code>&lt;=</code> 和 <code>&gt;=</code> 成立，<code>greater</code> 使 <code>&gt;</code> 和 <code>&gt;=</code> 成立，<code>unordered</code> 使四个关系均为假。其他派生关系均为假。字段顺序不提供隐式排序，<code>&lt;=&gt;</code> 不提供相等运算符。</p>",
        "issues": []
      },
      {
        "key": "expr.conversion",
        "title": "转换运算符",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>operator(x: A): B</code> 定义 <code>A</code> 到 <code>B</code> 的转换。未声明 <code>explicit</code> 时允许隐式转换。两种形式都参与 <code>as</code> 和 <code>as?</code>。同一隐式转换可用于初始化、赋值、传参、返回及内置运算符匹配。一次隐式转换序列至多经过一个用户定义转换。精确匹配优先，转换有歧义时不合式。</p><pre tabindex=\"0\"><code>struct meters(val value: double) {\n    operator(x: double): meters = meters(x)\n    explicit operator(x: meters): double = x.value\n}</code></pre><p class=\"aside\"><b>示例</b> <code>val distance: meters = 2.5</code> 调用第一个运算符。<code>distance as double</code> 调用第二个。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>as</code> 和 <code>as?</code> 选择同一转换运算符。<code>as</code> 传播转换异常。<code>as?</code> 在处理范围外对源表达式求值一次，随后按 <code>try?</code> 规则（<a href=\"?clause=except.optional\">[except.optional]</a>）处理转换抛出的可捕获异常。若运算符返回引用，<code>as?</code> 将所引用的值复制到可选结果中。转换或该次复制抛出的可捕获异常产生空值，不向外传播。</p>",
        "issues": []
      },
      {
        "key": "expr.subscript",
        "title": "下标读写和调用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>operator []</code> 接受一个或多个下标进行读取。<code>operator []=</code> 接受下标及其后的待存值。写入时优先采用适用的 <code>[]=</code>，其次才通过 <code>[]</code> 返回的引用写入。没有 <code>[]=</code> 时，<code>[]</code> 须通过 <code>mut ref</code> 提供可写位置才能写入。仅有 <code>[]=</code> 不能读取。<code>operator ()</code> 处理调用语法。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>复合赋值、自增或自减对接收者和每个下标只求值一次，读取旧值、执行运算，再将新值存回同一位置。配对的读写运算符可以表示紧凑存储的位，无需暴露对该位的引用。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>取地址或将引用绑定到元素须有实际存储。指向结构体元素的可写引用允许 <code>points[i].x = 42</code>。读取产生独立结构体值时，即使定义了写运算符，该赋值也不合式。调用方可以修改独立变量后将其赋回。</p>",
        "issues": []
      },
      {
        "key": "expr.deref",
        "title": "通过解引用查找成员",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>p.member</code> 从 <code>p</code> 开始查找。<code>(*p).member</code> 先显式解引用一次，再开始查找。每步考虑当前类型的成员、内置操作和扩展。仅在找不到该名称时，才能经返回 <code>ref T</code> 或 <code>mut ref T</code> 的一元 <code>operator *</code> 继续查找。按值返回的结果只参与显式解引用。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在首个包含该名称的层次停止。该层的权限检查或实参匹配失败时不再继续搜索。歧义和循环均不合式。每一步保留显式解引用的权限和生存期。此规则仅用于成员查找。<code>p = x</code> 替换包装对象，<code>*p = x</code> 向显式解引用一层后的位置赋值。</p>",
        "issues": []
      },
      {
        "key": "expr.integer",
        "title": "整数算术",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>若结果类型的位宽为 <i class=\"math\">N</i>，则整数算术的结果为该类型中与精确结果模 <i class=\"math\">2<sup>N</sup></i> 同余的唯一值。有符号类型和无符号类型均适用此规则。常量求值和运行时求值遵循相同的规则。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对于整数 <i class=\"math\">x</i> 和非零整数 <i class=\"math\">y</i>，令 <i class=\"math\">q</i> 为 <i class=\"math\">x/y</i> 向零截断所得的数学整数。<code>x / y</code> 的精确结果为 <i class=\"math\">q</i>，<code>x % y</code> 的精确结果为 <i class=\"math\">x-qy</i>。非零余数与 <i class=\"math\">x</i> 同号。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>若可证明到达整数除法或取余时除数为零，则程序非良构（<a href=\"?clause=effect.inference\">[effect.inference]</a>）。若该运算必须在常量求值中执行，则程序非良构。运行时除数为零，在故障保护范围内报告 <code>system_fault.integer_divide_by_zero</code>（<a href=\"?clause=except.handle\">[except.handle]</a>），在范围外触发陷阱。</p><p class=\"aside\"><b>示例</b> <code>-17 % 5</code> 的值为 <i class=\"math\">-2</i>。有符号整数类型的最小值除以 <i class=\"math\">-1</i>，所得商仍为该最小值，余数为零。</p>",
        "issues": []
      },
      {
        "key": "expr.cast",
        "title": "类型测试与显式转换",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>x as T</code> 转换为 <code>T</code>。<code>x as? T</code> 成功时产生有值的 <code>T?</code>，检查失败时产生空值。先对 <code>x</code> 求值一次，再检查。源表达式求值的异常正常传播。编译期已知的检查失败也是 <code>as?</code> 的合法空结果。<code>T(...)</code> 表示构造。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>用 <code>as</code> 转为浮点格式时舍入到最近值，中点取偶。浮点数转整数时先向零截断，再限制在目标范围内。正、负无穷分别得到上界、下界。NaN 得到零。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>用 <code>as</code> 显式进行整数转换时，结果为目标类型中与源值模 <i class=\"math\">2<sup>N</sup></i> 同余的唯一值，<i class=\"math\">N</i> 为目标位宽。缩窄时保留低 <i class=\"math\">N</i> 位。拓宽时有符号数作符号扩展，无符号数作零扩展。<code>bool</code> 转为整数时，<code>false</code> 取零，<code>true</code> 取一。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>数值 <code>as?</code> 要求能精确表示实际值。非整数值、无穷和 NaN 均不能精确转换为整数。负零可转换为整数零。浮点类型之间保留零和无穷的符号。NaN 仍为 NaN，不保证保留载荷位。</p><p class=\"aside\"><b>示例</b> <code>3.75 as int</code> 得到 3。<code>3.75 as? int</code>、<code>300 as? uint8</code> 和 <code>16777217 as? float</code> 为空。<code>42.0 as? int</code> 包含 42。<code>-1 as uint8</code> 得到 255。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>x is T</code> 按 <code>x</code> 的实际类型或活跃成员测试是否属于 <code>T</code>。<code>x !is T</code> 对该测试取反。两者均不调用用户定义转换。模板约束的 <code>T is I</code> 测试见 <a href=\"?clause=temp.interface\">[temp.interface]</a>。成功的测试可收窄稳定表达式在该路径上的静态类型（<a href=\"?clause=except.optional\">[except.optional]</a>）。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>运行时转换可以恢复派生类型或实际对象实现的其他接口。转换使用完整的运行时类型身份（<a href=\"?clause=types.identity\">[types.identity]</a>），保留类的对象身份。<code>as</code> 的运行时类型检查失败时抛出可捕获异常。构造值结果所需的复制操作也可能抛出异常。源表达式求值完成后，<code>as?</code> 对这两类可捕获的失败都返回无值。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>用 <code>as</code> 或 <code>as?</code> 形成新的指针值不要求 <code>unsafe</code>。通过结果访问存储的要求见 <a href=\"?clause=storage.safety\">[storage.safety]</a>。检查形式验证对齐和可核实的存储范围。失败时返回空值。成功不能证明存在活跃的目标类型对象。调用方仍须保证访问有效。两种形式都不提升权限或延长生存期。</p>",
        "issues": []
      },
      {
        "key": "expr.bits",
        "title": "移位与位区间",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>位宽为 <i class=\"math\">N</i> 的整数从最低有效位起依次编号为 <i class=\"math\">0</i> 至 <i class=\"math\">N-1</i>。按位运算作用于全部 <i class=\"math\">N</i> 位。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对于 <code>x &lt;&lt; k</code> 和 <code>x &gt;&gt; k</code>，两个操作数均须为整数，类型可以不同。结果类型与 <code>x</code> 相同。移位量为区间 <i class=\"math\">[0,N)</i> 内与 <code>k</code> 模 <i class=\"math\">N</i> 同余的整数，其中 <i class=\"math\">N</i> 为 <code>x</code> 的位宽。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>左移以零填充低位。右移时，若 <code>x</code> 具有有符号类型，则以原符号位填充高位，否则以零填充。移出范围的位丢弃。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>整数的位下标和切片端点须为确定表达式类型时已知的整数常量。<code>x[i]</code> 要求 <i class=\"math\">0≤ i&lt;N</i>，结果为 <code>bool</code>，第 <i class=\"math\">i</i> 位为一时为真。<code>x[a..&lt;b]</code> 要求 <i class=\"math\">0≤ a&lt;b≤ N</i>，结果为位宽 <i class=\"math\">b-a</i> 的无符号整数，其第 <i class=\"math\">i</i> 位取自 <code>x</code> 的第 <i class=\"math\">a+i</i> 位。<code>x[a..b]</code> 包含右端点，等价于 <code>x[a..&lt;(b + 1)]</code>。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对 <code>x</code> 只求值一次。若 <code>x</code> 是可写的整数存储，则可对选中的位赋值。按目标类型执行通常的赋值转换，写回时保留其余各位的当前值。选中的位没有独立地址，不能绑定到 <code>ref</code>。命名位域见 <a href=\"?clause=storage.bits\">[storage.bits]</a>。</p><p class=\"aside\"><b>示例</b> 若 <code>x</code> 为 <code>0xABCD</code>，则 <code>x[4..&lt;12]</code> 和 <code>x[4..11]</code> 的类型均为 <code>uint8</code>，值均为 <code>0xBC</code>。执行 <code>x[0] = false</code> 后，<code>x</code> 为 <code>0xABCC</code>。</p>",
        "issues": []
      },
      {
        "key": "expr.assign",
        "title": "赋值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>普通赋值把源转换到目标类型。已初始化的结构体见 <a href=\"?clause=access.copy\">[access.copy]</a> 和 <a href=\"?clause=access.move\">[access.move]</a>。构造期间对未初始化字段的首次赋值遵循 <a href=\"?clause=storage.construct\">[storage.construct]</a>。无显式复合赋值重载时，对目标只求值一次，对旧值和右操作数应用相应的二元运算符，再存入结果。下标存储见 <a href=\"?clause=expr.subscript\">[expr.subscript]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>赋值将结果存入目标，并以所存的值作为表达式的值。可写的解引用和下标位置（<a href=\"?clause=storage.access\">[storage.access]</a>）以及可写的结构体字段可作赋值目标（<a href=\"?clause=expr.struct\">[expr.struct]</a>）。圆括号保留值和值类别，但加括号的表达式不能作赋值目标。</p><p class=\"aside\"><b>示例</b> 在 <code>a = b = 3</code> 中，存入 <code>b</code> 的值用于给 <code>a</code> 赋值。<code>(a) = 3</code> 非良构。若目标为 <code>int</code>，右操作数为 <code>double</code>，则 <code>a += b</code> 也非良构。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>求值的先后关系尚未确定，见 <a href=\"?issue=O07\">O07</a>。</p>",
        "issues": []
      },
      {
        "key": "expr.array",
        "title": "数组字面量与下标",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>数组是由同一类型的元素组成的有序序列。动态数组 <code>T[]</code> 的长度在创建时确定，与类型无关。后缀从左到右依次生效。<code>T?[]</code> 的元素为可选值，<code>T[]?</code> 表示可选数组，<code>T[][]</code> 的元素为数组。定长数组（<a href=\"?clause=storage.array\">[storage.array]</a>）也遵循这一顺序。<code>T?[2]</code> 的两个元素可以分别为空。<code>T[2]?</code> 要么为空，要么同时包含两个元素。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>数组字面量由花括号括起的一个或多个表达式组成，表达式之间用逗号分隔。末尾可加逗号。语句起始处的左花括号引入块。数组字面量出现在表达式位置。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在能产生值的各元素中，须能确定唯一的非 <code>void</code> 类型 <code>T</code>，使各元素类型均可隐式转换为 <code>T</code>（<a href=\"?clause=types.general\">[types.general]</a>）。依赖整数常量取值的转换不参与推导。同一带数据枚举的不同成员类型可以取所属枚举为共同类型。数组类型为 <code>T[]</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>按从左至右的顺序对各元素求值一次，直接初始化对应位置。若求值提前退出初始化过程，按逆序析构已经初始化的前缀。数组的生命周期结束时，从末元素到首元素依次析构。</p><p class=\"aside\"><b>示例</b> 无论元素如何排列，<code>{ 1 as uint32, 2, 3 as int64 }</code> 的类型均为 <code>int64[]</code>。<code>uint32</code> 和 <code>int</code> 均可隐式转换为 <code>int64</code>。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对动态数组，<code>a.length</code> 是类型为 <code>int</code> 的元素个数。对 <code>a[i]</code> 求值时，先对 <code>a</code> 求值一次，再对 <code>i</code> 求值一次并将其转换为 <code>int</code>。下标从零开始。可只读别名与生存期所选元素。取得独立的值须满足复制条件。该下标表达式不能作为赋值目标。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>有效下标满足 <code>0 &lt;= i &amp;&amp; i &lt; a.length</code>。若长度和下标均为已知常量，越界使程序非良构。运行时下标越界时，求值失败，不读取元素。</p><pre tabindex=\"0\"><code>fun pick(row: int, column: int): int {\n    val rows = { { 10, 20 }, { 30, 40, 50 } }\n    return rows[row][column]\n}</code></pre><p class=\"aside\"><b>示例</b> <code>rows</code> 的类型为 <code>int[][]</code>。两个内层数组的长度分别为 2 和 3。<code>pick(1, 2)</code> 返回 50。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>对数组变量重新赋值，使该变量指向另一个数组。先前指向原数组的其他变量仍指向原数组。数组字面量和下标表达式可以参与常量求值（<a href=\"?clause=expr.constant\">[expr.constant]</a>）。</p><pre tabindex=\"0\"><code>consteval fun digit(n: int): int {\n    val weights = { 1, 10, 100, 1000 }\n    return weights[n]\n}\n\nconstexpr val hundreds = digit(2)</code></pre><p class=\"aside\"><b>示例</b> <code>hundreds</code> 的值为 100。<code>digit(4)</code> 在常量求值期间越界，使程序非良构。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "语句与控制流",
    "lead": "<code>if</code> 和循环的条件类型为 <code>bool</code>。跳转后的执行位置由外围构造决定。",
    "clauses": [
      {
        "key": "stmt.selection",
        "title": "选择语句",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>条件为真时，<code>if</code> 语句执行第一个分支。否则，若有 <code>else</code> 分支，则执行该分支。每个分支各有独立的作用域，即使省略花括号也如此。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在外围块结构允许的范围内，<code>else</code> 与最近的尚未匹配的 <code>if</code> 结合。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>match</code> 对括号内的主体只求值一次。匹配等同于依次进行 <code>if</code> 测试，沿用相同的复制、移动、权限和生存期规则。成员标签测试活跃成员，值标签按源码顺序用 <code>==</code> 比较。<code>a..b</code> 为闭区间，<code>a..&lt;b</code> 不含上端点。先测试下界，仅成功时求值上界。没有主体时，标签须为 <code>bool</code> 条件。范围和解构须有主体。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>同一分支中一项命中即跳过其余项。若有 <code>if</code> 守卫，此时才求值一次。守卫须为 <code>bool</code>。若为假，继续检查下一分支。只执行首个匹配且守卫通过的分支。各分支有独立作用域。未命中时执行末尾的 <code>else</code> 分支（若有）。<code>break</code> 和 <code>continue</code> 仍以外围循环为目标。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>val (x, y)</code> 按位置绑定结构体字段，<code>val [x, y: v]</code> 按名称绑定（<a href=\"?clause=stmt.block\">[stmt.block]</a>）。仅在到达该分支时读取字段。守卫和分支体可使用这些只读绑定。无守卫的解构分支覆盖全部值，必须位于最后。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>主体为 <code>bool</code> 或枚举时，语句和表达式均须穷尽。只有无守卫的标签计入覆盖。<code>else</code> 覆盖剩余值。重复的无守卫标签和已被完全覆盖的分支不合式。外部枚举序号未匹配任何分支且没有 <code>else</code> 时，执行停止。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>match</code> 表达式须穷尽。整数或字符串等开放取值集合须有兜底分支。结果类型遵循 <a href=\"?clause=expr.control\">[expr.control]</a>。开放取值集合的语句形式未匹配时可继续执行后续语句。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>匹配和类型中一个成员的分支向守卫和分支体提供类型已收窄的 <code>this</code>。可省略 <code>this.</code> 访问实例字段和方法。局部名称优先。内层匹配可遮蔽外层接收者。事先声明的 <code>ref outer = this</code> 按 <a href=\"?clause=access.source\">[access.source]</a> 继续指称原接收者。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>模式 <code>val message.shift(a, _)</code> 先测试成员，再按顺序绑定分量。分量数量须一致。名称引入守卫和分支体可见的只读局部量。<code>_</code> 省略相应绑定。后续改写主体时，与改写矛盾的事实失效，与相应的 <code>if</code> 相同。</p><pre tabindex=\"0\"><code>enum State { ready, busy, stopped }\n\nfun delay(state: State, retry: bool): int = match (state) {\n    State.ready -&gt; 0\n    State.busy if retry -&gt; 10\n    State.busy, State.stopped -&gt; -1\n}\n\nfun grade(score: int): int {\n    val band = match (score) {\n        90..100 -&gt; 2\n        60..&lt;90 -&gt; 1\n        else -&gt; 0\n    }\n    return match {\n        score &lt; 0, score &gt; 100 -&gt; -1\n        else -&gt; band\n    }\n}\n\nstruct Point {\n    val x: int\n    val y: int\n}\n\nfun axis(p: Point): int = match (p) {\n    val [x, y: height] if x == 0 -&gt; height\n    val [x] -&gt; x\n}</code></pre>",
        "issues": []
      },
      {
        "key": "expr.control",
        "title": "控制流表达式的值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>condition ? a : b</code> 对 <code>bool</code> 条件求值一次，只求值选中的分支，真时为 <code>a</code>，假时为 <code>b</code>。产生值的 <code>if</code> 须有 <code>else</code>。产生值的 <code>match</code> 遵循 <a href=\"?clause=stmt.selection\">[stmt.selection]</a>。产生值的 <code>try</code> 的受保护块和处理块适用相同的结果规则。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>作为分支的块按顺序执行语句，以末尾表达式的值为结果。独立块表达式写作 <code>do { ... }</code>。后接 <code>while</code> 时按 <a href=\"?clause=stmt.iteration\">[stmt.iteration]</a> 构成循环。单独的花括号保留数组和闭包表达式用途。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>never</code> 是无正常结果的表达式的类型。<code>return</code>、<code>throw</code>、<code>break</code>、<code>continue</code> 及不能正常返回的调用转移控制，不向所在表达式提供值。<code>never</code> 分支不限制共同结果类型。没有分支能正常完成时，结果为 <code>never</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>需要值时，每个能正常完成的分支都须提供与预期类型或推导出的共同类型兼容的值（<a href=\"?clause=expr.call\">[expr.call]</a>、<a href=\"?clause=dcl.enum\">[dcl.enum]</a>、<a href=\"?clause=types.general\">[types.general]</a>）。结果类型不得依赖分支顺序或优化。语句可以丢弃结果。</p><pre tabindex=\"0\"><code>fun difference(a: int, b: int): int = do {\n    val high = a &gt; b ? a : b\n    val low = if (a &lt; b) a else b\n    high - low\n}</code></pre>",
        "issues": []
      },
      {
        "key": "stmt.iteration",
        "title": "迭代语句",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>每次迭代都进入新的作用域。<code>while</code> 循环在每次迭代前检查条件，<code>do</code> 循环在每次迭代后检查条件。条件为假时循环结束。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>三段式 <code>for</code> 循环头用分号分隔初始化语句、条件和更新表达式。初始化语句执行一次。它引入的绑定在条件、更新表达式和循环体中均可见。每次迭代前检查条件。条件为假时循环结束。循环体正常执行完毕后，执行更新表达式。</p><pre tabindex=\"0\"><code>fun sum_except(limit: int, skip: int): int {\n    var total = 0\n    for (var i = 0; i &lt; limit; i += 1) {\n        if (i == skip) continue\n        total += i\n    }\n    return total\n}</code></pre><p class=\"aside\"><b>示例</b> <code>sum_except(5, 2)</code> 返回 8，即 0、1、3 和 4 之和。当 <code>i</code> 为 2 时，<code>continue</code> 将控制转移到更新表达式。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在 <code>for (i in a..&lt;b)</code> 和 <code>for (i in a..b)</code> 中，进入循环时先求值 <code>a</code>，再求值 <code>b</code>，各一次。两个端点按 <code>a &lt; b</code> 的操作数转换规则确定共同的整数类型。每轮迭代在循环体内将当前值绑定到该类型的只读局部变量 <code>i</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>半开区间 <code>a..&lt;b</code> 访问满足 <i class=\"math\">a ≤ i &lt; b</i> 的整数。闭区间 <code>a..b</code> 访问满足 <i class=\"math\">a ≤ i ≤ b</i> 的整数。两者均从 <code>a</code> 起逐次递增 1。空区间不执行循环体。闭区间在 <code>b</code> 处结束，不计算 <span><code>b + 1</code></span>。</p><p class=\"aside\"><b>示例</b> <code>2..&lt;5</code> 依次给出 2、3、4。<code>5..&lt;5</code> 为空。<code>5..5</code> 只给出 5。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>若 <code>for (x in source)</code> 的来源为可迭代对象，则遍历规则见 <a href=\"?clause=lib.iterable\">[lib.iterable]</a>。若来源为形参包，则按 <a href=\"?clause=temp.pack\">[temp.pack]</a> 展开循环体。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在异步函数中，<code>for await (x in source)</code> 对来源求值一次，调用一次 <code>async_iterator()</code>。每轮先等待迭代器的 <code>has_next_async()</code>，该调用应返回 <code>awaitable&lt;bool&gt;</code>。结果为假时，循环自然结束。结果为真时，调用一次 <code>next()</code>，用其结果初始化本轮的变量或绑定模式，再执行循环体。异常按普通调用和等待的规则传播。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>在 <code>await for await</code> 中，前一个 <code>await</code> 作用于整个循环表达式及其后缀，后一个修饰迭代操作。循环的结果仍由 <a href=\"?clause=expr.loop\">[expr.loop]</a> 确定。若结果是 <code>awaitable&lt;T&gt;?</code>，须先处理缺值情形再等待任务。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>循环</strong></th><th><strong>起始操作</strong></th><th><strong><code>continue</code> 的跳转目标</strong></th></tr><tr><td><code>while</code></td><td>检查条件</td><td>下一次条件检查</td></tr><tr><td><code>do … while</code></td><td>执行循环体</td><td>循环末尾的条件检查</td></tr><tr><td>三段式 <code>for</code></td><td>初始化，再检查条件</td><td>执行更新，再检查条件</td></tr><tr><td>区间遍历</td><td>求值两个端点</td><td>访问下一值，若无则结束</td></tr><tr><td>对象遍历</td><td>获取迭代器</td><td>再次调用 <code>has_next()</code></td></tr><tr><td>异步遍历</td><td>获取异步迭代器</td><td>再次等待 <code>has_next_async()</code></td></tr></table></div>",
        "issues": []
      },
      {
        "key": "expr.loop",
        "title": "循环的结果",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>for</code>、<code>while</code> 或 <code>do … while</code> 表达式的结果取决于可达的正常出口。计入以此循环为目标的 <code>break</code> 和自然结束。返回、抛出异常和以其他循环为目标的 <code>break</code> 不向本循环提供结果。可达性判定与优化无关。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>若每个正常出口都提供值，结果为这些值的共同类型 <code>T</code>。若只有部分出口提供值，结果为 <code>T?</code>，无值出口产生空的可选值。有正常出口且均无值时为 <code>void</code>。没有正常出口时为 <code>never</code>。</p><pre tabindex=\"0\"><code>fun find(n: int): int? = for (i in 0..&lt;n) {\n    if (i == 4) break i\n}\nfun take(n: int): int = while (true) {\n    if (n &lt; 0) break 0\n    break n\n}</code></pre><p class=\"aside\"><b>示例</b> <code>find(4)</code> 为空，<code>find(5)</code> 包含 4，<code>take(-1)</code> 返回整数 0。</p>",
        "issues": []
      },
      {
        "key": "stmt.jump",
        "title": "跳转语句",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>break</code> 和 <code>continue</code> 以最内层外围循环为目标。<code>break</code> 退出且不执行更新。<code>break expression</code> 对操作数求值一次，将结果交给循环。<code>continue</code> 按 <a href=\"?clause=stmt.iteration\">[stmt.iteration]</a> 继续。跳转本身的类型为 <code>never</code>（<a href=\"?clause=expr.control\">[expr.control]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>return</code> 语句必须位于函数内。当且仅当返回类型为非 <code>void</code> 时，该语句带有操作数（<a href=\"?clause=lex.syntax\">[lex.syntax]</a>）。<code>void</code> 函数也能通过执行至函数体末尾而返回。可挂起的函数体按 <a href=\"?clause=stmt.async\">[stmt.async]</a> 和 <a href=\"?clause=stmt.yield\">[stmt.yield]</a> 对完成时的结果应用这些规则。</p>",
        "issues": []
      },
      {
        "key": "stmt.async",
        "title": "异步函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>顶层 <code>async fun</code> 返回 <code>std.concurrency.async</code> 中的 <code>awaitable&lt;T&gt;</code>（<a href=\"?clause=lib.async\">[lib.async]</a>）。省略返回类型表示 <code>awaitable&lt;void&gt;</code>。函数体按 <code>T</code> 的规则返回。每次调用立即开始执行函数体，在首次挂起或执行结束时向调用方返回本次调用的句柄。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>向声明为 <code>awaitable&lt;T&gt;</code> 的按值形参传参时，在调用方进行模板推导前，同样至多调用一次 <code>operator await</code>。传递所得句柄本身不会使调用方挂起。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>前缀表达式 <code>await h</code> 必须位于异步函数中，操作数只求值一次。若其类型为 <code>awaitable&lt;T&gt;</code>，直接使用该句柄。否则按一元运算符的重载决议规则选择 <code>operator await</code> 并调用一次。该调用须返回 <code>awaitable&lt;T&gt;</code>，不递归转换。若调用尚未完成，当前函数保留局部变量并挂起，直到结果就绪。若调用已经完成，则无需挂起。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>实参求值抛出的异常在调用处传播。函数体内未处理的异常成为本次调用的结果，即使抛出时尚未挂起过。对同一句柄的每次 <code>await</code> 都得到相同的 <code>T</code> 类型结果或抛出相同的异常（<a href=\"?clause=except.infer\">[except.infer]</a>）。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>异步入口 <code>main</code> 无形参，返回类型必须为 <code>awaitable&lt;void&gt;</code> 或 <code>awaitable&lt;int&gt;</code>。程序等待入口完成。正常完成时，前者的退出码为零，后者的退出码为返回的整数。入口须等待所有需要在退出前完成的工作。</p>",
        "issues": []
      },
      {
        "key": "stmt.yield",
        "title": "挂起语句",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>含 <code>yield</code> 的顶层函数必须显式声明返回 <code>std.concurrency.coroutine</code> 中的 <code>coroutine&lt;T&gt;</code> 或 <code>generator&lt;T&gt;</code>。该函数不能是异步函数。调用时捕获实参。首次推进时才开始执行函数体，执行线程为发起推进的线程。每条 <code>yield</code> 只挂起所在函数。下次推进从该语句之后继续。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>协程使用不带操作数的 <code>yield</code>，函数体按 <code>T</code> 的规则返回（<a href=\"?clause=lib.coroutine\">[lib.coroutine]</a>）。生成器使用带操作数的 <code>yield</code> 提供一个元素，元素类型 <code>T</code> 不能为 <code>void</code>。生成器以不带操作数的 <code>return</code> 或到达函数体末尾结束（<a href=\"?clause=lib.generator\">[lib.generator]</a>）。</p><p class=\"aside\"><b>注</b> 不含挂起语句的普通函数可以返回已有的句柄。返回句柄不会启动挂起的计算。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "外部函数",
    "lead": "对于在本次编译之外定义的函数，外部声明指定其签名和调用约定。",
    "clauses": [
      {
        "key": "platform.ffi",
        "title": "外部声明",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>支持 C 头文件导入的原生实现可接受 <code>import C \"header.h\"</code>。头文件名须为不含转义序列的非空普通字符串。各头文件提供的声明共享命名空间 <code>C</code>。导入该命名空间后，可按通常的名字查找规则使用受支持的声明。头文件不提供链接所需的函数实现。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>实现可为系统头文件中的特定声明提供带检查的绑定。若实现能静态证明某次直接调用满足全部安全前置条件，则这次调用可省略 <code>unsafe</code>。绑定取决于原始声明及其签名，仅函数名相同不足以获得该绑定。各实参表达式仍须满足自身的安全要求。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>若 C 结构体标签 <code>H</code> 与导入的普通标识符重名，普通标识符保留原名。结构体优先采用直接为其命名的 <code>typedef</code> 别名。指针别名不参与选择。若无可用别名，则采用 <code>struct_H</code>，必要时在末尾追加下划线直至名称唯一。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>若导入的 C 头文件只声明了结构体而未提供定义，则导入为不完整结构体（<a href=\"?clause=storage.handle\">[storage.handle]</a>）。各级指针保持不变。若名称 <code>H</code> 未变，则 <code>H*</code> 仍为 <code>H*</code>，<code>H**</code> 仍为 <code>H**</code>。任一导入的头文件提供的完整定义均可补全该结构体。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>支持 C++ 头文件导入的宿主实现可接受 <code>import cpp &lt;vector&gt;</code> 和 <code>import cpp \"./metrics.hpp\"</code>。尖括号内的 <code>headerName</code> 是非空的头文件名，不含空白、双引号、反斜杠或尖括号，按 C++ 包含路径查找。双引号内的路径遵循 C 头文件名规则，并优先相对于导入文件所在目录查找。凡配置的宿主 C++ 编译器可包含的文件，均可按此方式导入，文件名和扩展名不受额外限制。文件中含有实现无法表示的声明，本身不导致导入失败。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>支持的声明进入命名空间 <code>cpp</code>。可在 <code>cpp</code> 后用点号代替 C++ 作用域解析运算符书写限定名，例如 <code>cpp.std.gcd(a, b)</code>。短名无歧义时可直接使用。实现规定支持的实参和结果类型。若一项操作要求不受支持的转换，则该操作在使用处非良构。仅因导入了声明，未使用的重载无需提供定义。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>宿主实现可根据具体实参类型，借助 C++ 编译器确定调用的绑定。导入的类模板可接受多个类型实参，例如 <code>map&lt;string, int&gt;</code>。支持的标量结果按值复制，包括经由 C++ 引用取得的结果。<code>string</code> 与 <code>std::string</code> 之间按长度复制 UTF-8 字节，保留内嵌的零字节。返回的字符串若含非法 UTF-8，则抛出 <code>cpp_error.other</code>。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>对导入的 C++ 类，构造表达式创建一个原生对象，复制绑定共享该对象，释放最后一个引用时调用不抛出异常的析构函数。对导入的函数、构造函数和方法的调用要求不安全上下文，除非实现为该操作提供了安全绑定。适配层将捕获的 C++ 异常转换为 <code>cpp_error</code>。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>对导入容器的下标读取调用 <code>at</code> 并返回副本。提供安全绑定的 <code>vector</code> 和 <code>deque</code> 的下标赋值也调用 <code>at</code>。下标越界时抛出 <code>cpp_error.out_of_range</code>。从导入的 <code>map</code> 读取不存在的键时抛出相同异常。简单赋值使用 C++ 下标运算符，可直接插入新键，无需预先读取。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>导入 <code>&lt;iostream&gt;</code> 后，若 <code>&lt;&lt;</code> 的左操作数为 <code>cpp.ostream</code>，则将受支持的右操作数写入该流，结果表示同一个流。因此 <code>cout &lt;&lt; x &lt;&lt; y</code> 依次写入 <code>x</code> 和 <code>y</code>。整数移位规则保持不变。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a><code>link \"库名\"</code> 请求在原生程序的最终链接阶段使用指定库。独立指令与导入指令可交错出现，均须位于可选的命名空间指令之后、所有声明和语句之前。也可在 <code>import C \"头文件\"</code> 的同一行追加一个 <code>link</code> 子句，其效果等同于在该导入之后紧接一条独立指令。其他位置的 <code>link</code> 仍可用作标识符。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a>库名使用 <a href=\"?clause=platform.import\">[platform.import]</a> 规定的无前缀、无转义双引号库文件名。链接指令不引入名字，也不改变头文件的查找方式。仅导入头文件不隐含链接请求。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a>在一次编译中，按输入文件顺序和文件内的源码顺序处理链接指令与静态原生导入。同一库名按拼写精确匹配，只保留首次请求，即使未引用该库中的符号。库的查找方式由目标平台决定。</p><p class=\"aside\"><b>示例</b> 以下两种写法都导入 SQLite 的声明并请求链接 <code>sqlite3</code>。</p><pre tabindex=\"0\"><code>import C \"sqlite3.h\" link \"sqlite3\"</code></pre><pre tabindex=\"0\"><code>import C \"sqlite3.h\"\nlink \"sqlite3\"</code></pre><p id=\"p14\"><a class=\"para\" href=\"#p14\">14</a><code>extern</code> 引入以引号括起的调用约定名和一个函数头或一组置于块中的函数头。外部函数在本次编译中没有函数体。动态导入可另行提供备用实现（<a href=\"?clause=platform.dynamic\">[platform.dynamic]</a>）。</p><p id=\"p15\"><a class=\"para\" href=\"#p15\">15</a>外部声明块不引入作用域。块的调用约定适用于块内的每个函数。内联说明符只适用于紧随其后的函数头（<a href=\"?clause=expr.inline\">[expr.inline]</a>）。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>约定名</strong></th><th><strong>调用约定</strong></th></tr><tr><td><code>\"\"</code> 或 <code>\"C\"</code></td><td>目标平台的 C 调用约定。</td></tr><tr><td><code>\"system\"</code></td><td>在 32 位 x86 Windows 上为 <code>stdcall</code>，在其他目标平台上为 C 调用约定。</td></tr></table></div><pre tabindex=\"0\"><code>extern \"C\" {\n    inline fun getchar(): int\n    fun putchar(character: int): int\n}\n\nfun main(): int {\n    val ch = getchar()\n    if (ch &lt; 0) return 1\n    if (putchar(ch) &lt; 0) return 1\n    return 0\n}</code></pre><p class=\"aside\"><b>示例</b> 该程序复制一个字节。若任一调用返回负值，程序返回 1。<code>getchar</code> 没有函数体，其调用保持原样。</p>",
        "issues": []
      },
      {
        "key": "platform.import",
        "title": "原生库的静态导入",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在原生目标上，外部声明可在调用约定后指定库。导入单个函数时使用 <code>import \"library!symbol\"</code>。函数头声明 Jvav 中的名字。调用和取函数值均引用指定的原生符号。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>批量导入时使用 <code>import \"library\"</code>。块内每个函数头以自己的非限定名作为原生符号，所有函数共用同一个库和调用约定。</p><pre tabindex=\"0\"><code>extern \"system\" import \"kernel32.dll!ReadFile\"\nfun read_file(file: uintptr, buffer: void*, count: uint32,\n              read: uint32*, overlapped: void*): int\n\nextern \"system\" import \"kernel32.dll\" {\n    fun GetLastError(): uint32\n    fun CloseHandle(handle: uintptr): int\n}</code></pre><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>导入字符串用双引号括起，不带前缀，不含转义。库文件名以 ASCII 字母、数字或下划线开头，后续字符还可以是 <code>.</code>、<code>+</code> 或 <code>-</code>。显式符号名由一个或多个 ASCII 字母、数字或 <code>_.$?@-</code> 中的字符组成。<code>llvm.</code> 为保留前缀。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在同一次编译中，同一导入符号的各声明须具有相同的调用约定、形参类型和返回类型。显式指定的库名须相同。若同一链接名还有定义，则程序非良构。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>该声明要求在最终链接时引入指定库。库的查找方式由目标平台决定，可能需要另行提供导入库或显式链接选项。链接后的程序须能提供所有被引用的符号。声明本身不执行运行时查找，也不为缺失的符号提供备用实现。</p><p class=\"aside\"><b>示例</b> 在 Windows 上，第一个函数头在 Jvav 中声明 <code>read_file</code>，请求 <code>kernel32.dll</code> 中的 <code>ReadFile</code>。最终链接时可使用 <code>kernel32.lib</code>。</p>",
        "issues": []
      },
      {
        "key": "platform.dynamic",
        "title": "原生库的动态导入",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在支持运行时加载的目标上，<code>dynamic import</code> 和 <code>dynamic import?</code> 沿用 <a href=\"?clause=platform.import\">[platform.import]</a> 的单函数和块语法及字符串限制。声明本身不要求最终链接时提供该库或符号。加载器按给定的文件名查找库，按原样查找导出名。相同库名和符号名的动态声明须具有相同的调用约定、形参类型和返回类型。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>首次需要时解析导入。同一编译产物内，同名库共享加载结果，每个符号单独缓存查找结果，包括失败。并发调用采用首次发布的结果。成功加载的库保留至进程结束。不得取得动态导入函数的地址。</p><pre tabindex=\"0\"><code>extern \"C\" dynamic import? \"plugin.dll!score\"\nfun score(x: int): int\n\nextern \"C\" dynamic import \"plugin.dll\" {\n    fun add(x: int, y: int): int else { return x + y }\n    fun sum(x: int, y: int): int else add\n}\n\nfun points(x: int): int {\n    return score?.(x) ?: sum(x, 1)\n}</code></pre><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>可选导入必须用 <code>f?.(args)</code> 调用。解析失败时跳过所有实参（包括默认实参）。返回类型为 <code>void</code> 时调用直接结束。对于有可选表示且外部函数允许的非 <code>void</code> 返回类型 <code>T</code>，调用结果为 <code>T?</code>，解析失败时为空，成功时包含原生返回值（<a href=\"?clause=except.optional\">[except.optional]</a>）。若返回引用，成功时将所引用的值复制到可选结果中。其他返回类型不得用于可选导入。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>非可选导入按通常规则对实参求值一次。仅当加载或查找失败时，才在形参作用域内执行 <code>else</code> 块，或将形参依次传给具名备用函数。该函数须具有相同的形参类型和返回类型，且安全要求须兼容。具名转发不得形成循环。没有备用实现时，解析失败引发动态导入异常（<a href=\"?clause=except.infer\">[except.infer]</a>）。</p><p class=\"aside\"><b>示例</b> 若 <code>score</code> 返回零，<code>points</code> 返回零。只有无法解析 <code>score</code> 时才调用 <code>sum</code>。实参求值或备用实现抛出的异常照常传播。</p>",
        "issues": []
      },
      {
        "key": "platform.abi",
        "title": "签名与链接",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>调用采用声明指定的调用约定。可见性只影响 Jvav 中的名字查找，不改变调用约定。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>每个形参的类型为 <code>bool</code>、<code>float</code>、<code>double</code>、位宽为 8、16、32 或 64 的有符号或无符号整数、原始指针或函数类型（<a href=\"?clause=types.function\">[types.function]</a>）。返回类型还可以是 <code>void</code>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在目标 C ABI 支持的情况下，链接时绑定的外部函数还可以按值接收和返回固定布局的记录。目标约定决定使用寄存器、栈存储还是副本的地址。<code>ref</code> 或 <code>mut ref</code> 形参和结果传递所指存储的地址，记录类型也遵循此规则。返回引用须满足 <a href=\"?clause=access.source\">[access.source]</a>。动态导入通过指针传递记录。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>链接时解析的外部函数可在至少一个固定形参后以 <code>, ...</code> 结束形参列表。不得使用默认值、具名实参或取得该函数的地址。调用须处于 <code>unsafe</code> 上下文中，除非头文件绑定（<a href=\"?clause=platform.ffi\">[platform.ffi]</a>）也验证了可变实参。例如，<code>printf</code> 的绑定可根据格式字面量核对实参数量和提升后的类型，并要求证明字符串以零结尾。附加实参可为指针、函数指针、空指针、上述整数、<code>bool</code>、<code>float</code> 或 <code>double</code>。<code>float</code> 提升为 <code>double</code>。<code>bool</code> 和不足 32 位的整数提升为 <code>int</code>。调用方须保证提升后的类型与被调用方读取的类型匹配。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>原生回调由一个函数地址构成。该地址由符合 <a href=\"?clause=expr.indirect\">[expr.indirect]</a> 的具名函数或无捕获的闭包提供。若函数值通过外部接口传递、存入原生字段或其类型显式指定了 <code>extern</code>，则该值必须是原生回调。传给此类回调的函数值及其返回的函数值也须满足此要求。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>声明必须与链接时的定义相匹配。在 C 中，<code>bool</code> 对应 <code>_Bool</code>，<code>float</code> 对应 <code>float</code>，<code>double</code> 对应 <code>double</code>，整数对应位宽和符号性均相同的整数。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>在链接时，目标平台的命名约定作用于显式指定的原生符号（<a href=\"?clause=platform.import\">[platform.import]</a>），省略时作用于非限定函数名。运行时查找见 <a href=\"?clause=platform.dynamic\">[platform.dynamic]</a>。外部函数调用遵循 <a href=\"?clause=expr.name\">[expr.name]</a>。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "存储、访问与文本",
    "lead": "指针标识位置。对象的生存期、可访问的范围及其权限共同决定哪些操作有效。",
    "clauses": [
      {
        "key": "storage.handle",
        "title": "结构体的声明与定义",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>既无类型体又无主构造函数的 <code>struct H</code> 声明结构体。同一命名空间内可重复声明，至多定义一次。定义适用于整个编译过程。无定义时 <code>H</code> 为不完整类型。可以声明指向 <code>H</code> 的指针。需要其布局的操作须有定义。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>struct H</code> 之后，<code>using P = H*</code> 为指针类型引入别名。<code>P*</code> 与 <code>H**</code> 是同一类型。复制指针不延长所指对象的生存期。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>构造见 <a href=\"?clause=storage.construct\">[storage.construct]</a>，结构体复制见 <a href=\"?clause=access.copy\">[access.copy]</a>。类引用的副本共享同一对象。字段访问由各条路径的权限决定（<a href=\"?clause=expr.struct\">[expr.struct]</a>、<a href=\"?clause=types.access\">[types.access]</a>、<a href=\"?clause=class.access\">[class.access]</a>）。</p>",
        "issues": []
      },
      {
        "key": "storage.construct",
        "title": "构造与初始化",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>类或结构体可以紧接类型名和模板形参声明主构造函数，可以省略类型体。带 <code>val</code>、<code>var</code> 或 <code>mut var</code> 的形参同时声明字段。结构体还可在这里声明 <code>ref</code> 或 <code>mut ref</code> 字段，此时不能指定默认实参。没有字段说明符的形参在初始化期间可用。由 <code>=</code> 引入的字段初始化式可以给出字段类型。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>类型体中的构造函数以类型名命名，不标注返回类型。调用按 <a href=\"?clause=expr.overload\">[expr.overload]</a> 选择构造函数。先按源码顺序求值显式实参，再按形参顺序求值省略的默认实参（<a href=\"?clause=expr.args\">[expr.args]</a>）。没有声明构造函数时，字段按声明顺序充当形参，字段初始化式给出默认实参。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>: this(...)</code> 将构造委托给同类型的另一个构造函数。委托不得成环。有主构造函数时，其他普通构造函数必须直接或间接委托给它。基类在继承列表中初始化。没有主构造函数时，可用 <code>: super(...)</code> 选择基类构造函数。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>非委托构造先初始化基类，再初始化主构造形参字段。随后按源码顺序执行字段初始化式和各 <code>init</code> 块，最后执行构造函数体。委托构造函数体在被委托的构造完成后执行，不重复初始化。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对未初始化字段的首次赋值在字段位置原地构造，直接构造的值无需复制或移动。构造函数到达函数体末尾、执行 <code>return</code> 或 <code>return this</code> 都属于正常退出。构造函数不能返回其他对象。每条正常退出路径都必须完成全部字段的初始化，其中每个 <code>val</code> 字段恰好初始化一次。读取尚未初始化的字段是非良构的，包括通过其他调用间接读取。异常处理分支继承抛出异常的操作开始前已完成的字段初始化状态。失败时按 <a href=\"?clause=access.dtor\">[access.dtor]</a> 清理。</p><pre tabindex=\"0\"><code>struct rectangle(val width: int, val height: int) {\n    val area = width * height\n    val perimeter: int\n    init { perimeter = (width + height) * 2 }\n    rectangle(side: int) : this(width: side, height: side)\n}</code></pre><p class=\"aside\"><b>示例</b> <code>rectangle(side: 3)</code> 将 <code>area</code> 初始化为 9，将 <code>perimeter</code> 初始化为 12。</p>",
        "issues": []
      },
      {
        "key": "class.access",
        "title": "成员访问控制",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>成员访问说明符只适用于紧随其后的成员。默认权限是 <code>public</code>。声明类型内部可以访问 <code>private</code> 成员，包括通过其他实例访问。扩展函数和同文件的其他声明不因所在位置获得额外权限。文件级 <code>private</code> 遵循 <a href=\"?clause=basic.scope\">[basic.scope]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>protected</code> 还允许派生类型访问。在 <code>D</code> 中凭此权限访问继承的实例成员时，接收者必须是 <code>this</code>，或具有 <code>D</code> 或其派生类型的静态类型。<code>internal</code> 允许同一编译模块内的声明访问，可以跨文件和命名空间。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>private protected</code> 将权限扩展到同模块内的派生类型。<code>protected internal</code> 允许满足派生访问或模块访问条件的任一方访问。凡能访问声明类型的位置均可访问 <code>public</code> 成员。共同链接、共享命名空间和内联调用均不改变访问上下文。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>构造函数、析构函数、静态成员、按字段传入的实参、函数值、解构和布局查询均受访问检查约束。记录的隐式生成或显式默认操作需要调用基类或字段的相应操作时，以该记录的成员身份检查权限。同一模板定义的各实例共享私有访问权限。单独编写的全特化或偏特化各有自己的访问上下文。</p>",
        "issues": []
      },
      {
        "key": "class.friend",
        "title": "成员级友元",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>上下文关键字 <code>friend</code> 引入逗号分隔的授权列表，仅为一个成员追加授权。列表之后必须显式写出访问说明符。该成员的原有权限仍然有效。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>授权可以指定类型、函数或某类型的方法。仅写函数名或方法名时授权整个重载集。附加形参类型列表时只授权对应重载。授权不继承、不传递，也不自动双向生效。</p><pre tabindex=\"0\"><code>class texture() {\n    friend(render(texture)) private var handle = 0\n}\nfun render(t: texture): int = t.handle</code></pre>",
        "issues": []
      },
      {
        "key": "types.access",
        "title": "绑定、访问路径与所有权",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>绑定保存一个值。访问路径指定存储位置，并限定沿该路径可以进行的读写操作。通过非拥有型路径访问存储不取得所有权。该路径仅在其来源有效期间可用。所有者负责结束所存值的生存期。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>val</code> 固定所存的值，<code>var</code> 允许替换它。两者都引入独立绑定。结构体副本有自己的字段。复制类引用仍指向同一对象。复制指针保留目标访问权限。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>当访问路径允许时，仍可以通过固定的类引用写入可变成员。固定结构体内保存的类引用也适用这条规则。要替换引用本身，必须能写入保存它的存储。</p><pre tabindex=\"0\"><code>class counter(var n: int)\nfun example(): int {\n    var a = counter(1)\n    val b = a\n    ref r = a\n    b.n += 1\n    a = counter(7)\n    return b.n + r.n\n}</code></pre><p class=\"aside\"><b>示例</b> 结果为 9。<code>b</code> 保留第一个对象，<code>r</code> 读取 <code>a</code> 当前保存的内容。</p>",
        "issues": []
      },
      {
        "key": "access.view",
        "title": "只读与禁止逃逸",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>view</code> 授予只读访问权限，并限制视图的保存范围。被调函数不得将视图保存在全局存储、生存期更长的字段或逃逸闭包中。复制指向同一对象的句柄仍受此限制。投影、保留对象身份的转换及转发视图的调用均须保留该限制。对于选择表达式，能产生结果的每条路径都须允许所请求的访问。被调函数可以返回引用或视图，但其声明的来源须在结果的所有使用期间有效（<a href=\"?clause=access.source\">[access.source]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>创建视图无需复制。类型支持时，可以构造独立的值。经其他路径进行的合法修改可通过视图观察到。两次读取的结果可能不同。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>实现可以通过寄存器传值，也可以沿用现有存储。它必须保留可观察的对象身份、地址、别名关系、生存期及构造与析构的效果。</p>",
        "issues": []
      },
      {
        "key": "access.mut",
        "title": "写权限",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>访问路径可以只授予来源的部分权限。建立别名、传递实参或返回引用均不得扩大权限。写权限本身不保证独占所有权或线程同步。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>可见的 <code>mut var</code> 字段允许通过指向外围对象的只读路径写入，包括运行期的 <code>val</code> 结构体、<code>view</code> 形参和只读指针。例外仅适用于该字段。访问控制、生存期、内存安全与禁止逃逸的要求仍然适用。</p>",
        "issues": []
      },
      {
        "key": "types",
        "title": "引用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>ref r = x</code> 建立 <code>x</code> 所在存储的只读别名。<code>mut ref r = x</code> 要求写权限并建立可写别名。两种别名始终绑定同一存储。通过可写别名进行的赋值、复合赋值和自增作用于原存储。替换其中的类引用后，别名指向新保存的对象。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>ref</code> 是上下文关键字。引用声明不带 <code>val</code> 或 <code>var</code>。<code>ref</code> 和 <code>mut ref</code> 可用于形参、局部别名、结构体字段或返回值。引用本身不能作为模板实参。允许引用普通类型形参所指定的类型。取地址表达式 <code>&amp;x</code> 产生指针。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>引用字段只初始化一次。复制保留目标，移动转移引用关系。两种操作都不复制目标，也不增加目标的持有计数。析构外围值不会析构目标。通过只读路径访问 <code>mut ref</code> 字段时只能读取目标。各别名必须遵守 <a href=\"?clause=storage.safety\">[storage.safety]</a> 的访问规则。</p>",
        "issues": []
      },
      {
        "key": "access.param",
        "title": "参数传递与实参访问",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>普通形参 <code>x: T</code> 授予只读访问权限。结构体实参按 <a href=\"?clause=access.copy\">[access.copy]</a> 和 <a href=\"?clause=access.move\">[access.move]</a> 提供一个值。类实参提供对象引用，来源权限允许时被调函数可以保留该引用。<code>x: view T</code> 按 <a href=\"?clause=access.view\">[access.view]</a> 只读访问实参。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>ref x: T</code> 将只读引用绑定到存储位置。对应实参写作 <code>ref 表达式</code>。返回的引用可以读出值，也可以直接绑定别名。独立复制产生的值仅通过其内部的引用继续依赖来源存储。</p>",
        "issues": []
      },
      {
        "key": "access.param.mut",
        "title": "可写形参",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>x: mut T</code> 允许修改实参对象。对类而言，这项权限作用于对象，调用方的引用槽位保持不变。<code>mut ref x: T</code> 允许写入存储位置本身，实参必须指称可写存储并带有 <code>ref</code>。替换完整值要求槽位类型相同。绑定到基类子对象或擦除类型（<a href=\"?clause=types.object\">[types.object]</a>）不会授予这项权限。</p><pre tabindex=\"0\"><code>fun replace&lt;T&gt;(mut ref target: T, value: T) {\n    target = value\n}\nfun update(): int {\n    var n = 1\n    replace(ref n, 4)\n    return n\n}</code></pre><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>调用方可见的写入属于副作用（<a href=\"?clause=effect.general\">[effect.general]</a>）。纯函数依 <a href=\"?clause=effect.local\">[effect.local]</a> 修改私有局部状态的权限不包括这种写入。</p>",
        "issues": []
      },
      {
        "key": "access.source",
        "title": "返回引用的来源",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>返回 <code>ref T</code> 或 <code>mut ref T</code> 的函数使用 <code>return ref 表达式</code>。结果指称所选位置，其生存期和权限受提供存储的接收者或实参限制。返回指向函数结束时失效的局部对象的引用是非良构的。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>ensures result from x</code> 指定允许的来源。<code>this</code> 表示接收者。来源包含其字段与元素。不同位置上的值相等不足以证明来源关系。<code>from</code> 仅在 <code>ensures result</code> 之后用作上下文关键字。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>from (a, b)</code> 允许两个来源中的任一个。<code>from (condition ? a : b)</code> 只允许条件选中的分支。每次使用引用时，根据调用处已知事实仍有可能的各个来源都必须有效。</p><pre tabindex=\"0\"><code>fun select&lt;T&gt;(ref a: T, ref b: T, condition: bool): ref T\n    ensures result from (condition ? a : b)\n{\n    if (condition) return ref a\n    return ref b\n}</code></pre><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>每条正常返回路径都必须满足声明的关系。函数体能确定该关系时可省略声明。重写必须满足所有继承的来源关系。模块接口携带已验证的关系。外部绑定必须说明所保证的关系。无法证明安全的调用要求 <code>unsafe</code>，该标记不延长生存期。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>局部引用直接绑定临时对象时，该对象存活到引用所在作用域结束。经过函数调用仍能确定提供存储的临时对象时也适用这条规则。实参转换若在临时存储中构造可选值或枚举，指向该存储的引用受临时对象生存期限制，即使原实参生存期更长。来源被移动、生存期结束或所指存储失效后，不得再使用引用。例如，向量重新分配存储后，原分配中的元素引用失效。</p>",
        "issues": []
      },
      {
        "key": "access.owner",
        "title": "所有者与存储",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>每个结构体值的生存期由其存储决定。除 <a href=\"?clause=access.move\">[access.move]</a> 规定的情况外，所有者必须对构造完成的值执行一次析构。多个类引用可以共享一个对象。最后一个所有者释放对象时触发析构。通过非拥有型路径访问对象不转移所有权。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>存储选择必须保持所有权的可观察效果。可观察行为一致时，同一源程序可以使用局部存储、独占转移或引用计数实现。优化不得改变重载选择、类型检查或访问路径的有效性。</p>",
        "issues": []
      },
      {
        "key": "access.copy",
        "title": "复制构造与替换",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>结构体 <code>buffer</code> 可以定义 <code>buffer(view source: buffer)</code>。复制构造函数默认可隐式调用。加上 <code>explicit</code> 后，复制需要显式构造，例如 <code>buffer(x)</code>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>默认复制构造函数按构造顺序复制基类及各字段。自定义析构函数或移动构造函数会阻止隐式生成复制构造函数。自定义复制构造函数给出自己的行为。复制类引用不会调用所指类的构造函数。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>= default</code> 请求生成实现，<code>= delete</code> 禁止指定操作。删除其中一项不改变另一项的生成规则。自动生成复制或移动构造函数要求基类与全部字段都支持相应操作。<code>default</code> 和 <code>delete</code> 是上下文关键字。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>赋值通过复制或移动构造准备替换值。准备失败时旧值保持不变。准备成功后析构旧值，替换值占用其存储。未初始化字段的首次赋值遵循 <a href=\"?clause=storage.construct\">[storage.construct]</a>。</p>",
        "issues": []
      },
      {
        "key": "access.move",
        "title": "破坏性移动与直接构造",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>move x</code> 消耗所拥有的值。成功后源绑定的生存期结束，不得再读取、赋值或析构。若后续仍会通过已有别名访问源对象且该访问与移动冲突，则移动非良构。<code>move</code> 是上下文关键字。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>移动构造函数 <code>buffer(move source: buffer)</code> 隐含 <code>noexcept</code>。未声明移动构造函数时，默认移动转移基类和字段。单独定义析构函数或复制构造函数不阻止生成移动构造函数。移动后不调用源对象的析构函数。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>返回表达式直接构造同类型结果时，必须使用最终结果存储，即使该类型不可复制和移动。返回局部拥有值时优先使用结果存储，其次尝试合法的移动，最后尝试合法的复制。直接绑定到实参存储的形参不参与隐式移动。</p><pre tabindex=\"0\"><code>struct latch {\n    latch() {}\n    latch(view source: latch) = delete\n    latch(move source: latch) = delete\n}\nfun make_latch(): latch = latch()</code></pre>",
        "issues": []
      },
      {
        "key": "access.dtor",
        "title": "析构与异常展开",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>类或结构体 <code>guard</code> 可以声明一个带函数体、无参数且无返回值的 <code>~guard()</code>。析构名省略模板实参。析构函数隐含 <code>noexcept</code>，异常不得从中传播出去。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>正常退出、返回、循环跳转和异常展开时，各作用域按初始化完成顺序的逆序释放仍存活的拥有值。完整对象先执行最派生类型的析构函数体，再按构造逆序析构字段，最后析构基类。各级基类沿用同一规则。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>构造失败时，只按逆序析构已完成初始化的子对象。未完成构造的对象本身不执行析构函数。被委托的构造函数正常完成后，对象已构造完成，即使随后委托方的函数体执行失败，也要析构整个对象。构造和析构期间的调用遵循 <a href=\"?clause=class.dispatch\">[class.dispatch]</a>。</p><p class=\"aside\"><b>示例</b> 通过析构释放锁的守卫即使被后续绑定遮蔽，也会持锁到所有者离开作用域。锁保留提案见 <a href=\"?clause=thread.lock.retention\">[thread.lock.retention]</a>。</p>",
        "issues": []
      },
      {
        "key": "storage.array",
        "title": "定长数组与布局",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>T[N]</code> 的正整数长度是类型的一部分。显式初始化式须含零个或恰好 <code>N</code> 个元素。传递已有数组须使用 <code>view</code> 或 <code>mut</code> 形参。声明此类字段的形参可以接受对应字段的花括号初始化式。例如，给定 <code>class Row(val cells: int[2])</code>，<code>Row(cells: {10, 32})</code> 在对象中直接初始化两个元素。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>元素连续存储，下标从零开始。列表从首元素到末元素逐个原地构造。析构按完成构造的逆序进行，初始化途中退出时也遵循此规则。空花括号请求零初始化。<code>T?[N]</code> 有 <code>N</code> 个独立的可选元素。使用空花括号时每个元素均无值，即使 <code>T</code> 本身有空字符串这样的空值。元素个数 <code>a.length</code> 的类型为 <code>usize</code>。可写数组允许对元素赋值。初始化完成后不能对数组整体赋值。访问须证明整数下标在半开区间 <i class=\"math\">[0,N)</i> 内。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>对于布局已知的对象类型，<code>sizeof(T)</code> 给出数组步长，<code>alignof(T)</code> 给出所需对齐量。两者都是编译期 <code>usize</code> 值，单位为八位字节。步长包含填充。<code>usize</code> 和 <code>isize</code> 分别是指针宽度的无符号和有符号整数。<code>uintptr</code> 表示无符号地址类型。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>sizeof</code> 和 <code>alignof</code> 也接受表达式。编译器检查表达式的静态类型，不对表达式求值。可见的值绑定优先于同名类型。若 <code>data</code> 是定长数组，<code>sizeof(data)</code> 给出整个数组的字节数，<code>sizeof(data[0])</code> 给出元素步长。若 <code>p</code> 是指针，<code>sizeof(p)</code> 给出指针自身的大小，<code>sizeof(*p)</code> 给出所指对象的大小。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>bitint(N)</code> 与 <code>ubitint(N)</code> 具有相同的对象布局。对齐量取能容纳 <i class=\"math\">N</i> 位的最小二次幂字节数，至多为 16 字节。步长取能容纳 <i class=\"math\">N</i> 位的最小对齐量倍数。填充位不参与整数运算。例如，<code>ubitint(123)</code> 的步长和对齐量均为 16 字节，<code>bitint(257)</code> 的步长为 48 字节，对齐量为 16 字节。</p><pre tabindex=\"0\"><code>var bytes: uint8[256] = {}\nbytes[0] = 65\nval first = &amp;bytes[0]</code></pre>",
        "issues": []
      },
      {
        "key": "storage.layout",
        "title": "记录布局",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>结构体或联合体的每个字段必须具有已知且有限的布局。字段可以是记录或定长数组。记录不得按值包含自身，即使中间隔着数组或其他记录。字段可以是指向所在记录类型的指针。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对没有基类和虚方法的结构体，按声明顺序从字节零开始放置字段。每个后续字段取前一字段结束处或其之后满足自身有效对齐的最小偏移。联合体的每个字段均从字节零开始。仅有非虚继承无需分派指针。有继承关系或支持多态的记录布局和外部互操作问题见 <a href=\"?issue=O21\">O21</a>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>字段的有效对齐量为其类型的对齐量。指定 <code>pack(N)</code> 时，有效对齐量以 <code>N</code> 为上限。此上限也适用于显式指定对齐量的嵌套记录，不改变该记录内部的字段偏移和数组步长。<code>N</code> 必须是 1、2、4 或 8。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>记录的对齐量取各字段有效对齐量的最大值。<code>alignas(N)</code> 将记录本身的对齐量指定为 <code>N</code>。<code>N</code> 必须是 1 到 8192 之间的 2 的幂，且不得降低记录的对齐量。两种说明符各至多出现一次。取各字段结束位置的最大字节偏移。若某些字段的复制、移动或析构行为可观察，且无法静态确定这些字段的构造顺序，实现可在最后一个字段之后追加顺序信息（<a href=\"?clause=access.copy\">[access.copy]</a>、<a href=\"?clause=access.dtor\">[access.dtor]</a>）。此信息不改变字段偏移。将计入顺序信息后的字节数向上取整至记录对齐量的整数倍，即得记录大小。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>表达式 <code>offsetof(T, path)</code> 给出指定字段相对于类型 <code>T</code> 的记录起始位置的字节偏移。结果为编译期 <code>usize</code> 值。点分路径中的每个名字都选择直接包含它的记录的一个字段。路径不得经过指针或对数组取下标。</p>",
        "issues": []
      },
      {
        "key": "storage.properties",
        "title": "属性访问器",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>结构体和类中的成员可在声明后定义访问器。读取属性时调用 <code>get</code>，给属性赋值时调用 <code>set</code>。每种访问器至多声明一次。<code>val</code> 只允许声明 getter。<code>var</code> 可用 <code>private set</code> 限制写入权限，同时保留原有的读取权限。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>get = e</code> 与 <code>get() = e</code> 返回表达式的值。块形式使用 <code>return</code> 返回值。省略 setter 形参时，<code>it</code> 表示传入的值。<code>set(n)</code> 只引入形参 <code>n</code>。形参的类型为属性类型。<code>set = e</code> 执行表达式一次并丢弃结果，写入存储需要显式赋值。块形式可执行多条语句。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在访问器内，<code>field</code> 直接访问当前属性的底层字段，不会再次调用访问器。声明带有初始值、使用 <code>field</code> 或需要自动访问器时，属性占用一个字段。初始值直接构造该字段。省略的 getter 直接读取字段，省略的 setter 或仅指定权限的 setter 直接写入字段。纯计算属性不占用存储，也不参与字段构造或析构。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>简单赋值不调用 getter。复合赋值和自增、自减只求值一次接收者，先读取一次，再写入一次。属性访问本身不提供可取址的存储。<code>at</code> 直接映射已有存储，见 <a href=\"?clause=storage.bits\">[storage.bits]</a>。</p><pre tabindex=\"0\"><code>struct meter {\n    var reading: int = 0\n        set = field = it &lt; 0 ? 0 : it\n\n    var changes: int = 0\n        private set\n\n    var doubled: int\n        get = reading * 2\n        set(n) = reading = n / 2\n\n    val positive: bool\n        get { return reading &gt; 0 }\n}</code></pre><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>给 <code>doubled</code> 赋值时，setter 将传入值除以二，再经由 <code>reading</code> 的 setter 写入。<code>doubled</code> 和 <code>positive</code> 均不占用额外存储。</p>",
        "issues": []
      },
      {
        "key": "storage.bits",
        "title": "存储映射与位域",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在结构体或类中，上下文标识符 <code>at</code> 将成员名映射到已有存储。路径从本类型直接声明的非引用存储字段开始，可以逐层选择可访问的内嵌结构体字段或固定数组元素。数组下标须是范围内的整数常量。路径不能穿过引用、指针、类句柄、联合体或其他映射。整数的位选择只能出现在末尾。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>映射不额外占用存储，没有独立的初始化、构造参数、析构或布局项。不能将映射名用于 <code>offsetof</code>。映射可以重叠。读取映射得到当前值。通过映射赋值要求底层字段已经初始化，且只更新选中的部分。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>每个映射有自己的访问权限。<code>val</code> 映射只允许读取，<code>var</code> 要求路径可写，<code>mut var</code> 还要求起始字段为 <code>mut var</code>。映射到整个字段或数组元素时，省略的类型从目标存储推导，显式类型须与其相同。取地址和绑定 <code>ref</code> 沿用目标存储的地址、生命周期和映射允许的访问权限。</p><pre tabindex=\"0\"><code>struct color {\n    private var channels: uint8[4]\n    var red at channels[0]\n    var green at channels[1]\n    var blue at channels[2]\n    var alpha at channels[3]\n    val opacity at channels[3]\n}</code></pre><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>位域的位编号和端点遵循 <a href=\"?clause=expr.bits\">[expr.bits]</a>。省略类型时，单个位下标推导为 <code>bool</code>，区间推导为相应位宽的无符号整数。显式类型须为 <code>bool</code>（一位）或整数。单个下标指定该类型的最低位位置，区间的宽度须与类型位宽相等。全部位须落在所选整数内。有符号位域按指定位宽的补码解释。位域没有独立的地址，不能取地址或绑定到 <code>ref</code>。</p><pre tabindex=\"0\"><code>struct flags {\n    private var raw: uint16 = 0\n    var enabled: bool at raw[0]\n    var mode: ubitint(3) at raw[1]\n    var priority at raw[4..7]\n    val low_byte at raw[0..7]\n}</code></pre><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>模板实例化后检查位宽和边界。模板中的 <code>bitint</code> 和 <code>ubitint</code> 位宽可由整数值参数或十进制整数通过一次加、减、乘、除或取余运算给出。</p><pre tabindex=\"0\"><code>struct packed_pair&lt;val N: int&gt; {\n    var raw: ubitint(N * 2) = 0\n    var low: ubitint(N) at raw[0]\n    var high: ubitint(N) at raw[N]\n}</code></pre>",
        "issues": []
      },
      {
        "key": "storage.union",
        "title": "重叠字段",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>联合体 <code>union</code> 声明一个或多个共享存储的 <code>var</code> 字段。联合体没有成员函数或逐字段构造函数。读写联合体字段要求存储可寻址，且须位于 <code>unsafe</code> 上下文中。一次写入会修改与其他字段重叠的字节。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>直接访问字段时采用其存储的有效对齐量。取得字段地址时保留该字段实际的对齐量和范围。通过另一个字段读取时，相应字节必须构成所读类型的有效表示。</p><pre tabindex=\"0\"><code>union word {\n    var whole: uint32\n    var halves: uint16[2]\n}\npack(1) struct packet {\n    var tag: uint8\n    var payload: word\n}</code></pre><p class=\"aside\"><b>示例</b> <code>offsetof(packet, payload.whole)</code> 和 <code>offsetof(packet, payload.halves)</code> 的结果均为 1。<code>packet</code> 的大小为 5 字节。</p>",
        "issues": []
      },
      {
        "key": "storage.access",
        "title": "地址与访问",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>&amp;x</code> 取得可寻址存储的地址。<code>T*</code> 表示指向 <code>T</code> 的指针。<code>*p</code> 指称所指对象，<code>p[i]</code> 指称偏移 <code>i</code> 个元素的对象。两者在可写时都能作为赋值目标。字段地址继承所属对象的生存期，范围限于该字段。返回或保存局部地址不能延长生存期。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对动态数组 <code>a</code>，<code>&amp;a[i]</code> 指向求值时选定的数组元素。即使再次给绑定赋值，原元素在地址有效期间仍须保持存活且地址不变。元素地址的有效期不能超出源绑定的生存期。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>对于类型为 <code>C</code> 的类变量 <code>obj</code>，<code>&amp;obj</code> 指向存放引用的变量。变量可写时得到非拥有型指针 <code>C*</code>，否则得到 <code>view C*</code>。读取 <code>*p</code> 得到变量当前保存的引用。通过可写指针赋值会替换该引用，所有权规则与直接给变量赋值相同。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对于类、拥有所有权的字符串和动态数组，下标访问和指针算术以存储的引用为单位。对这些类型的变量取址不会暴露所引用对象的布局。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>__addressof(obj)</code> 返回表示对象身份的非拥有型地址，类型为 <code>view void*</code>。两个地址同时有效时，两个这样的地址相等当且仅当它们指称同一对象。取得地址不授予访问对象表示的权限。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>类对象的生存期保证（<a href=\"?clause=temp.class\">[temp.class]</a>）不要求对象头、引用计数或特定的存储布局。实现可以单独存放、共享或省略生存期管理所需的元数据，但须保持对象身份、访问路径的有效性和规定的析构行为。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>所有者数量变化时可以使用辅助存储，但不得使已有地址失效、改变对象身份或移动字段。字段顺序和偏移未指定。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>对于可寻址字段 <code>x</code>，<code>&amp;obj.x</code> 指向求值时选定的对象中的该字段，访问范围限于该字段。字段保存类引用时也遵循这条规则。写权限取决于字段的访问规则（<a href=\"?clause=temp.class\">[temp.class]</a>），与绑定本身能否重新赋值无关。<code>val</code> 字段产生只读指针。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>对象地址和字段地址的有效期不得超过源绑定的生存期。地址有效期间，即使绑定被重新赋值，原对象也须保持存活且地址稳定。复制原始指针不会延长对象的生存期。通过局部绑定取得的地址不得超出相应的生存期。</p><p class=\"aside\"><b>示例</b> 对于两个不同的局部变量 <code>val a = Box&lt;int&gt;(1)</code> 和 <code>val b = a</code>，<code>&amp;a != &amp;b</code> 和 <code>&amp;a.value == &amp;b.value</code> 均为真。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>指针加减整数按元素在同一序列内移动。可以形成尾后位置，但不能通过它访问元素。兼容指针相减得到以元素为单位的 <code>isize</code> 距离。相减和有序比较要求同一序列。相容地址即使来源不同也可比较相等或不等。<code>null</code> 给出空指针，不指称任何对象。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a><code>view T*</code> 限制经该指针写入（<a href=\"?clause=expr.struct\">[expr.struct]</a>）。<code>volatile T*</code> 要求显式不安全访问，并保留每次设备读写。复合赋值先读后写。易变访问不提供原子性或同步。转换必须保留这些限制。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a><code>T* view</code> 禁止对指针本身重新赋值。<code>view T* view</code> 同时限制指针和所指对象。<code>T* view*</code> 指向一个只读的指针槽。复制指针值时，所指对象的访问限制随副本保留。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a><code>void*</code> 可携带对象地址，没有元素步长。取址、复制地址、保留限定符的指针转换及指针与 <code>uintptr</code> 的显式互转不要求 <code>unsafe</code>。这些操作不读取所指存储，也不产生访问权限。未改变的地址经无损往返保留可追踪的来源、生存期、范围、对齐和权限。换用其他元素大小时只能计入范围内的完整元素。整数常量本身不能证明存储有效。</p>",
        "issues": []
      },
      {
        "key": "storage.safety",
        "title": "不安全操作与访问范围重叠",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>读取要求整个访问范围存活、对齐且可读，写入还要求写权限。仅当两个实参均允许共享访问时，它们才可同时指称重叠的存储。由实参派生的地址不得超出该实参允许的访问期限。跨度的元素权限与描述符的访问权限相互独立（<a href=\"?clause=lib.span\">[lib.span]</a>）。受保护的直接访存（<a href=\"?clause=lib.memory.mapping\">[lib.memory.mapping]</a>）可在访问时报告缺失的映射或不足的页权限。访问成功时仍须满足全部存储、生存期和值表示要求。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>安全义务在需要相应保证的操作处检查。已证明满足时，不要求显式 <code>unsafe</code>。若无法证明且操作没有相应的运行时检查，程序员须在显式 <code>unsafe</code> 上下文中承担该义务。已证明违反要求的操作即使在该上下文中也非良构。此规则不取消数组检查或访问限定。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>裸指针解引用、下标、间接成员访问及经实参进行的读写要求相应范围中存在可按访问类型使用的存活存储。仅仅大小相等不能证明类型相容。不能由转换推导出更强的对齐、读写权限或更长的生存期。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>unsafe fun</code> 向调用方提出安全要求。若可从函数体概括出不逃逸的访问范围，并在调用处证明所需边界、权限、对齐及冲突区间互不重叠，则允许普通调用。无法概括或证明时须处于显式 <code>unsafe</code> 上下文中。形参或结果含原始指针的外部调用适用同一规则。显式安全要求见 <a href=\"?clause=effect.safety\">[effect.safety]</a>。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>unsafe</code> 块为块内语句建立不安全上下文。前缀表达式 <code>unsafe e</code> 仅为其一元操作数 <code>e</code> 建立该上下文，范围包括其中的调用、实参、下标和成员访问。操作数的类型和值类别保持不变，求值一次。两种形式均适用闭包规则（<a href=\"?clause=expr.closure\">[expr.closure]</a>）。</p><p class=\"aside\"><b>示例</b> 在 <code>unsafe f(x) + g(y)</code> 中，仅 <code>f(x)</code> 处于不安全上下文中。在 <code>unsafe (f(x) + g(y))</code> 中，两次调用和加法均处于该上下文中。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在 <code>unsafe</code> 中，程序员保证未经检查的操作有效，包括满足生存期与外部接口保留地址的约定。两种形式均不授予额外写权限。已知无效的访问和违反静态类型规则的操作仍然非良构。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>若 <code>p</code> 指向含 <i class=\"math\">N</i> 个元素的序列中下标为 <i class=\"math\">k</i> 的元素，<code>p[i]</code> 和 <code>*(p+i)</code> 均要求数学上的和满足 <i class=\"math\">0≤ k+i&lt;N</i>。尾后地址可以形成，但不能读写。证明依赖当前的指针和下标值。改写任一值后，原有事实不能直接用于新值。</p><pre tabindex=\"0\"><code>fun put(bytes: mut uint8[4], index: usize, value: uint8): bool {\n    if (index &gt;= bytes.length) return false\n    val p = &amp;bytes[0]\n    p[index] = value\n    return true\n}</code></pre><p class=\"aside\"><b>示例</b> <code>usize</code> 保证下标非负，提前返回保证到达写入处时下标小于四。<code>val</code> 固定指针本身，仍允许通过它写入数组。</p>",
        "issues": []
      },
      {
        "key": "storage.assume",
        "title": "假定",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>__assume(condition)</code> 向后续推理提供无副作用的事实，不执行运行时检查。条件须由已有事实推出，或在 <code>unsafe</code> 中由程序员保证为真。假定不能分配存储或延长生存期。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在假定内，<code>__readable(p,n)</code> 与 <code>__writable(p,n)</code> 分别保证从具名指针起的 <code>n</code> 个元素可读或可写。空指针只能覆盖空范围。<code>__aligned(p,b)</code> 指定以字节为单位且为二的幂的常量对齐量。合取可以组合事实。兼容形式 <code>__assume_bounds(p,n)</code> 返回原指针并附带所保证的范围。</p><pre tabindex=\"0\"><code>unsafe {\n    __assume(__readable(src, count) &amp;&amp; __writable(dst, count))\n}</code></pre>",
        "issues": []
      },
      {
        "key": "text.units",
        "title": "字符与字符串编码",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>无前缀、<code>u8</code>、<code>u</code>、<code>U</code> 依次选择 UTF-8、UTF-8、UTF-16、UTF-32。单引号表示一个无符号码元，类型为 <code>char8</code>、<code>char16</code> 或 <code>char32</code>。双引号表示不可变的 <code>string8</code>、<code>string16</code> 或 <code>string32</code>。<code>char</code> 和 <code>string</code> 分别是八位形式的别名。<code>string_view</code> 同理。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>字符字面量须将一个标量编码为单个码元。例外是十六进制原始转义可直接指定可表示的码元。Unicode 转义恰取四位或八位十六进制数字，且必须表示标量值。下列写法还可表示反斜杠、引号、零、响铃、退格、换页、换行、回车、制表和垂直制表。字符串的转义另见 <a href=\"?clause=lex.string\">[lex.string]</a>。</p><pre tabindex=\"0\"><code>'\\xFF'  u'\\u4E2D'  U'\\U0001F600'\n'\\\\'  '\\''  '\\\"'  '\\0'  '\\a'  '\\b'  '\\f'  '\\n'  '\\r'  '\\t'  '\\v'</code></pre>",
        "issues": []
      },
      {
        "key": "text.borrow",
        "title": "文本视图及其生存期",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>同编码的视图转换和 <code>code_units()</code> 共享整个存储。切片及其副本指向同一存储。从视图构造拥有型字符串会复制文本。无参构造得到空文本。字面量具有静态存储期。临时值可在完整表达式结束前支撑调用实参。移动或替换拥有者会使原有视图失效，经由别名替换时也适用此规则。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>从视图形参返回或经 <code>mut ref</code> 写出的切片继承实参的生存期。每个可能到达目标位置的来源都必须在使用期间有效。确定替换视图后，视图不再依赖原来的存储。局部拥有者或按值形参持有的动态存储及局部数组不能支撑超出其生存期的视图。不可变定长数组提供全部匹配码元，包括末尾的零。由指针和码元数构造要求 <code>unsafe</code>，范围须存活、保持不变且可读，视图限在块内使用。数组和指针构造都会验证编码，输入无效时终止执行。</p>",
        "issues": []
      },
      {
        "key": "text.ops",
        "title": "文本操作",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>size()</code> 与 <code>byte_size()</code> 分别返回 <code>usize</code> 类型的码元数与字节数。两者和 <code>empty()</code> 均耗时常数。<code>s[i]</code> 在已证明有效的 <code>usize</code> 下标处读取一个码元，位置可以在多码元标量内部。<code>is_boundary(i)</code> 接受包括末尾在内的标量边界，越界时返回假。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>slice(first,end)</code> 返回两个有序标量边界之间的半开区间的视图。无效的常量切片非良构，无效的动态切片触发陷阱。相等比较逐码元进行，包括零。拼接产生拥有型字符串。操作数须采用相同编码，不进行规范化或隐式转码。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "纯度与异常",
    "lead": "纯函数根据实参和常量计算结果。纯函数可以使用局部变量、循环和递归。",
    "clauses": [
      {
        "key": "effect.pure",
        "title": "纯函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>若函数体中所有可达操作及其直接或间接调用的函数均满足本节规则，则该函数为<em>纯函数</em>。其余函数均为<em>非纯函数</em>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>纯函数只能依赖实参和常量（<a href=\"?clause=effect.private\">[effect.private]</a>）。对于相同的实参值，纯函数每次返回的结果必须相同。纯函数不得产生外部可观察的副作用。</p><pre tabindex=\"0\"><code>pure fun fare(distance: int, rate: int): int {\n    if (distance &lt;= 0) return 0\n    return distance * rate\n}</code></pre><p class=\"aside\"><b>示例</b> 假定乘积在 <code>int</code> 的表示范围内。查询可变的费率表会引入隐式依赖。将费率传给 <code>fare</code> 使这项依赖显式化。</p>",
        "issues": []
      },
      {
        "key": "effect.general",
        "title": "调用的副作用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>修改本次调用之外可见的状态、执行外部输入或输出，均属于副作用。丢弃表达式的结果不消除求值产生的副作用。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>实参求值属于调用方。被调用函数的纯度约束其函数体的执行（<a href=\"?clause=expr.pure\">[expr.pure]</a>）。</p>",
        "issues": []
      },
      {
        "key": "effect.local",
        "title": "局部修改",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>纯函数可以对自身可写的局部变量和按值传入的形参赋值。每次调用都有独立的绑定，递归调用也如此。通过接收者、别名或 <code>mut var</code> 字段写入调用方的存储会产生可观察的副作用，即使只读路径允许该写入（<a href=\"?clause=expr.struct\">[expr.struct]</a>）。</p>",
        "issues": []
      },
      {
        "key": "effect.analysis",
        "title": "可达性",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>只有可能执行的操作才影响纯度。控制流和短路求值规则决定分支或表达式执行哪些操作。</p><p class=\"aside\"><b>示例</b> 设 <code>probe</code> 是返回 <code>bool</code> 的非纯函数。表达式 <code>false &amp;&amp; probe()</code> 是纯的，因为右操作数永远不会求值。</p>",
        "issues": []
      },
      {
        "key": "effect.checking",
        "title": "调用与递归",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>若对非纯函数的调用可达，则调用方也是非纯函数。这一规则同样适用于跨文件调用和相互递归的函数之间的调用。虚调用须考虑所有可能的实现（<a href=\"?clause=class.dispatch\">[class.dispatch]</a>）。通过 <code>super</code> 或 <code>super&lt;I&gt;</code> 调用时，检查选中的函数体，包括该函数体内的虚调用。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>纯函数可以递归调用。终止性不属于纯度要求。</p><pre tabindex=\"0\"><code>fun square(x: int): int {\n    return x * x\n}\n\npure fun sum_squares(limit: int): int {\n    var total = 0\n    for (var i = 0; i &lt; limit; i += 1) {\n        total += square(i)\n    }\n    return total\n}</code></pre><p class=\"aside\"><b>示例</b> 假定算术结果在 <code>int</code> 的表示范围内。每次调用都有各自的 <code>total</code> 和 <code>i</code> 绑定。辅助函数 <code>square</code> 仅使用其实参。计算结果仅依赖 <code>limit</code>。</p>",
        "issues": []
      },
      {
        "key": "effect.private",
        "title": "全局绑定",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>纯函数不得读写全局 <code>var</code>。仅当全局 <code>val</code> 的初始化式是常量表达式时，纯函数才可以读取它。公开声明和私有声明均遵循这些规则。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>常量表达式由字面量、枚举成员、<code>noexcept</code> 查询、对先前定义的常量的引用、圆括号和作用于这些表达式的内建一元或二元运算组成。每个参与求值的操作都必须产生有定义的值。</p>",
        "issues": []
      },
      {
        "key": "effect.boundary",
        "title": "外部函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>外部函数、屏障指令和指令语句（<a href=\"?clause=lib.assembly\">[lib.assembly]</a>）都是非纯的。在普通函数中显式调用目标指令是非纯操作（<a href=\"?clause=arch.call\">[arch.call]</a>）。</p><p class=\"aside\"><b>示例</b> 调用 <code>getchar()</code> 读取一个字节的函数是非纯函数，即使它随后丢弃该字节。</p>",
        "issues": []
      },
      {
        "key": "except.throw",
        "title": "抛出与传播",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>throw</code> 的操作数必须具有无载荷的枚举类型。该语句对操作数求值一次，抛出所得的值。若求值本身抛出异常，则传播求值时抛出的异常。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>抛出异常后，执行转入匹配的处理器（<a href=\"?clause=except.handle\">[except.handle]</a>），跳过当前路径上在此之前尚未执行的操作。若本次调用中没有匹配的处理器，普通调用将同一异常值传给调用方。普通调用无需标记。已经发生的副作用仍然有效。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在 <code>try file.open(path)</code> 中，前缀 <code>try</code> 显式标记异常传播。它保留操作数的值和异常集合。外围处理器仍可捕获该异常。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>抛出和处理异常本身均不违反纯度要求。对于相同的实参，纯函数每次完成时的结果必须相同。这项要求也适用于向外传播的异常的类型和值。</p>",
        "issues": []
      },
      {
        "key": "except.infer",
        "title": "异常集合的推导",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>异常集合包含可能向外传播的枚举值。若抛出的值是已知的枚举成员，则计入该成员。否则计入操作数类型的全部成员。调用处计入实参求值可能产生的异常。普通调用还计入被调用函数的异常集合。可挂起的函数体向外传播的异常计入可能抛出这些异常的操作（<a href=\"?clause=stmt.async\">[stmt.async]</a>、<a href=\"?clause=lib.coroutine\">[lib.coroutine]</a>、<a href=\"?clause=lib.generator\">[lib.generator]</a>）。外部调用不允许 Jvav 异常跨越外部接口（<a href=\"?issue=O22\">O22</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>无兜底的必需动态导入在解析失败时产生 <code>dynamic_import_error</code>（<a href=\"?clause=platform.dynamic\">[platform.dynamic]</a>）。有兜底时计入兜底的逃逸异常。可能失败的 <code>!!</code>、可选载荷访问或 <code>as</code> 运行时向下转换计入相应的检查异常。这些运行时异常可由无模式的 <code>catch</code> 或 <code>try?</code> 处理。已证明成功的检查不计入该异常。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>对可达路径上的异常集合取并集。常量短路求值跳过的操作数不参与推导。每个异常交由首个匹配的处理器处理，计入从该处理器向外传播的异常。对于相互递归的定义，跨文件取满足这些规则的最小异常集合。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>异常集合为空的函数具有 <code>noexcept</code> 属性。若显式标有 <code>noexcept</code> 的函数定义推导出的集合非空，则该定义非良构。显式标注本身不改变传播行为或调用约定。</p>",
        "issues": []
      },
      {
        "key": "expr.noexcept",
        "title": "查询表达式",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>常量表达式 <code>noexcept(e)</code> 的类型为 <code>bool</code>。操作数必须良构，但不对其求值。当且仅当 <code>e</code> 的异常集合为空时，结果为真。查询本身的异常集合为空。</p><p class=\"aside\"><b>示例</b> 若 <code>identity</code> 的异常集合为空，但 <code>read()</code> 可能抛出异常，则 <code>noexcept(identity(read()))</code> 为假。查询不会执行读取操作。</p>",
        "issues": []
      },
      {
        "key": "except.handle",
        "title": "处理器的选择",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>从最内层受保护块开始，按源码顺序查找处理器。<code>catch (E.a, E.b)</code> 匹配所列任一成员，类型和值都须相同。枚举绑定精确匹配其类型。<code>catch</code>、<code>catch (e: exception)</code> 和 <code>catch (e)</code> 匹配任意异常。后两者绑定原异常。所有绑定均为只读。未受保护的陷阱仍会导致程序终止。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>处理器显式指定 <code>std.system.fault.system_fault</code> 或其成员时，对应 <code>try</code> 主体的执行受保护（<a href=\"?clause=lib.memory.mapping\">[lib.memory.mapping]</a>）。保护覆盖实参求值及同一线程上的同步调用链，与内联无关。本组守卫和处理器在该保护范围外执行，仍可受外层处理器保护。保护不随任务、挂起点或线程切换传递。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>受保护操作发生可恢复的同步故障时，从内向外按源码顺序查找显式指定该故障的处理器。成员模式只匹配所列成员。守卫为假时继续查找，并保留故障来源。按退出的作用域执行清理。全捕获处理器、<code>try?</code> 和 <code>try!</code> 不截获这种故障。没有匹配的处理器时，故障致命。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>同步故障本身不计入函数的异常集合，也不改变 <code>noexcept</code>。可达的守卫和处理器中抛出的异常仍按通常规则推导。显式 <code>throw</code> 的 <code>system_fault</code> 值是普通异常，包括处理器中显式重抛的值。<code>fastfail()</code>、<code>__fastfail()</code>、不可继续的异常和进程完整性损坏均不可恢复。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>模式匹配后才对可选的 <code>if</code> 守卫求值一次。守卫须为 <code>bool</code>，可以使用处理器的绑定。为假时，用原异常继续测试下一个处理器。守卫抛出的异常向外传播。只有无守卫的匹配才保证消除相应的异常。无守卫且匹配任意异常的处理器必须放在最后。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>若没有匹配的处理器，则继续在外一层受保护块中查找。同一受保护块的处理器不相互保护。受保护块正常完成时，跳过其全部处理器。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>产生值的受保护块和处理块可含多条语句，以末尾表达式为结果。适用 <a href=\"?clause=expr.control\">[expr.control]</a> 的共同结果规则。<code>try</code> 语句至少需要一个处理器。以 <code>try</code> 引入的函数体允许零个或多个处理器（<a href=\"?clause=expr.call\">[expr.call]</a>）。这两种形式都使用语句块，块末尾的表达式不会隐式返回值。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>在表达式中，<code>try</code> 可直接保护一个一元表达式，处理器也可直接给出结果，如 <code>try check(n) catch (input_error.negative) 0</code>。用圆括号或块可扩大保护范围。</p><pre tabindex=\"0\"><code>enum input_error { negative, too_large }\n\npure fun check(n: int): int {\n    if (n &lt; 0) throw input_error.negative\n    if (n &gt; 100) throw input_error.too_large\n    return n\n}\n\npure fun bounded(n: int): int {\n    return try { check(n) }\n        catch (input_error.negative) { 0 }\n        catch (input_error.too_large) { 100 }\n}</code></pre><p class=\"aside\"><b>示例</b> <code>bounded</code> 的异常集合为空。移除最后一个处理器后，<code>input_error.too_large</code> 可以向外传播。此时再给函数加上 <code>noexcept</code>，该定义就非良构。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>内建值类型 <code>exception</code> 保留原异常的类型和成员，可按值复制和传参。捕获、复制和重抛它无需动态分配。对无载荷枚举类型 <code>E</code>，<code>e is E</code> 检查异常是否属于 <code>E</code>。<code>e == E.m</code> 同时比较类型和成员。两个 <code>exception</code> 值也按原异常的身份比较。可交换相等比较的操作数，<code>!is</code> 和 <code>!=</code> 分别取反。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>只读属性 <code>name</code>、<code>type_name</code> 和 <code>member_name</code> 的类型为 <code>string</code>。对于 <code>input_error.too_large</code>，三者分别为 <code>\"input_error.too_large\"</code>、<code>\"input_error\"</code> 和 <code>\"too_large\"</code>。对于没有对应枚举的运行时异常，<code>type_name</code> 为 <code>\"exception\"</code>，另两项均为该异常的名称，例如 <code>\"empty_optional\"</code>。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a>原生目标上的 <code>exception</code> 值占两个机器字，分别为指向静态描述符的指针和一个 <code>uintptr</code> 载荷。描述符在已链接的程序内标识异常成员。绑定枚举的处理器只取得成员。绑定 <code>exception</code> 时，复制、挂起和 <code>throw e</code> 都保留载荷。处理器的守卫条件不成立时，继续传递原异常的两个机器字。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a>只读属性 <code>code</code> 的类型为 <code>uintptr</code>。零表示没有附带数值原因，此时 <code>domain</code> 为 <code>type_name</code>。标准库错误和内建异常的 <code>message</code> 给出该成员的简短说明。没有说明时返回 <code>name</code>。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a>若保存了数值原因，<code>domain</code> 标识解释该值的错误域，例如 <code>\"POSIX\"</code>、<code>\"Win32\"</code> 或 <code>\"getaddrinfo\"</code>。原生桌面目标仅在读取 <code>message</code> 或报告未捕获异常时请求错误说明。无法获得有效文本时沿用成员说明或名称。说明可能随语言环境变化，也可能需要分配内存。程序应根据异常成员、错误域和数值错误码作判断。</p><p id=\"p14\"><a class=\"para\" href=\"#p14\">14</a>原生操作 <code>__system_error(reason, code)</code> 依次对无载荷枚举值和 <code>uintptr</code> 求值，产生一个 <code>exception</code>，不读取全局错误变量。载荷不参与处理器匹配、相等性比较或逃逸异常集合的推导。若能重建所有可观察结果，实现可在内部调用中省略表示的任意部分。</p><pre tabindex=\"0\"><code>enum failure { write_failed }\n\nfun failed(code: uintptr) {\n    throw __system_error(failure.write_failed, code)\n}</code></pre><p id=\"p15\"><a class=\"para\" href=\"#p15\">15</a><code>throw e</code> 重新抛出原异常。若操作数为处理器绑定或其来源已知的只读副本，则仅计入能到达该处理器的异常值。无法确定来源的 <code>exception</code> 值贡献包含所有可捕获异常的开放集合。处理器只排除该路径上实际处理的值。例如，无条件捕获一个枚举后，开放集合排除该枚举，仍包含其他异常。</p><pre tabindex=\"0\"><code>fun checked(n: int): int try {\n    return check(n)\n} catch (input_error.negative) {\n    return 0\n} catch (e) {\n    log(e)\n    throw e\n}</code></pre><p class=\"aside\"><b>示例</b> 假设 <code>log(e)</code> 接受一个 <code>exception</code> 且不抛异常，则 <code>checked</code> 只传播 <code>input_error.too_large</code>。将 <code>throw e</code> 换成 <code>return 100</code> 后，记录异常即完成处理，函数的异常集合为空。</p>",
        "issues": []
      },
      {
        "key": "except.optional",
        "title": "可选值与检查访问",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>T?</code> 为空或包含一个类型为 <code>T</code> 的值。所存载荷须有有限布局。<code>void</code> 不能作为载荷。按载荷类型复制、移动和析构有值的载荷。可选性本身无需单独分配。<code>T??</code> 区分外层为空与外层有值且内层为空。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>类型为 <code>T</code> 的值可隐式包装为有值的 <code>T?</code>。<code>null</code> 根据目标类型表示空的可选值或空指针。<code>x.has_value</code> 恰在 <code>x</code> 有值时为真。将可选值与 <code>null</code> 比较可测试是否为空。需要消歧时对字面量使用 <code>as</code>。</p><pre tabindex=\"0\"><code>fun distinct_states(): bool {\n    val empty: int? = null\n    val outer: int?? = empty\n    val address: int*? = null as int*\n    return outer.has_value &amp;&amp; !outer!!.has_value &amp;&amp; address.has_value\n}</code></pre><p class=\"aside\"><b>示例</b> <code>address</code> 包含一个空指针。若仅用 <code>null</code> 初始化，则外层可选值为空。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>初始化、赋值、传参、返回和运算符匹配均无 <code>T?</code> 到 <code>T</code> 的隐式转换。重载可以直接接受可选值。在已证明稳定表达式有值的路径上，读取时可以采用载荷类型。分支、短路运算、提前退出、契约或成功的检查都可提供证明。写入、别名修改或调用可能使事实失效时须重新证明。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>后缀 <code>x!!</code> 对 <code>x</code> 求值一次，立即检查并解包一层。可选接收者的普通成员访问在访问载荷成员时检查是否有值。两种操作在无值时均抛出可捕获异常。已证明有值时无需运行时检查。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>x ?: y</code> 对 <code>x</code> 求值一次。仅当所得的值与 <code>null</code> 比较相等时，才对 <code>y</code> 求值。若左操作数为可选类型 <code>T?</code>，结果类型为 <code>T</code>，有值时产生其载荷。若两个操作数为相同的可选类型，则结果保留该类型和选中值的有值标记。若载荷不能表示空值，兜底分支为 <code>null</code> 时也保留可选类型。若左操作数为裸指针或函数指针，结果保留原指针类型及其限定符，非空时产生指针本身，不进行解引用。兜底分支必须提供可隐式转换为结果类型的值，或转移控制（<a href=\"?clause=expr.control\">[expr.control]</a>）。异常正常传播。</p><p class=\"aside\"><b>示例</b> 设 <code>p</code> 为裸指针。执行 <code>val q = p ?: return 1</code> 时，若 <code>p == null</code>，则从所在函数返回 1。否则，<code>q</code> 取得 <code>p</code> 的值。上例中的 <code>address</code> 外层可选值有值，因此 <code>address ?: return false</code> 产生空指针。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>?.</code>、<code>?[i]</code> 和 <code>?.(args)</code> 开始或延续安全访问链。裸指针或函数指针为空时视为无值。<code>p!!</code> 检查成功后产生原指针。两种检查均保留解引用或调用指针的原有要求。接收者为空时跳过后续访问、下标、实参及条件写入的右操作数。有值时执行普通访问、写权限及范围检查。后续普通成员访问可延续链。括号结束链。已有的可选结果不因安全访问链再增加一层。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>try? e</code> 对 <code>e</code> 求值一次。若 <code>e</code> 的类型为 <code>void</code>，则该表达式的类型也为 <code>void</code>，求值成功或发生可捕获异常时均正常结束。否则，成功时产生有值的结果，发生可捕获异常时产生空值。<code>try! e</code> 对 <code>e</code> 求值一次，将逃逸异常转为不可捕获的失败。两者均不捕获陷阱。常量求值期间也适用异常处理。异常逃出必需的常量求值或文件初始化式时程序不合式。</p>",
        "issues": []
      },
      {
        "key": "effect.limits",
        "title": "分配与隔离",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>noalloc</code> 禁止可能动态分配存储的语言操作，包括运行时字符串拼接和动态数组创建。固定栈存储及宿主自行进行的内存管理不计入。优化消除分配不能使不合规的源程序合法。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>isolated</code> 允许局部修改和通过显式可写引用修改数据。禁止依赖运行时全局状态、裸指针间接访问、同步、设备操作和外部调用。可读取编译期常量。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>两种性质分别检查，均沿可达调用传递，包括递归和未标注的辅助函数。无法验证的外部调用和目标指令不能满足任一保证。实参求值属于调用方。</p>",
        "issues": []
      },
      {
        "key": "effect.return",
        "title": "正常返回与结果使用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>noreturn</code> 定义的结果类型必须是 <code>void</code>。任何可达路径均不得执行正常返回或到达函数末尾。抛出异常、终止执行和无限循环均符合要求。调用后没有正常后继，异常处理仍然生效。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>nodiscard</code> 要求函数返回值。表达式语句或循环更新式必须显式使用 <code>discard</code> 放弃此类调用的结果。括号不影响此规则。丢弃操作仅求值一次，保留副作用和异常。丢弃有返回值的显式 <code>pure</code> 调用时建议给出警告。</p>",
        "issues": []
      },
      {
        "key": "effect.contract",
        "title": "静态前置条件与后置条件",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>requires</code> 要求调用方在调用前证明条件，函数入口可使用该条件。<code>ensures</code> 要求定义在每次正常返回时证明条件，调用方可在正常返回后使用该条件。条件不参与重载选择，不生成运行时检查。无法证明时程序不合规。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>除 <code>requires true</code> 及 <a href=\"?clause=effect.safety\">[effect.safety]</a> 中的资源条款外，条件由可带守卫的整数比较取合取得到。操作数可以是十进制整数、内建整数类型的极值（<a href=\"?clause=types.integer\">[types.integer]</a>）、按值传入的整数形参的入口值或后置条件中的返回值 <code>result</code>。位宽至多 64 位。比较按数学整数进行。重复的子句取合取。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>比较的任一侧也可以直接调用支持符号求值的 <code>constexpr</code> 函数。函数的形参须为按值传入的整数，返回值须为整数。名字查找和导入遵循普通调用规则。实参可包含嵌套调用，所有实参均须显式提供。每条执行该调用的路径都须满足被调用函数的前置条件，并保证调用有定义。函数内部运算仍遵循各自的位宽和转换规则。</p><pre tabindex=\"0\"><code>import std.math\n\nfun average(a: int, b: int): int\n    requires a &gt;= 0 &amp;&amp; b &gt;= 0\n    ensures result &gt;= min(a, b) &amp;&amp; result &lt;= max(a, b)\n    = ((a as int64 + b) / 2) as int</code></pre><p class=\"aside\"><b>注</b> 先拓宽再相加可以避免和发生回绕。契约中的 <code>min</code> 和 <code>max</code> 调用没有运行时开销。</p><pre tabindex=\"0\"><code>pure noalloc fun limit_volume(value: int, maximum: int): int\n    requires maximum &gt;= 0\n    ensures result &gt;= 0 &amp;&amp; result &lt;= maximum\n    = value.coerce_in(0, maximum)</code></pre>",
        "issues": []
      },
      {
        "key": "effect.inference",
        "title": "契约推导",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>即使没有显式说明符，函数定义也可以证明函数是纯函数、满足隔离要求、不分配内存、没有异常逸出或没有正常出口。要求调用方使用结果的 <code>nodiscard</code> 必须显式声明。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>整数除法与取余要求除数非零，定长数组的下标必须落在数组内。调用时须将实参代入被调用函数的前置条件并证明条件成立。函数体内的检查可在到达操作的路径上证明这些事实。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>公开函数和私有函数的普通前置条件都须显式声明。建议的条件既不约束调用方，也不能作为函数体内的假设。普通函数未声明前置条件时，无须在编译期证明整数除数非零。若能证明执行到该操作时除数为零，则程序不合规（<a href=\"?clause=expr.integer\">[expr.integer]</a>）。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>requires true</code> 必须是唯一的前置条件。它允许形参类型所能表示的所有输入。函数定义须在这个范围内证明上述安全条件。此声明不保证函数终止，也不禁止抛出异常。</p><pre tabindex=\"0\"><code>private fun quotient(a: int, b: int): int = a / b\n\nfun divide(a: int, b: int): int requires b != 0 = a / b\n\nfun ratio_or_zero(a: int, b: int): int requires true {\n    if (b == 0) return 0\n    return divide(a, b)\n}</code></pre><p class=\"aside\"><b>示例</b> 只有 <code>divide</code> 要求第二个实参非零。<code>ratio_or_zero</code> 中的提前返回保证了调用时满足这个条件。删去提前返回后，输入 <code>(0, 0)</code> 会到达调用点，违反前置条件。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>前置条件中的比较可以带有 <code>!enabled ||</code> 或 <code>enabled ||</code> 形式的守卫，其中 <code>enabled</code> 是按值传入的布尔形参。仅当左操作数为假时才要求比较成立。每个守卫只约束紧随其后的一个比较。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>推导出的后置条件在每个正常出口都成立。它可以限定返回值的范围，描述返回值与形参入口值的关系，或指出布尔结果为真时输入满足的条件。最后一类条件仅可用于调用返回真的路径。</p>",
        "issues": []
      },
      {
        "key": "effect.facts",
        "title": "结果推理",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>每条可达的正常返回路径都贡献可能的结果。所有正常返回共有的事实可供调用后使用。比较、布尔守卫和提前退出可缩小分支内的可能范围。调用代入入口处的实参值。给形参重新赋值不能追溯改变入口值。异常退出不提供结果。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>整数推理须考虑转换、位宽、有无符号及回绕。推导出的界必须包含操作可能产生的全部可表示结果。例如，先拓宽 <code>int</code> 再取绝对值允许得到 <i class=\"math\">2<sup>31</sup></i>。显示非负保证时可以省略成立但信息量较低的上界。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>摘要可以将结果与一个或多个输入值关联，列出候选值，约束序列长度，或给出谓词为真时蕴含的条件。蕴含不能反向使用。例如，可表示性测试成功时，可在真分支中收窄输入范围。摘要可以使用显式契约源文法以外的公式。见 <a href=\"?clause=lib.facts\">[lib.facts]</a>。</p><p class=\"aside\"><b>注</b> 设 <code>int</code> 输入 <i class=\"math\">x</i> 和 <i class=\"math\">y</i> 先拓宽为 <code>int64</code>，再计算 <i class=\"math\">r=x<sup>2</sup>+y<sup>2</sup></i>。若和可表示，由 <i class=\"math\">(x-y)<sup>2</sup>≥ 0</i> 可得 <i class=\"math\">r≥ 2xy</i>。当 <i class=\"math\">x=y=-2<sup>31</sup></i> 时，和回绕为 <i class=\"math\">-2<sup>63</sup></i>。此时仍有 <i class=\"math\">r≡ x<sup>2</sup>+y<sup>2</sup> (mod 2<sup>64</sup>)</i>，但该同余关系不能保证 <i class=\"math\">r</i> 非负。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>若已证明结果条件与入口条件等价，则可沿任一方向收窄取值范围。关系中的实参取调用时的值。调用者随后给变量赋值不会改变这些值。</p><pre tabindex=\"0\"><code>fun shipping_fee(total: int): int {\n    if (total &gt;= 9900) return 0\n    return 800\n}</code></pre><p class=\"aside\"><b>注</b> 运费只可能为 0 或 800。运费为 0 可推出原始总额至少为 9900。反过来，所有满足该条件的总额都对应零运费。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>循环不变式在首次判断条件时成立，且每次到达下一轮条件判断的迭代均须保持它。用递降法证明终止性时，须证明每个继续执行的步骤都使某个量在良基序上严格减小。仅对正常返回给出的保证不能证明终止性。</p><p class=\"aside\"><b>注</b> 设 <code>int</code> 形参 <i class=\"math\">n≥ 0</i>，<i class=\"math\">i</i> 从零开始，在 <i class=\"math\">i&lt;n</i> 时每轮增加一。将各轮的 <i class=\"math\">i</i> 加到初值为零的 <code>int64</code> 累加器中，判断条件时累加器的值为 <i class=\"math\">i(i-1)/2</i>，退出时为 <i class=\"math\">n(n-1)/2</i>。这些公式按数学整数计算，所得上界可由该累加器表示。使用 <code>int</code> 累加器则可能回绕。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>后置条件的反例须满足入口要求，并到达违反后置条件的正常返回点。证明未成功本身不能说明存在这样的输入。</p><p class=\"aside\"><b>注</b> 当两个非负 <code>int</code> 实参均为 <i class=\"math\">2<sup>30</sup></i> 时，计算 <code>(a + b) / 2</code> 会使和回绕到 <i class=\"math\">-2<sup>31</sup></i>。结果 <i class=\"math\">-2<sup>30</sup></i> 违反 <code>ensures result &gt;= 0</code>。诊断可选取任一这样的反例，无须使实参最小。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>比较两个实现时须考虑允许的输入、正常返回值、副作用、异常以及不终止的行为。只在若干样例上相等，或只在两个不同输入域的交集上相等，均不足以证明等价。</p><p class=\"aside\"><b>注</b> 分析可比较同一函数在允许的输入域上的多次调用，报告幂等性、单调性、交换律或结合律。每次调用都须满足各自的前置条件。这些报告不引入新的声明说明符。</p>",
        "issues": []
      },
      {
        "key": "effect.safety",
        "title": "安全与资源契约",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>unsafe fun</code> 可在普通契约之外添加 <code>unsafe requires</code>。安全义务可含带守卫的比较及 <a href=\"?clause=storage.assume\">[storage.assume]</a> 中的谓词。指针须按值传递，元素须有布局且不能是指针。可写要求排除只读目标。范围长度为非负十进制常量或按值传递的至多 64 位无符号形参。对齐量须为正且为二的幂的常量。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>普通调用须证明安全义务。处于 <code>unsafe</code> 内的调用方可承担未证明的安全条件。已知矛盾仍是错误。普通 <code>requires</code> 条件仍须满足。外部函数头可写前置条件，不得声明后置条件。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>__exclusive(h)</code> 表示对按值传入的指针、枚举或句柄形参所标识资源的独占访问。前置条件要求入口时持有该权限。<code>ensures __exclusive(h)</code> 在正常返回时建立权限，<code>ensures !__exclusive(h)</code> 释放权限。每个形参在入口和出口各至多有一个持有条件。同一受跟踪资源的副本共享状态。持有时再次获取，或释放后执行要求持有的操作，均无效。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>unsafe requires</code> 中的 <code>disjoint(a,b,n)</code> 要求从 <code>a</code> 和 <code>b</code> 开始、各含 <code>n</code> 个元素的两个区间互不重叠。该条件本身不授予读写权限。</p><pre tabindex=\"0\"><code>unsafe fun read_at(data: view uint8*, count: usize, i: usize): uint8\n    requires i &lt; count\n    unsafe requires __readable(data, count) {\n    return data[i]\n}</code></pre><p class=\"aside\"><b>示例</b> 即使调用处位于 <code>unsafe</code> 中，仍须证明 <code>i &lt; count</code>。调用方可承担尚未证明的可读性要求。</p><p class=\"aside\"><b>注</b> 访问要求可以限定许可区域，无须指明每次实际访问。若循环对下标满足 <i class=\"math\">0≤ i&lt;n</i> 的每个元素恰好写入一次零，则更强的摘要可以同时给出写入区域和正常返回时各元素的值。若释放操作可能失败，则重试前须检查返回结果或资源状态。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "约定与计算",
    "lead": "声明概要列出公开名字、类型、重载与显式说明符。相应条款规定各组接口的可观察行为。",
    "clauses": [
      {
        "key": "lib.scope",
        "title": "声明概要的读法",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>每份概要描述所列命名空间中的声明。导入只作用于该文件。概要省略函数体及文件局部状态。省去函数体的签名仅在标有 <code>extern</code> 时表示外部函数。扩展函数以接收者为首个实参执行相应操作，接收者只求值一次，查找采用其静态类型。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>驱动程序在绑定前纳入所导入的库命名空间及其依赖。显式输入若声明内置库的某个命名空间，就替代该命名空间的全部内置文件。普通限定名不会请求载入模块。显式全局引用 <code>::std.math.gcd</code> 会请求载入 <code>std.math</code> 及其依赖，但不导入其中的短名。所得编译单元集合遵循 <a href=\"?clause=basic.import\">[basic.import]</a>。</p><p class=\"aside\"><b>注</b> Jvav 标准库原则上不支持在运行时解析字符串来指定操作规则的接口。标准库不会提供格式串接口，无论格式串在编译期还是运行期解析。Jvav 语言本身不禁止用户程序或第三方库定义和使用格式串。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>可移植标量操作不依赖堆或流提供方。原生布局、原始内存、宽文本、文本视图与设备访问需要目标平台支持。概要中的目标选择条件见 <a href=\"?clause=lib.target\">[lib.target]</a>。实验性描述、兼容源码与编译器观察结果另行标明性质。</p>",
        "issues": []
      },
      {
        "key": "lib.index",
        "title": "命名空间索引",
        "html": "<p><a href=\"?view=modules\">浏览全部模块 →</a></p><p class=\"aside\"><b>注</b> 异步结果见 <code>std.concurrency.async</code>（<a href=\"?clause=lib.async\">[lib.async]</a>），协程和生成器见 <code>std.concurrency.coroutine</code>（<a href=\"?clause=lib.coroutine\">[lib.coroutine]</a>、<a href=\"?clause=lib.generator\">[lib.generator]</a>）。</p>",
        "issues": []
      },
      {
        "key": "lib.type.traits",
        "title": "类型特征",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>std.type_traits</code> 以别名模板提供类型变换。<code>conditional&lt;B,T,U&gt;</code> 在 <code>B</code> 为真时指称 <code>T</code>，否则指称 <code>U</code>。两个实参均须为有效类型。<code>common_type&lt;T,T&gt;</code> 指称 <code>T</code>。对不同类型，<code>common_type&lt;T,U&gt;</code> 指称以 <code>T*</code> 和 <code>U*</code> 的解引用结果为两个分支的条件表达式的静态类型。指针类型和表达式均须合法，两个分支均不求值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>underlying_type&lt;T&gt;</code> 和 <code>element_type&lt;T&gt;</code> 指称同名反射属性所描述的类型（<a href=\"?clause=temp.reflect\">[temp.reflect]</a>）。<code>add_pointer&lt;T&gt;</code> 和 <code>add_optional&lt;T&gt;</code> 分别构造 <code>T*</code> 和 <code>T?</code>，遵循通常的类型限制。<code>remove_pointer&lt;T&gt;</code> 和 <code>remove_optional&lt;T&gt;</code> 分别移除最外层的一个指针或可选类型。外层不匹配时保留 <code>T</code>。<code>make_signed&lt;T&gt;</code> 和 <code>make_unsigned&lt;T&gt;</code> 分别指称与整数或字符 <code>T</code> 位宽相同的有符号或无符号整数类型。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在 <code>std.type_traits</code> 中，主模板 <code>is_same&lt;T,U&gt;</code> 返回 <code>false</code>，偏专用化 <code>is_same&lt;T,T&gt;</code> 返回 <code>true</code>。类型别名保留类型身份。仅存在隐式转换不能使两个类型相同。<code>is_one_of&lt;T, Types...&gt;</code> 在参数包中至少有一个类型与 <code>T</code> 相同时返回真。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>std.type_traits</code> 中的类型查询是 <code>consteval</code> 谓词。分类遵循 <a href=\"?clause=temp.reflect\">[temp.reflect]</a>。独立类型属于标量，即使底层类型为整数也保留自身类别。字符属于无符号类型，浮点数属于有符号类型。<code>is_array</code> 包括定长数组和动态数组，<code>is_enum</code> 包括普通枚举和数据枚举。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>可复制构造和可移动构造要求类型完整且非 <code>void</code>，对应操作未被删除。这些查询不授予访问权限。平凡构造和析构谓词要求对应操作平凡。<code>is_trivially_copyable</code> 要求复制构造和析构均平凡，且值及其子对象中均不含引用字段。允许存在填充。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>is_standard_layout</code> 对标量、元素具有标准布局的定长数组，以及满足下列条件的完整结构体和联合体为真。类型无基类型、无虚派发，所有非静态字段均具有标准布局且均非引用。字段可见性不影响此谓词。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>has_padding</code> 检查未使用的存储位，包括对齐间隙、尾部填充、子对象内部的填充，以及联合体或数据枚举的某个分支未用到的存储。无存储的类型返回假。<code>has_unique_object_representations</code> 要求存储大小非零、可平凡复制且无填充。满足这些前提的非浮点标量、元素均满足此谓词的定长数组及非静态字段均满足此谓词的标准布局结构体返回真。独立类型还须检查底层类型。该保证依据存储的值是否相等，与重载运算符无关。上述性质均不保证原子访问。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a><code>is_trivially_relocatable</code> 要求存储大小非零、移动构造和析构平凡且不含引用字段。将表示迁移到另一块满足对齐要求的新存储后，源对象的生存期结束，不再执行析构。该性质不允许据此复制出两个对象。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a><code>is_zero_initializable</code> 检查全零存储是否表示合法初值。满足条件的类型包括函数类型以外的标量、表示无值状态的可选类型、元素均满足条件的固定数组，以及具有逐字段构造方式且各存储字段均满足条件的可平凡复制非多态结构体。普通枚举的首个成员序号为零。此性质不规定默认构造的结果。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a><code>is_bit_castable&lt;From, To&gt;</code> 要求两类型大小相等且非零、具有标准布局、可平凡复制且无填充，并排除函数类型和顶层固定数组。以上三个特征均保守地排除受区间约束的标量。类型不同时，位转换还递归要求存储字段均为公开字段。两端均允许整数、字符、浮点数、以这些数值类型为底层类型的独立类型，以及由这些类型组成的结构体和数组字段。源类型另允许布尔值和普通枚举。目标端的各结构体均须具有逐字段构造方式（<a href=\"?clause=temp.reflect\">[temp.reflect]</a>）。</p>",
        "issues": []
      },
      {
        "key": "lib.meta",
        "title": "参数包与归约",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>std.meta</code> 中，<code>pack_size</code> 统计全部类型，包含重复项。对 <code>T</code> 之后的类型，<code>type_count</code> 统计完全匹配的个数，<code>type_index</code> 返回从零开始的首个匹配位置，未找到时返回 <i class=\"math\">-1</i>。类型身份按 <a href=\"?clause=lib.type.traits\">[lib.type.traits]</a> 判定。空包大小为零。<code>value_sum</code> 与 <code>value_product</code> 采用回绕的 <code>int</code> 算术，单位元分别为零和一。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>min_of</code> 和 <code>max_of</code> 保留首次出现的极值，后续元素须可比较并可赋给累加变量。<code>sum</code> 与 <code>product</code> 从左归约。四者均要求首个实参，返回其类型。对 <i class=\"math\">n</i> 个值执行 <i class=\"math\">n-1</i> 次比较或算术运算。<code>all</code> 与 <code>any</code> 按顺序合并已求值的实参，空包结果分别为真和假。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在 <code>std.algorithm</code> 中，<code>sort</code> 对可索引范围原地进行堆排序。<code>partial_sort</code> 将最小的若干元素按升序排列在开头，个数取请求长度与输入长度中的较小者。两者均不保证稳定性。对向量的 <code>stable_sort</code> 和 <code>sort_by</code> 保持等价元素的相对次序并使用线性辅助空间。按输入次序对每项提取一次键。比较使用 <code>collection_less</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对升序输入，<code>lower_bound</code> 和 <code>upper_bound</code> 分别返回等价元素之前和之后的位置。<code>binary_search</code> 判断是否存在等价元素。<code>find</code> 和 <code>find_if</code> 未找到时返回范围长度。<code>unique</code> 移除相邻重复项。它与 <code>remove_if</code> 均缩短向量并返回移除个数。自由函数 <code>partition</code> 将匹配项移到前面并返回匹配个数。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对两个升序向量中分别出现 <i class=\"math\">m,n</i> 次的等价元素，<code>merge</code>、<code>set_union</code>、<code>set_intersection</code>、<code>set_difference</code> 和 <code>set_symmetric_difference</code> 分别产生 <i class=\"math\">m+n</i>、<i class=\"math\">max(m,n)</i>、<i class=\"math\">min(m,n)</i>、<i class=\"math\">max(m-n,0)</i> 和 <i class=\"math\">|m-n|</i> 份。结果为新的升序向量。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>make_pair</code> 分别推导两个只读字段的类型。<code>make_cell</code> 分配新的共享对象。<code>exchange</code> 替换其值并返回旧值，对固定大小的字段耗时常数，不提供原子性。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>在 <code>std.functional</code> 中，<code>curry(f)</code> 按值捕获二元函数 <code>f</code>。每次求值 <code>curry(f)(a)</code> 都返回一个独立保存 <code>a</code> 的闭包。以 <code>b</code> 调用该闭包时，执行一次 <code>f(a, b)</code> 并返回其结果（<a href=\"?clause=expr.capture\">[expr.capture]</a>）。</p>",
        "issues": []
      },
      {
        "key": "lib.hash",
        "title": "相等和哈希",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>std.utility</code> 的结构约束 <code>Hashable</code> 要求 <code>hash_code(): usize</code>。类型可直接提供该操作。标准库为整数、布尔值、字符、浮点数、字符串及字符串视图提供相应操作。相等的键须产生相同的哈希值。键在哈希容器内时其哈希值须保持稳定。普通变量存储值不附加此要求。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>结构体可声明 <code>fun hash_code(): usize = default</code>。先计算基类的哈希，再按声明顺序调用各实例字段的哈希操作。计入私有字段，排除填充、静态字段和实现引入的存储地址。相等和哈希须分别声明。</p><pre tabindex=\"0\"><code>struct point(val x: int, val y: int) {\n    operator ==(a: point, b: point): bool = default\n    fun hash_code(): usize = default\n}</code></pre>",
        "issues": []
      },
      {
        "key": "lib.iterable",
        "title": "迭代与集合变换",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>std.collections</code> 中的 <code>iterable&lt;T&gt;</code> 以 <code>iterator()</code> 的返回类型作为关联类型。游标必须提供 <code>has_next(): bool</code> 和 <code>next(): T</code>。数组和 <code>span</code> 提供按索引递增的游标。底层存储必须在整个遍历期间有效。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对可迭代对象，<code>for (x in source)</code> 只求值一次 <code>source</code> 并调用一次 <code>iterator()</code>。迭代操作采用普通成员调用的查找规则，包括符合条件的自由函数。每次先调用 <code>has_next()</code>，若为假则结束。否则调用一次 <code>next()</code>，将结果绑定为本轮只读变量 x，再执行循环体。<code>continue</code> 返回条件检查，<code>break</code> 结束循环。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>接口默认方法可声明一个 <code>inline</code> 单参数回调。实参可以是尾随块或括号内的闭包表达式。用 <code>it</code> 或箭头前的显式名字引用元素。回调同步访问调用方变量的原存储，只能直接调用，不能保存或返回。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>回调体是独立的语句作用域，可包含局部声明、分支、循环和嵌套闭包。<code>return</code> 只结束本次回调。返回类型为 <code>void</code> 的回调允许空块并丢弃末尾表达式的结果。需要值时，每条正常结束的路径都须通过显式返回或末尾表达式提供结果。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>iterable&lt;T&gt;</code> 的默认变换方法直接返回惰性序列。<code>map</code> 返回 <code>transforming_sequence</code>，<code>filter</code> 返回 <code>filtering_sequence</code>。两者均保存源和闭包，创建序列时不读取元素。每次遍历都按需执行回调，回调抛出的异常传播给请求元素的一方。<code>take</code>、<code>drop</code>、<code>flat_map</code>、<code>distinct</code> 和 <code>sorted</code> 等变换也可直接用于源集合。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>to_vector()</code> 遍历源一次，按遍历顺序返回一个新向量。反射序列（<a href=\"?clause=temp.reflect\">[temp.reflect]</a>）上的遍历在编译期进行。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>map_now</code> 和 <code>filter_now</code> 仅在调用期间使用回调，立即按遍历顺序产生使用默认分配器的新向量。前者收集每次变换的结果，后者保留谓词为真的原值。若源满足 <code>sized</code>，<code>map_now</code> 先按 <code>size()</code> 预留空间。<code>for_each</code> 对每个元素执行一次操作。空输入不执行回调。异常终止遍历并向调用方传播。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>向量保存原生值和拥有引用。复制元素时复制结构体值或类引用。重新分配缓冲区时移动存活的元素，指向旧存储的引用和视图随之失效。移除元素使对相应槽位的引用和视图失效。通过别名操作或在求值实参期间也遵循这些规则。游标持有来源容器。改变元素个数使原有游标失效，替换元素值保留游标。使用失效游标或越过末尾会终止执行。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a><code>v.push_back(defer make_item(x()))</code> 在扩容前求出 <code>x()</code>。向量准备好槽位后，在该处请求 <code>make_item</code> 的结果（<a href=\"?clause=defer.general\">[defer.general]</a>、<a href=\"?clause=access.result\">[access.result]</a>）。若传入的具名延迟值还会被读取，向量按值取得缓存结果（<a href=\"?clause=defer.demand\">[defer.demand]</a>）。扩容失败不会触发求值。构造成功后才增加长度并使游标失效。构造抛出异常时长度不变，已经完成的扩容仍然有效。普通实参遵循通常的求值、复制和移动规则。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>向量持有一个分配器实例。传入的分配器遵循一般的构造、复制和移动规则。有字段的分配器须显式传入，无字段的分配器可以使用可访问的默认构造方式。分配器和元素均不得含非拥有型引用字段。扩容期间分配器的地址保持不变。最后一个引用释放时，先逆序析构剩余元素，再通过该分配器释放缓冲区，最后析构分配器。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a>双端队列 <code>deque</code> 用环形缓冲区存放元素。<code>queue</code> 按插入顺序移除和遍历元素，<code>stack</code> 按插入顺序的逆序移除和遍历元素。<code>priority_queue</code> 移除最大元素，按堆的存储顺序遍历。<code>list</code> 插入和删除时保持其余节点的地址不变。即使节点地址不变，结构变更也会使原有游标失效。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a>有序容器 <code>map</code> 和 <code>set</code> 使用记录子树大小的红黑树，<code>flat_map</code> 和 <code>flat_set</code> 使用有序数组。两种实现均按键的升序遍历。<code>lower_bound(k)</code> 返回严格小于 <code>k</code> 的键数。<code>entry_at</code> 和 <code>at</code> 的有序位置从零开始。拥有所有权的字符串按码元的字典序比较，其他键须在 <code>&lt;</code> 下保持稳定的严格弱序。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a><code>hash_map</code> 和 <code>hash_set</code> 的遍历顺序未指定。相等的键须有相同的哈希值。存储期间，键的相等关系和哈希值须保持稳定。所有映射在替换值时均保留原键。移动实参会转移所有权。按值查询和遍历要求结果可复制。</p><p id=\"p14\"><a class=\"para\" href=\"#p14\">14</a>每个分配器按其存储类型的元素个数分配空间。链表每次分配一个节点。树和有序数组分别批量分配节点和条目。哈希容器分别持有条目和桶数组的分配器。<code>bit_set</code> 使用默认分配器存储 32 位字。<code>basic_bit_set&lt;A&gt;</code> 接受类型为 <code>A</code> 的字分配器。</p><p id=\"p15\"><a class=\"para\" href=\"#p15\">15</a>对正数请求，容器分配器须提供一块满足对齐要求的新存储、抛出异常或终止执行。释放操作不得抛出异常。插入或预留空间时若分配存储抛出异常，原有元素、顺序和有效游标保持不变，临时存储会被释放。已移动的实参仍处于移出后的状态。这些保证不涵盖容器对象自身的分配。</p><p id=\"p16\"><a class=\"para\" href=\"#p16\">16</a>使用 <code>throwing_allocator</code> 时，容量无法表示会抛出 <code>allocation_error.size_overflow</code>。哈希容器的条目使用此分配器时，若未指定桶分配器，桶数组使用 <code>throwing_allocator&lt;usize&gt;</code>。其他情况下桶分配器默认为 <code>allocator&lt;usize&gt;</code>。</p><p id=\"p17\"><a class=\"para\" href=\"#p17\">17</a>在 <code>std.collections.sequence</code> 中，<code>range(first, end)</code> 从 <code>first</code> 开始递增遍历整数，不含 <code>end</code>。对向量直接调用首个惰性变换或显式调用 <code>as_sequence()</code>，都会保留向量并记录其版本。结构修改会使后续对源的访问失效。每次调用 <code>iterator()</code> 都会开始一次独立遍历。筛选游标可在 <code>has_next()</code> 中预读并缓存一个匹配项。映射游标在 <code>next()</code> 请求元素时执行变换。<code>take(n)</code> 产出 <code>n</code> 个元素后停止读取源。带尾随块的调用根据接收者类型选择方法。集合和序列的 <code>filter { it &gt; 0 }</code> 和 <code>map { it * 2 }</code> 保存闭包，遍历时才执行。保留空实参列表的写法具有相同行为。<code>to_vector()</code> 立即遍历序列并收集结果。</p><p id=\"p18\"><a class=\"para\" href=\"#p18\">18</a>调用 <code>to&lt;C&gt;()</code> 以空实参列表构造新的 <code>C&lt;T&gt;</code>，其中 <code>T</code> 是序列元素类型。遍历一次序列，按 <code>push_back</code>、<code>insert</code>、<code>push</code> 的顺序选择第一个可用操作，逐个传入元素。目标容器决定遍历顺序和重复元素的处理方式。<code>to_vector()</code> 等价于 <code>to&lt;vector&gt;()</code>。</p><p id=\"p19\"><a class=\"para\" href=\"#p19\">19</a>其他可迭代来源在每次遍历首次请求时提供新迭代器。<code>drop</code> 跳过指定项数。<code>drop_while</code> 跳过匹配前缀并保留首个不匹配项。<code>take_while</code> 消耗首个不匹配项后停止。<code>map_indexed</code> 从零开始编号。<code>map_not_null</code> 跳过缺失的结果。<code>zip</code> 随较短序列结束。<code>concat</code> 先访问左序列。<code>flatten</code> 依次遍历内层序列或向量。<code>flat_map</code> 先逐项转换再展开。</p><p id=\"p20\"><a class=\"para\" href=\"#p20\">20</a>每次遍历 <code>distinct</code> 或 <code>distinct_by</code> 时分别记录已产出的键。窗口和分块均为独立的向量。宽度或步长为零时停止执行。<code>chunked</code> 保留不足一块的末尾项。<code>windowed</code> 默认步长为一，只保留完整窗口。<code>sorted</code>、<code>sorted_by</code> 和 <code>reversed</code> 在首次探测时缓存整个输入。</p><p id=\"p21\"><a class=\"para\" href=\"#p21\">21</a>输入为空时，<code>first</code>、<code>last</code>、<code>single</code>、<code>find</code>、<code>reduce</code> 和 <code>average</code> 返回空可选值。<code>single</code> 遇到第二项也返回空可选值。<code>fold</code> 从显式初值开始，<code>reduce</code> 从首项开始。<code>group_by</code> 保留组内次序。<code>associate_by</code> 保留每个键的最后一项。成员方法 <code>partition</code> 返回两个各自保持输入次序的向量，匹配项在第一个向量中。</p>",
        "issues": []
      },
      {
        "key": "lib.async",
        "title": "异步结果与定时器",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>对于 <code>awaitable&lt;T&gt;</code>，<code>done()</code> 表示任务是否已经完成，包括失败的情形。任务完成后，<code>result()</code> 返回保存的结果或抛出保存的异常。<code>awaitable&lt;void&gt;</code> 成功完成时不产生值。两项操作均不驱动事件循环，也不消耗结果。任务完成前调用 <code>result()</code> 会触发陷阱。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>std.concurrency.async</code> 中，<code>sleep(milliseconds: int)</code> 返回 <code>awaitable&lt;void&gt;</code>。非正延时同步完成。正延时以单调时钟经过的毫秒数计量。定时器分辨率和同一线程上的其他工作可能推迟恢复执行的时间。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>when_all</code> 和 <code>when_any</code> 的每个输入以及 <code>wait_for</code> 和 <code>wait_until</code> 的任务实参在模板推导前按 <a href=\"?clause=stmt.async\">[stmt.async]</a> 转换。等待时长等价于调用 <code>sleep</code> 并等待结果，等待事件等价于等待其 <code>wait()</code> 返回的任务，等待子进程等价于等待其 <code>wait_async()</code> 返回的任务。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>when_all</code> 接受一个或多个类型相同的 <code>awaitable&lt;T&gt;</code> 句柄，等待所有输入完成。若有输入失败，等待合并结果时按实参顺序抛出第一个异常。全部成功时，若 <code>T</code> 非 <code>void</code>，结果为按实参顺序排列的 <code>vector&lt;T&gt;</code>。若输入均为 <code>awaitable&lt;void&gt;</code>，结果为 <code>void</code>。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>when_any</code> 接受一个或多个任务，允许结果类型不同。它返回 <code>awaitable&lt;usize&gt;</code>，值为最先完成的任务从零起算的下标。失败也算完成。调用时已有任务完成的，取其中最小的下标。同一句柄出现多次时取首次出现的位置。选择不消耗任何结果，也不取消其他任务。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>yield_now()</code> 将完成操作放入当前事件循环的就绪队列。<code>cancellation_source</code> 的 <code>cancel()</code> 只向其 <code>token</code> 发出一次取消请求。所有副本均可观察到该请求。此时令牌的 <code>wait()</code> 正常完成，<code>cancelled()</code> 返回真，<code>throw_if_cancelled()</code> 抛出 <code>async_error.cancelled</code>。带令牌的休眠在取消先发生时移除计时器并抛出该异常。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>wait_for</code> 接受任务以及时长、取消令牌或两者。<code>wait_until</code> 接受任务、单调时钟截止点和可选的取消令牌。等待返回任务的结果或传播其异常，超时时抛出 <code>async_error.timeout</code>，收到取消请求时抛出 <code>async_error.cancelled</code>。调用时已有多个条件满足的，按上述顺序选择。超时或取消等待后，原任务继续执行。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a><code>async_queue&lt;T&gt;</code> 在同一事件循环中最多缓冲 <code>capacity</code> 个元素。容量为零时抛出 <code>async_error.invalid_capacity</code>。<code>push_async</code> 等待空位并向队尾写入一个元素。<code>pop_async</code> 等待并取出最早入队的元素。等待写入的任务之间、等待读取的任务之间各自按调用顺序执行。等待写入的任务保留自己的实参，该值不计入 <code>size()</code>。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>写入或读取可接受取消令牌。若在传递元素前观察到取消请求，即使已经被唤醒，操作也抛出 <code>async_error.cancelled</code>，不传递元素。未取消的操作遵循以下关闭规则。调用 <code>close()</code> 后，等待中和后续的写入均抛出 <code>async_error.closed</code>。读取仍可取出已入队的元素，队列变空后读取抛出 <code>async_error.closed</code>。重复关闭无额外效果。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>队列按顺序包含 <code>sender</code> 和 <code>receiver</code> 两个端点。释放最后一份发送端与调用 <code>close()</code> 等效。释放最后一份接收端会丢弃未读元素并唤醒等待的写入者。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a><code>async_receiver&lt;T&gt;</code> 实现 <code>async_iterable&lt;T&gt;</code>。每个迭代器与其他迭代器及直接读取者竞争同一队列的元素。等待 <code>has_next_async()</code> 成功得到真时，为本迭代器保留一个元素，直到 <code>next()</code> 取走它或迭代器被释放。同一迭代器上的检查不得重叠。重复检查不会多取元素。队列关闭且读空时，检查得到假，循环自然结束。</p><pre tabindex=\"0\"><code>import std.concurrency.async\nimport std.collections\nimport std.io\n\nasync fun load(n: int): awaitable&lt;int&gt; {\n    await sleep(n)\n    return n\n}\n\nasync fun main() {\n    val a = load(40)\n    val b = load(1)\n    val results = await when_all(a, b)\n    println(results[0], \" \", results[1])\n}</code></pre><p class=\"aside\"><b>示例</b> 在 <code>main</code> 等待合并结果之前，两个定时器都已启动（<a href=\"?clause=stmt.async\">[stmt.async]</a>）。即使第二个先完成，输出仍是 <code>40 1</code>。若等第一次调用完成后再发起第二次调用，两段延时就会依次执行。</p>",
        "issues": []
      },
      {
        "key": "lib.thread",
        "title": "原生线程",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在桌面平台，<code>std.concurrency.thread</code> 的 <code>thread { expression }</code> 立即启动一个原生线程，返回共享句柄 <code>thread&lt;T&gt;</code>。同步 Lambda 按值捕获，结果类型为 <code>T</code>。可选参数 <code>name</code> 请求设置线程名，<code>stack_size</code> 指定栈的字节数，零表示使用系统默认值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在创建句柄的执行器上，<code>join()</code> 阻塞调用线程，<code>await</code> 挂起当前异步调用。两者均在线程结束后读取同一结果或重新抛出同一异常。异步等待保留句柄。最后一个句柄释放时隐式汇合。隐式汇合失败或发现尚未观察的工作线程异常时触发陷阱。</p>",
        "issues": []
      },
      {
        "key": "lib.coroutine",
        "title": "手动恢复的协程",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>std.concurrency.coroutine</code> 中的 <code>coroutine&lt;T&gt;</code> 句柄及其副本共享一次计算。首次启动前和每次执行 <code>yield</code> 后，<code>suspended()</code> 为真。<code>resume()</code> 执行函数体直至挂起或结束（<a href=\"?clause=stmt.yield\">[stmt.yield]</a>）。执行期间 <code>running()</code> 为真。成功、失败或关闭后 <code>done()</code> 为真。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>正常完成后，多次调用 <code>result()</code> 得到相同结果。未处理的异常由推进到该处的 <code>resume()</code> 抛出，随后调用 <code>result()</code> 会再次抛出该异常。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>close()</code> 释放帧和结果，对所有副本生效。重复关闭无副作用。恢复未处于挂起状态的协程、关闭正在执行的协程、在完成前或关闭后读取结果，都会终止程序。</p><pre tabindex=\"0\"><code>import std.concurrency.coroutine\n\nfun compute(n: int): coroutine&lt;int&gt; {\n    var value = n\n    yield\n    value += 2\n    yield\n    return value\n}\n\nfun main(): int {\n    val task = compute(40)\n    while (!task.done()) task.resume()\n    return task.result()\n}</code></pre><p class=\"aside\"><b>示例</b> 前两次推进分别在两条挂起语句处暂停。第三次推进完成计算，<code>main</code> 返回 42。</p>",
        "issues": []
      },
      {
        "key": "lib.generator",
        "title": "生成器与迭代器",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>对 <code>std.concurrency.coroutine</code> 中的 <code>generator&lt;T&gt;</code> 每次调用 <code>iterator()</code> 都使用原始实参开始一次独立遍历。共享引用仍指向同一对象。同一 <code>generator_iterator&lt;T&gt;</code> 的副本共享游标和缓冲的元素。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>仅当没有缓冲的元素时，<code>has_next()</code> 才推进到下一个元素。重复查询保留该元素。<code>next()</code> 取走元素，必要时先推进。未处理的异常由推进迭代器的操作抛出。耗尽或关闭后，<code>has_next()</code> 返回假，调用 <code>next()</code> 会终止程序。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>调用 <code>close()</code> 关闭迭代器或释放最后一个副本时，释放帧内的局部变量、捕获的实参和缓冲的元素。关闭会跳过挂起处 <code>yield</code> 之后的普通语句。退出循环时若仍持有迭代器副本，帧一直保留到关闭或释放最后一个副本。</p><pre tabindex=\"0\"><code>import std.concurrency.coroutine\nimport std.collections.sequence\n\nfun numbers(n: int): generator&lt;int&gt; {\n    var i = 0\n    while (i &lt; n) {\n        yield i\n        i += 1\n    }\n}\n\nfun main(): int {\n    var sum = 0\n    for (x in numbers(100).as_sequence().take(3)) sum += x\n    return sum\n}</code></pre><p class=\"aside\"><b>示例</b> 直接遍历 <code>numbers(100)</code> 能产生 100 个元素。这里的 <code>take(3)</code> 只请求 0、1 和 2（<a href=\"?clause=lib.iterable\">[lib.iterable]</a>）。</p>",
        "issues": []
      },
      {
        "key": "lib.numbers",
        "title": "数学与转换",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>std.math</code> 中的 <code>integer_number</code> 包括受支持的有符号和无符号整数，不含字符类型。<code>number</code> 还包括 <code>float</code> 和 <code>double</code>。自由函数和对应扩展函数遵循相同的规则。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>min</code> 和 <code>max</code> 分别取较小和较大的数。两数相等或比较无序时，两者都返回第二个实参。这两个函数和下文三个以 <code>coerce_</code> 开头的函数均返回各输入值（含区间端点）的公共数值类型（<a href=\"?clause=expr.call\">[expr.call]</a>）。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>若 <i class=\"math\">x&lt;a</i>，<code>x.coerce_at_least(a)</code> 返回 <code>a</code>。若 <i class=\"math\">x&gt;b</i>，<code>x.coerce_at_most(b)</code> 返回 <code>b</code>。各自的条件不成立时，均返回 <code>x</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在实参列表（<a href=\"?clause=expr.args\">[expr.args]</a>）中，<code>a..b</code> 通过 <code>range_to</code> 构造 <code>closed_interval&lt;T&gt;</code>，其中 <code>T</code> 是两个端点的公共数值类型。<code>x.coerce_in(a..b)</code> 和 <code>x.coerce_in(a, b)</code> 都先以 <code>min(a, b)</code> 为下限，再以 <code>max(a, b)</code> 为上限。闭区间包含两个端点，端点顺序不限。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对于整数端点，<code>a..&lt;b</code> 通过 <code>range_until</code> 构造 <code>half_open_interval&lt;T&gt;</code>，其中 <code>T</code> 是两个端点的公共整数类型。对这种区间，<code>coerce_in</code> 只接受整数值。若 <i class=\"math\">a ≥ b</i>，则抛出 <code>interval_error.empty</code>。否则下限为 <i class=\"math\">a</i>，上限为 <i class=\"math\">b-1</i>。</p><p class=\"aside\"><b>示例</b> 设 <code>x = 12</code>，则 <code>x.coerce_in(10..0)</code> 和 <code>coerce_in(x, 0, 10)</code> 都返回 10，<code>x.coerce_in(0..&lt;10)</code> 返回 9。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>对于 <i class=\"math\">N</i> 位整数，<code>abs</code> 在取负前拓宽到 <i class=\"math\">2N</i> 位，保留符号性。<code>gcd</code> 和 <code>lcm</code> 对两个整数取非负结果，以实参的公共整数类型为基础，按同一规则拓宽。目标须支持结果位宽。两个零的最大公约数为零，任一实参为零时最小公倍数为零。对浮点实参，<code>abs</code> 保留其类型。</p><p class=\"aside\"><b>示例</b> 最小 <code>int</code> 的绝对值是类型为 <code>int64</code> 的 <i class=\"math\">2<sup>31</sup></i>。两个 <code>ubitint(65)</code> 实参的最小公倍数类型为 <code>ubitint(130)</code>。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>pow</code> 的底数为整数或浮点数，指数为非负整数。结果类型与底数相同，整数运算按底数位宽回绕。指数为零时，即使底数为零也返回转换为底数类型的一。<code>isqrt</code> 保留输入的整数类型，对非负平方根向下取整，负输入返回 <i class=\"math\">-1</i>。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a><code>floor_div</code> 将整数商向负无穷取整，<code>ceil_div</code> 向正无穷取整。除数 <i class=\"math\">b</i> 非零时，<code>floor_mod</code> 返回 <i class=\"math\">a-b⌊ a/b⌋</i>，非零结果与 <i class=\"math\">b</i> 同号。三个函数均采用公共整数类型，溢出和除零遵循 <a href=\"?clause=expr.integer\">[expr.integer]</a>。</p><p class=\"aside\"><b>示例</b> 实参为 <i class=\"math\">-7</i> 和 <i class=\"math\">3</i> 时，向下取整的商为 <i class=\"math\">-3</i>，向上取整的商为 <i class=\"math\">-2</i>，向下取整除法的余数为 <i class=\"math\">2</i>。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a><code>is_even</code>、<code>is_odd</code> 和 <code>is_square</code> 分别判断整数是否为偶数、奇数和完全平方数。零是偶数，也是完全平方数。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a><code>midpoint</code> 在公共数值类型中计算中点，有限输入不会引起溢出。整数结果向第一个实参舍入。<code>lerp(a, b, t)</code> 在 <i class=\"math\">t=0</i> 时取 <i class=\"math\">a</i>，在 <i class=\"math\">t=1</i> 时取 <i class=\"math\">b</i>，区间内按直线插值，区间外按直线外推。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a><code>double</code> 常量 <code>pi</code>、<code>tau</code> 和 <code>e</code> 分别表示 <i class=\"math\">π</i>、<i class=\"math\">2π</i> 和自然对数的底。<code>radians</code> 将角度转换为弧度，<code>degrees</code> 执行反向转换。<code>is_finite</code>、<code>is_infinite</code> 和 <code>is_nan</code> 分别判断值是否为有限数、无穷或非数。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a>下列宿主环境摘要中的外部函数在运行时调用本机双精度数学库。三角函数的角度以弧度为单位。<code>atan2(y, x)</code> 先传纵坐标。<code>log</code> 表示自然对数。<code>floor</code>、<code>ceil</code>、<code>trunc</code> 和 <code>round</code> 均返回 <code>double</code>，依次向下、向上、向零和向最近整数舍入。最后一种在恰好居中时远离零。定义域错误和范围错误的处理遵循宿主数学库。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a><code>sign</code> 按符号返回 <i class=\"math\">-1</i>、零或一。<code>fits_int</code> 判断是否可表示。饱和转换、加法、减法和乘法将数学结果限制在 32 位有符号范围内。</p>",
        "issues": []
      },
      {
        "key": "lib.bits",
        "title": "字与序列状态",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>popcount</code> 统计置位数。零的前导零和尾随零计数均为 32。二的幂恰有一位置位。旋转距离按模 32 归约，包括负距离。<code>byteswap</code> 反转四个字节的顺序，保留各字节内的位序。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>xorshift32</code> 将零状态替换为一。依次将当前字与其左移 13 位、右移 17 位、左移 5 位的结果异或，每步保留 32 位。返回值即下一状态。该序列用于模拟。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "文本与格式化",
    "lead": "字符分类依据 ASCII 编码。搜索按码元计数。格式化可以产生拥有型字符串，也可以产生供稍后输出使用的描述。",
    "clauses": [
      {
        "key": "lib.ascii",
        "title": "分类与大小写",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>所有谓词对 0 至 127 之外的编码返回假。数字为 48 至 57，大写字母为 65 至 90，小写字母为 97 至 122。字母包含两种大小写，字母数字还包含数字。十六进制数字另含大小写的 A 至 F。<code>hex_value</code> 返回 0 至 15 的相应数值，无效时返回 <i class=\"math\">-1</i>。大小写转换只改变需要转换的字母。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>横向空白编码为 9 和 32。空白为 9 至 13 及 32。控制字符为 0 至 31 及 127。可打印字符为 32 至 126，图形字符为 33 至 126。标点包含字母和数字以外的图形字符。各分类操作耗时常数。</p>",
        "issues": []
      },
      {
        "key": "lib.search",
        "title": "字符串与视图搜索",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>操作数采用相同编码。<code>starts_with</code> 和 <code>ends_with</code> 在对应端点匹配整个模式。<code>find</code> 返回首个匹配的码元偏移，失败时返回文本长度。匹配两端均须为标量边界。空模式在零位置及两端均匹配。即使文本为空，<code>contains</code> 也接受空模式。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>设输入与模式分别含 <i class=\"math\">n</i> 和 <i class=\"math\">m</i> 个码元，首尾匹配耗时至多 <i class=\"math\">O(m+1)</i>，搜索耗时至多 <i class=\"math\">O((n+1)(m+1))</i>。本组操作均不分配存储。</p>",
        "issues": []
      },
      {
        "key": "lib.format",
        "title": "整数表示",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>format_int</code> 接受 2 至 16 的基数，其他基数返回空字符串。表示采用小写数字，不加前缀或填充。零只用一位。负数且仅负数带前导负号，包括最小 <code>int64</code>。<code>binary</code>、<code>octal</code>、<code>decimal</code>、<code>hexadecimal</code> 分别选择基数 2、8、10、16。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>bin</code>、<code>oct</code>、<code>dec</code>、<code>hex</code> 只存储值和相应基数，不构造字符串。<code>formatted_size</code> 按数字位数在线性时间内计算含符号的字节数，基数无效时返回零。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>format_into</code> 填满预留的非空切片。调用方确定切片长度、留待后续切片的低位数及当前是否为首片。只有首片可含符号。<code>format_part</code> 要求相应的可写字节范围。空范围、空目标指针或无效基数使操作在写入前返回假。两者均不追加终止符。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "内存、终止与顺序",
    "lead": "跨度表示一段连续的元素，不拥有这些元素。字节操作规定访问的确切范围。屏障约束调用线程中的访问顺序。",
    "clauses": [
      {
        "key": "lib.span",
        "title": "连续存储的视图",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>span&lt;T&gt;(array)</code> 覆盖定长数组，或元素为内置数值或布尔类型的动态数组。对动态数组，跨度保留原数组的完整 <code>usize</code> 元素个数，重新绑定数组变量不会改变跨度指向的范围。<code>span&lt;T&gt;(p,n)</code> 从 <code>p</code> 起指向连续的 <code>n</code> 个可读元素。可变元素还要求可写存储。仅当元素数为零时可用空指针。调用方须证明范围或在 <code>unsafe</code> 中保证其有效。来源须在所有使用期间存活，包括副本及子跨度的使用。仅用于受保护的直接访存（<a href=\"?clause=except.handle\">[except.handle]</a>）时，<code>unsafe span&lt;T&gt;(p,n)</code> 可以描述已对齐、地址不回绕且映射和页权限尚未确认的范围。构造跨度不探测内存，也不授予访问权限。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>span&lt;T&gt;</code> 和 <code>span&lt;mut T&gt;</code> 允许写入，<code>span&lt;view T&gt;</code> 只允许读取。<code>size()</code> 返回 <code>length</code>，<code>size_bytes()</code> 将其乘以元素步长，<code>empty()</code> 判断是否为零。<code>usize</code> 下标选取单个元素。<code>subspan(offset,count)</code> 保留权限，要求 <i class=\"math\">offset≤ length</i> 且 <i class=\"math\">count≤ length-offset</i>。已知越界非良构，运行时下标越界在故障保护范围内报告 <code>array_bounds_exceeded</code>（<a href=\"?clause=except.handle\">[except.handle]</a>），在范围外触发陷阱。这些操作耗时常数，不分配或释放元素。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>元素类型为 <code>byte</code> 或 <code>uint8</code> 的跨度值可隐式转换为这两种元素类型的跨度，保留地址、长度和源存储的生存期限制。转换可增加只读限制，不得移除。用任一元素类型的定长数组构造跨度时适用相同的访问规则。</p>",
        "issues": []
      },
      {
        "key": "lib.allocator",
        "title": "类型化分配",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>std.memory.allocator</code> 中，默认的 <code>allocator&lt;T&gt;</code> 为支持可写原生指针的非空类型保留存储。<code>allocate(n)</code> 返回能容纳 <code>n</code> 个元素、满足对齐要求的未初始化存储。个数为零时返回空指针。大小溢出或分配失败会终止程序。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>读取元素前，每条到达读取处的路径都必须已初始化该元素。最后一次使用并完成必要的元素析构后，每次非空分配都须用原始指针和元素个数调用 <code>deallocate(p,n)</code>，恰好释放一次。该操作不析构元素。传入空指针且个数为零时无副作用。</p><p class=\"aside\"><b>示例</b> 分配四个整数后，若只给 <code>p[0]</code> 赋过值，可以读取 <code>p[0]</code>，不能读取 <code>p[1]</code>。释放时的个数仍为四。</p>",
        "issues": []
      },
      {
        "key": "lib.bytes",
        "title": "字节操作与终止",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>count</code> 个字节范围内，源须可读，目标须可写。长度为零时允许空指针。<code>copy_bytes</code> 要求范围互不重叠。<code>move_bytes</code> 允许重叠，效果如同先保存全部源字节再写入。<code>fill_bytes</code> 重复写入一个字节。<code>compare_bytes</code> 按无符号字节比较，在首个差异处返回 <i class=\"math\">-1</i> 或 1，相等时返回零。各操作至多耗时线性，辅助空间为常数。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>std.memory</code> 中，<code>byte_value&lt;T&gt;</code> 表示 <code>is_bit_castable&lt;T,T&gt;()</code>（<a href=\"?clause=lib.type.traits\">[lib.type.traits]</a>）。对类型为 <code>From</code> 的值，<code>bit_cast&lt;To&gt;</code> 要求 <code>is_bit_castable&lt;From,To&gt;()</code> 为真，按本机字节序保留所有位。不安全函数 <code>bit_cast_unchecked&lt;To&gt;</code> 要求两端类型大小相等且均满足 <code>byte_value</code>。调用方须保证结果是目标类型的合法表示，并满足生存期与访问约束。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>不安全函数 <code>read_unaligned&lt;T&gt;</code> 和 <code>write_unaligned</code> 对满足 <code>byte_value</code> 的类型 <code>T</code> 恰好传送 <code>sizeof(T)</code> 个字节。调用方须提供从给定字节地址开始的可读或可写范围，无额外的对齐要求。读取时字节须为 <code>T</code> 的合法表示，写入时须保持目标对象的不变式。两种操作均不转换字节序，也不提供原子或易失访问语义。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>fastfail()</code> 调用 <code>__fastfail()</code> 立即触发陷阱，不展开栈、不执行清理，也不刷新待写输出。</p>",
        "issues": []
      },
      {
        "key": "lib.indirect",
        "title": "间接存储的值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>std.memory</code> 的 <code>indirect&lt;T&gt;</code> 持有单独存储的 <code>T</code>。复制按 <code>T</code> 的复制规则构造独立的值。移动转移存储的所有权。析构销毁活跃的值并释放存储。通过持有者取得的引用仅在该存储有效时可用。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>一元 <code>*</code> 依接收者权限返回 <code>ref T</code> 或 <code>mut ref T</code>。成员查找遵循 <a href=\"?clause=expr.deref\">[expr.deref]</a>。包装类型的布局不依赖 <code>T</code> 的大小。构造所存值须有完整布局。</p><pre tabindex=\"0\"><code>enum list {\n    end,\n    cons(head: int, tail: indirect&lt;list&gt;)\n}</code></pre><p class=\"aside\"><b>示例</b> 导入 <code>std.memory</code> 后该载荷具有有限大小。将尾部字段改为 <code>tail: list?</code> 仍会形成按值包含环。</p>",
        "issues": []
      },
      {
        "key": "lib.memory.mapping",
        "title": "文件映射与进程间共享",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>std.memory.mapping</code> 中，<code>file_view.open</code> 映射现有普通文件，不调整文件大小。默认只读。共享可写映射支持显式 <code>flush()</code>，失败时视图保持打开。写时复制的修改仅对当前映射可见。使用映射区的跨度期间须保持文件大小稳定并保留所有者。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>std.memory.mapping</code> 中，<code>mapped_span&lt;T&gt;</code> 借用可写的 <code>span&lt;T&gt;</code>，元素须可按字节复制。长度和下标按元素计，越界触发陷阱。<code>mapped_file</code> 和 <code>writable_file</code> 的 <code>checked_bytes</code> 借用与 <code>bytes</code> 相同的存储。访问期间须保留所有者。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>mapped_span</code> 的下标访问以及不安全操作 <code>__fault_load&lt;T&gt;(address)</code>、<code>__fault_store&lt;T&gt;(address, value)</code> 和 <code>__fault_copy(dst, src, count)</code> 在同步映射页故障时抛出 <code>system_fault.in_page_error</code>。无法建立保护时，在复制前抛出 <code>system_fault.unavailable</code>。读写操作要求对象存活、具有相应访问权限且类型满足 <code>byte_value&lt;T&gt;</code>。读取要求原存储含有合法的值表示。复制的字节范围须满足 <code>__fault_transfer</code> 的要求（<a href=\"?clause=lib.builtins\">[lib.builtins]</a>）。这些操作不保证原子性，也不回滚。失败时可能只写入了值的一部分。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在受保护主体内（<a href=\"?clause=except.handle\">[except.handle]</a>），通过跨度下标、指针下标、指针解引用或间接字段访问进行的非易失直接读写受保护。适用类型包括标量、指针以及可平凡复制且不含引用、无需析构的记录。复合赋值的读和写均受保护。仅计算地址不访问该处的内容。易失访问与原子操作通过原生操作边界受保护，保留易失访问的宽度和原子操作的内存序。隐式资源管理和经借用引用进行的访问不享有此保护。失败的写入可能只完成一部分。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>标准库在桌面与独立 ELF 目标上共用 <code>std.system.fault.system_fault</code>。<code>std.memory.mapping.system_fault</code> 是桌面目标上的兼容别名。独立 ELF 目标的硬件故障分发见 <a href=\"?clause=lib.interrupts\">[lib.interrupts]</a>。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在 x86-64 和 AArch64 桌面目标上，原生 LLVM 后端支持以下行为。同步页故障抛出 <code>in_page_error</code>。Windows 访问违例抛出 <code>access_violation</code>。在 Linux 和 macOS 上，原因码为 <code>SEGV_MAPERR</code> 或 <code>SEGV_ACCERR</code> 的 <code>SIGSEGV</code> 分别抛出 <code>address_not_mapped</code> 或 <code>protection_violation</code>。无法建立保护时，在访问前抛出 <code>unavailable</code>。只有指令与故障地址均匹配时才能恢复。访问任意地址未必触发故障。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>受保护的整数除法或取余在运行时遇到零除数时报告 <code>integer_divide_by_zero</code>。跨度和动态数组下标越界报告 <code>array_bounds_exceeded</code>。这些规则不改变编译期诊断。桌面目标上的原生指令和外部调用仅在平台投递可恢复的同步故障时报告对应成员。浮点环境屏蔽的异常不会因此触发故障。外部调用须允许故障时中止，恢复不保证撤销副作用或清理外部资源。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a><code>system_fault</code> 还可描述原生故障记录。<code>fault_from_seh(code)</code> 接收 Windows 异常记录的 32 位异常码。<code>fault_from_linux_signal(signal, code)</code> 和 <code>fault_from_darwin_signal(signal, code)</code> 分别按 Linux（x86-64 或 AArch64）和 Darwin 的约定解读 <code>si_signo</code> 与 <code>si_code</code>。三者均返回 <code>system_fault?</code>，无法识别时返回 <code>null</code>。调用方应保留原始记录以区分归入同一类别的故障。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>分类函数只读取实参，不安装处理器，也不改变故障能否恢复。仅凭信号编号和原因码无法判定故障是否发生在受保护的访问中。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>在 Linux 和 macOS 上，映射传输需要 <code>SIGBUS</code>，受保护的直接访存同时需要 <code>SIGBUS</code> 和 <code>SIGSEGV</code>。原生操作的保护边界还需要 <code>SIGILL</code>、<code>SIGTRAP</code> 和 <code>SIGFPE</code>，在 Linux 上还需要 <code>SIGSYS</code>。各信号须未被阻塞且在首次安装时采用默认处置方式。已有应用处理器时保护不可用。已安装的处理器须由实现管理至进程结束。恢复得到的异常在相应信号域中携带原因码。Windows 在 <code>NTSTATUS</code> 域中报告访问违例码或底层 I/O 状态码。其他故障沿用平台行为。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a><code>file_view.read_at</code> 和 <code>write_at</code> 从视图内的字节偏移处开始复制整个缓冲区。源和目标须互不重叠，范围须落在视图内。页故障分别抛出 <code>file_error.read_failed</code> 或 <code>file_error.write_failed</code>，并保留原生原因。保护不可用时抛出 <code>file_error.unsupported</code>。写入成功不保证回写成功。用 <code>flush()</code> 观察同步失败。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a><code>shared_memory.create</code> 以独占方式创建初始内容为零的区域。其他进程打开视图前须保留创建者。POSIX 上创建者释放时移除名称。Windows 使用会话本地名称。只读映射拒绝可写访问。各进程须同步存在冲突的访问。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a><code>std.concurrency.sync.named_mutex</code> 在同一 Windows 会话内或有效用户和临时目录相同的 POSIX 进程间标识一把锁。POSIX 保留锁文件。守卫在离开作用域时释放锁。须在获取锁的线程上持有守卫，避免递归加锁和挂起。<code>try_lock</code> 在锁被占用或超时时返回空值。Windows 通过守卫报告持锁者异常退出。POSIX 上该字段为空。</p><p id=\"p14\"><a class=\"para\" href=\"#p14\">14</a>互斥锁名是区分大小写的非空字节序列。构造参数 <code>max_name_bytes</code> 默认为 110。名称为空或超限时抛出 <code>sync_error.creation_failed</code>。不超过 110 字节的名称沿用十六进制表示。较长名称使用前缀 <code>sha256-</code> 加上完整名称的 SHA-256 摘要的十六进制表示。预算本身不参与锁的标识。摘要相同的长名称标识同一把锁。</p>",
        "issues": []
      },
      {
        "key": "lib.primitives",
        "title": "密码学原语与 X25519",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>constant_time_select</code> 的两个值实参均求值，条件为真时取第一个，否则取第二个。主模板用掩码在同一类型的两个 8、16、32 或 64 位整数之间选择。<code>constant_time_swap</code> 读写两处互不重叠的可写位置，当且仅当条件为真时交换其值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>constant_time_equal</code> 将长度视为公开信息。长度不等时返回假。等长时读取两个跨度的全部字节，当且仅当对应字节全部相等时返回真。<code>secure_zero</code> 通过易失访问将所给范围的每个字节写零，不擦除其他副本。两种遍历的耗时均与访问字节数成正比。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>带说明符的函数所受限制见 <a href=\"?clause=expr.constant.time\">[expr.constant.time]</a>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在 <code>std.cryptography.primitives.field25519</code> 中，<code>field_element</code> 按权重递增的顺序存储五个 64 位无符号分量。第 <i class=\"math\">i</i> 个分量的权重为 <i class=\"math\">2<sup>51i</sup></i>，下标从零开始。构造函数原样保存各分量。算术函数接受所有这样的表示，返回模 <i class=\"math\">p=2<sup>255</sup>-19</i> 的最小非负剩余，每个分量均小于 <i class=\"math\">2<sup>51</sup></i>。<code>invert</code> 对非零元素返回乘法逆元，对零返回零。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>from_bytes</code> 按小端序读取区间的前 32 字节，清除第 255 位，再对 <i class=\"math\">p</i> 取模。<code>to_bytes</code> 将规范的小端表示写入目标区间的前 32 字节。区间不足 32 字节时触发陷阱，目标区间可能已部分写入。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>同时导入两个命名空间后，<code>std.cryptography.primitives</code> 中选择和交换的专用化会原样保留所选值的五个分量。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>在 <code>std.cryptography.primitives.x25519</code> 中，<code>x25519</code> 实现 RFC 7748 第 5 节定义的函数。它使用每个区间的前 32 字节，读取标量时按规定置位和清位，以小端序写出规范坐标。区间不足 32 字节时触发陷阱，目标区间可能已部分写入。<code>x25519_public_key</code> 使用基点坐标 9 派生公钥。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a><code>x25519_shared_secret</code> 写出的结果与 <code>x25519</code> 相同，当且仅当输出的 32 字节全为零时返回假。返回假时，调用方须中止密钥协商。私钥生成和后续的密钥派生由调用方负责。</p>",
        "issues": []
      },
      {
        "key": "library.intrinsic",
        "title": "指令接口",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>命名空间 <code>std.intrinsic</code> 中的函数 <code>thread_fence</code> 标有 <code>forceinline</code>，与 <a href=\"?clause=atomics.fences\">[atomics.fences]</a> 中的 <code>atomic_thread_fence</code> 具有相同的形参类型、返回类型和同步语义。</p>",
        "issues": []
      },
      {
        "key": "atomics.order",
        "title": "内存顺序的取值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>命名空间 <code>std.concurrency.atomic</code> 中的枚举 <code>memory_order</code> 有下表所列的五个不同的值。限定名由类型名、记号 <code>.</code> 和第一列中的成员名依次组成。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>两个内存顺序的值相同时，两者相等。此类型仅定义了 <code>==</code> 和 <code>!=</code> 两种比较运算。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>成员</strong></th><th><strong>线程屏障的作用</strong></th></tr><tr><td><code>relaxed</code></td><td>不施加顺序约束。</td></tr><tr><td><code>acquire</code></td><td>先前的读先于后续的读和写。</td></tr><tr><td><code>release</code></td><td>先前的读和写先于后续的写。</td></tr><tr><td><code>acquire_release</code></td><td>同时施加获取和释放两种顺序约束。</td></tr><tr><td><code>sequentially_consistent</code></td><td>同时施加上述两种约束，且所有采用此顺序的屏障构成单一全序。</td></tr></table></div>",
        "issues": []
      },
      {
        "key": "atomics.fences",
        "title": "线程屏障",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>命名空间 <code>std.concurrency.atomic</code> 中的函数 <code>atomic_thread_fence</code> 标有 <code>forceinline</code>，接受一个类型为 <code>memory_order</code> 的实参，返回类型为 <code>void</code>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>调用对实参求值一次，并施加 <a href=\"?clause=atomics.order\">[atomics.order]</a> 规定的顺序约束。先前和后续均以调用线程内的求值顺序为准。顺序一致屏障的全序须与各线程内这些屏障的先后顺序一致。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>即使实参为 <code>relaxed</code>，屏障函数仍是非纯函数。</p><p class=\"aside\"><b>注</b> 屏障不会使普通访问具有原子性。通过共享对象建立线程间同步的规则尚待确定，见 <a href=\"?issue=O20\">O20</a>。</p>",
        "issues": []
      },
      {
        "key": "atomics.values",
        "title": "原子值与原子引用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>std.concurrency.atomic</code> 中，<code>atomic_value&lt;T&gt;</code> 和 <code>is_always_lock_free&lt;T&gt;()</code> 对满足下列条件的类型为真。大小为 1、2、4 或 8 字节，满足 <code>is_trivially_move_constructible</code> 和 <code>has_unique_object_representations</code>（<a href=\"?clause=lib.type.traits\">[lib.type.traits]</a>），且不是固定数组或函数类型。值保留其声明类型。类型还须满足 <code>byte_value&lt;T&gt;</code>（<a href=\"?clause=lib.bytes\">[lib.bytes]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>atomic&lt;T&gt;</code> 存储一个按自身大小对齐的字，禁止复制和移动。须在共享前初始化。<code>atomic_ref&lt;T&gt;</code> 指向生存期内的可写对象，其副本指向同一个字。不安全函数 <code>from_pointer</code> 在地址为空或地址值不是 <code>sizeof(T)</code> 的整数倍时终止执行。存在有效原子引用时只能通过原子操作访问该对象。两种形式均不保护指针所指的对象。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>每次操作均以无锁方式原子访问整个字。<code>load</code> 读取，<code>store</code> 写入。<code>exchange</code> 替换该字并返回原值。强比较交换 <code>compare_exchange</code> 返回观察到的值，当且仅当该值与期望值的每一位均相同时执行替换。比较不调用用户定义的相等运算符。五种读取并运算的操作只适用于整数类型，均返回原值。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>默认顺序为 <code>sequentially_consistent</code>。加载允许宽松、获取或顺序一致，存储允许宽松、释放或顺序一致。读改写允许 <a href=\"?clause=atomics.order\">[atomics.order]</a> 中的所有顺序。比较失败时采用不强于成功顺序的加载顺序。只给出一个顺序时，失败顺序去除其中的释放语义。无效的常量顺序使程序非良构。无效的动态顺序在访问前终止执行。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "流与设备",
    "lead": "流引用由提供方持有的通道。接收字节、交付设备和持久化是三个不同的事件。",
    "clauses": [
      {
        "key": "lib.stream",
        "title": "标准通道",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>三个获取函数分别返回标准输入、标准输出和标准错误。同一通道的多次获取及其副本共享锁、游标和缓冲区。通道由系统拥有。本接口不关闭通道，也不将整数转换为句柄。宿主环境使用枚举，外部提供方使用指针别名 <code>stream</code>（即 <code>stream_state*</code>），参与调用的各方须采用同一种表示。</p>",
        "issues": []
      },
      {
        "key": "lib.lock",
        "title": "独占访问",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>加锁操作每次取得一次不可重入锁。一次打印中的所有项与自动刷新均在同一锁内。<code>lock_stream</code> 显式取得锁。持有者须在独占期间使用相应的 <code>_nolock</code> 操作，并在每条退出路径上用 <code>unlock_stream</code> 配对释放。回调不得重入同一通道。</p>",
        "issues": []
      },
      {
        "key": "lib.transfer",
        "title": "输入、输出与恢复",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>read_byte</code> 返回 0 至 255 的字节值，输入结束返回 <i class=\"math\">-1</i>，失败返回 <i class=\"math\">-2</i>。<code>read</code> 返回实际读取的字节数，可能短于请求。输入结束或请求零字节时返回零，失败返回 <i class=\"math\">-1</i>。批量读取要求目标可写，批量写入要求源可读。所提供的 <code>count</code> 个字节须与通道状态分离。请求零字节时数据指针可为空。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>write</code> 通过独立、有效且可写的 <code>usize*</code> 记录已接收的前缀长度，包含缓冲中的字节。即使请求为零也须提供该指针。失败后从该前缀之后续写。若输入已全部接收，只需重试刷新。刷新失败只保留未发送的后缀。<code>flush</code> 成功表示待写字节已交付设备，不保证持久化。调用方须使用或显式丢弃结果。</p>",
        "issues": []
      },
      {
        "key": "lib.print",
        "title": "打印与定制",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>print</code> 默认使用标准输出，首个流实参可选择通道。每个实参求值一次。打印器按顺序处理各值，不插入分隔符或替换格式占位。全部成功后 <code>println</code> 追加一个 LF。无输出项时 <code>print</code> 成功且不写入，<code>println</code> 写一个 LF。失败返回假，可能已有前缀交付或进入缓冲区。重复整个调用可能导致前缀重复。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>可转换为 <code>view void*</code> 的对象指针以 <code>0x</code> 为前缀，随后输出无前导零的小写十六进制数字。此类指针的空值输出为 <code>0x0</code>。打印不解引用或保存指针。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>所有受支持位宽的整数（包括 <code>bitint(<i class=\"math\">N</i>)</code> 和 <code>ubitint(<i class=\"math\">N</i>)</code>）按十进制输出，不加前导零。零输出为 <code>0</code>，负数以负号开头。布尔值用 <code>true</code> 或 <code>false</code>，<code>integer_format</code> 遵循 <a href=\"?clause=lib.format\">[lib.format]</a>。<code>write_int</code> 使用十进制，<code>write_byte</code> 输出一个字节。<code>char8</code> 原样输出一个字节。单个宽字符须表示一个标量。文本以 UTF-8 输出，保留零并将 UTF-16 代理对一起解码。无效基数或无效标量使该项失败。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>枚举值和数据枚举的具体分支默认只输出当前分支的标识符（<a href=\"?clause=dcl.enum\">[dcl.enum]</a>）。例如，<code>println(cache_kind.data)</code> 输出 <code>data</code> 后追加一个 LF。打印器省略载荷，包括名为 <code>name</code> 的字段。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>静态类型对应的 <code>print_one_nolock</code> 专用化提供流打印器。主模板调用 <code>print_value_nolock</code>，后者的专用化可同时定制流和字符串缓冲区的输出。两者均优先于默认枚举打印器。缺少支持的类型非良构。打印器不得抛出异常或重新获取锁，并须报告失败。<code>print_unbuffered_nolock</code> 接收有效整数项的确切格式化长度。内置打印器不分配中间字符串。设备等待和锁竞争没有固定时间上界。</p>",
        "issues": []
      },
      {
        "key": "lib.device",
        "title": "设备接口",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>提供方提供稳定存储、锁字、容量、缓冲模式、读写能力和同步传输。缓冲区容量和位置均以字节计。持锁期间输入游标不得超过已存大小，已存大小不得超过容量。输出区仅在容量内可写。传输报告实际字节数。设备读取失败返回 <i class=\"math\">-1</i>，设备写入失败返回零。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>宿主配置为标准输入与标准输出各提供 4096 字节的缓冲区。标准错误无缓冲。启动时，若标准输出连接到终端，则采用行缓冲，否则采用全缓冲。两种模式下缓冲区满时都会刷新。行缓冲模式下，LF 也会触发刷新。<code>main</code> 正常返回时尝试刷新标准输出，返回值保持不变。若要求交付，应显式刷新并检查结果。POSIX 使用描述符 0、1、2 并重试被中断的传输。Windows 使用标准句柄与同步文件操作。</p>",
        "issues": []
      },
      {
        "key": "lib.syscall",
        "title": "原生系统调用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>所选获取函数返回内核读写调用号。<code>__syscall3</code> 按目标 ABI 接收调用号与三个机器字，返回有符号结果或负错误号。调用方须满足内核的地址、长度与生存期要求。</p>",
        "issues": []
      },
      {
        "key": "lib.tcp",
        "title": "宿主环境的 TCP 连接",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>tcp_connect</code> 和 <code>tcp_listen</code> 接收数字形式的 IPv4 或 IPv6 地址及主机字节序的端口。地址须含 1 至 45 个字节且无内嵌零。连接端口为 1 至 65535。监听还可指定零以请求可用端口，成功后报告实际绑定的端口。<code>tcp_accept</code> 等待一条生存期独立于监听器的连接。这些调用可能阻塞。使用前须检查所返回对象的 <code>error</code>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>read_some</code> 和 <code>write_some</code> 传输的前缀可能短于请求。对非空目标成功读取零字节表示对端已结束发送。<code>write_all</code> 重复写入直到完成或失败。<code>write_text</code> 发送包含内嵌零的 UTF-8 字节，不附加终止符或 LF。失败时 <code>bytes</code> 记录已完成的字节数。重试从该前缀之后开始。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>shutdown_write</code> 在已排队字节之后结束发送，仍可读取。显式 <code>close</code> 更新所有别名共享的句柄。关闭出错时仅在 <code>is_open()</code> 仍为真时重试。关闭监听器不会关闭已接收的连接。设备接口仅在调用期间使用传入的指针，地址以零结尾。状态零表示成功，本地参数错误或句柄已关闭时可返回 <i class=\"math\">-1</i>，设备错误使用正的系统错误码。</p>",
        "issues": []
      },
      {
        "key": "lib.network.interface",
        "title": "网络接口与本地端点",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 macOS、Linux 和 Windows 上，<code>std.network</code> 中的 <code>network_interface.interfaces()</code> 按未指定的顺序返回快照，包含系统报告的回环接口和未启用的接口。每一项提供名称、描述、索引、启用状态、回环标志和单播地址。最大传输单元（MTU）以字节为单位，无法取得时为零。无法取得链路层地址时返回空字节数组。快照持有自己的数据。名称和索引可能被复用，配置变化后应重新获取快照。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>by_name</code> 精确匹配系统名称，在 Windows 上使用友好名称。<code>by_index</code> 接受任一地址族的非零索引。主索引优先使用 IPv4 索引，缺少时使用 IPv6 索引。找不到接口时抛出 <code>network_error.interface_not_found</code>，系统查询失败时抛出 <code>network_error.interface_query_failed</code>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>tcp.connect</code> 和 <code>tcp.connect_async</code> 的整数目标端口范围为 <code>1..65535</code>（<code>remote_port</code>）。<code>tcp.listen</code> 接受 <code>0..65535</code>（<code>local_port</code>），零表示由系统分配端口。若无法静态确定端口是否合法，写作 <code>try tcp.connect(remote, raw)</code>，检查失败抛出 <code>network_error.invalid_port</code>。也可先用 <code>val p: remote_port = try raw</code> 检查一次，再将 <code>p</code> 传给多次调用（<a href=\"?clause=except.checked\">[except.checked]</a>）。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在 <code>tcp.connect</code> 和 <code>tcp.connect_async</code> 中，<code>local</code> 指定源地址或 <code>ip_endpoint</code>。只指定地址时由系统分配源端口。指定端点时使用其中的端口，零同样表示请求可用端口。<code>via</code> 为每个候选连接指定接口，不影响系统解析器选择接口。两者均省略时由系统选择。</p><pre tabindex=\"0\"><code>val nic = network_interface.by_name(name)\nval listener = tcp.listen(ipv4.any(), 0, via: nic)\nval socket = tcp.connect(remote, 443, local: source, via: nic)\nval packets = udp_socket.bind(source, 0, via: nic)</code></pre><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>tcp.listen</code> 和 <code>std.network.udp</code> 中的 <code>udp_socket.bind</code> 在本地地址和端口之外还接受 <code>via</code>。本地地址须与套接字的地址族一致，显式 IPv6 作用域须与 <code>via</code> 一致。即使传入的接口快照未列出该地址，TCP 和 UDP 也会向系统申请绑定。Windows 的 TCP 监听会先根据接口的当前配置核对地址。<code>ipv4.any()</code> 和 <code>ipv6.any()</code> 分别表示相应地址族的通配地址。在 Windows 上，若 TCP 监听同时指定通配地址和 <code>via</code>，则绑定该接口上唯一匹配的单播地址。没有匹配项或存在多个候选地址时操作失败。可显式指定地址以消除歧义。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在连接或监听前应用绑定要求。绑定失败时不得去掉该要求重试。若没有候选项成功，类型化 TCP 操作抛出 <code>network_error.connect_failed</code> 或 <code>network_error.listen_failed</code>。UDP 返回已关闭的套接字，其 <code>error</code> 非零。所需套接字选项是否可用取决于宿主内核和权限。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>ip_address.scope_id</code> 保存本机的 IPv6 区域索引，零表示未指定。桌面目标的 <code>ip_address.parse</code> 和 TCP、UDP 数字地址参数接受百分号后接非零 32 位无符号十进制索引或接口名称的形式，例如 <code>fe80::1%4</code>。接口名称按 <code>by_name</code> 解析并取 IPv6 索引。输出使用数字索引。索引独立于地址的 16 个字节，随端点传递，不改变套接字的 <code>via</code> 绑定。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>TCP 和 UDP 的 <code>ttl</code> 属性对 IPv4 单播接受 1 至 255，对 IPv6 单播接受 0 至 255。IPv6 还可赋值 <i class=\"math\">-1</i>，请求恢复系统默认值。若系统拒绝设置，抛出 <code>network_error.socket_option_failed</code>。UDP 的 <code>multicast_ttl</code> 接受 0 至 255。IPv6 还可赋值 <i class=\"math\">-1</i> 恢复组播默认跳数。macOS 和 Linux 将 <i class=\"math\">-1</i> 传给系统，Windows 设置为默认的一跳。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>IPv4 UDP 的 <code>join_group</code> 和 <code>leave_group</code> 可用 <code>local</code> 选择一个具体的本地 IPv4 地址。退出时须使用加入时的组和本地地址。指定 <code>via</code> 时使用该接口快照中首个非零 IPv4 地址。IPv6 使用接口索引，组地址指定的区域须与已选接口一致。加入或退出失败返回假。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a><code>multicast_address</code> 独立选择发送 IPv4 组播所用的本地地址。读取时，零地址表示为 <code>null</code>。赋值 <code>null</code> 恢复已绑定接口或系统默认选择。在 IPv6 套接字上访问此属性抛出 <code>network_error.invalid_socket_option</code>。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a><code>assignments</code> 按 <code>addresses</code> 的顺序列出地址前缀、广播地址和点对点对端。未知值为空。接口种类、链路状态、载波、双工模式和管理状态分别记录。链路变化可与地址变化分开报告。</p>",
        "issues": []
      },
      {
        "key": "lib.network.dns.records",
        "title": "DNS 记录与传输",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>dns.query</code> 按顺序查询配置的服务器，或使用指定的数值服务器地址。UDP 回复截断时改用 TCP 重试，重试不计入 UDP 超时。<code>dns_packet</code> 保留全部四个区段，可解码 A、AAAA、CNAME、MX、TXT、SRV、PTR、NS、SOA、HTTPS、SVCB、CAA、DNAME、HINFO、RP、NAPTR 和 URI。SPF、AVC 和 RESINFO 保留分段文本。其他记录保留协议类型编号和原始数据。编码时按类型重建 IN 字段，不使用名称压缩。不透明数据不得包含压缩指针。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>dns_client</code> 可选择 UDP、经身份验证的 TLS 或 HTTPS POST。每个事件循环单独使用客户端。相同的并发问题共享一次交换，各自独立解码结果。缓存容量默认为零。正容量按问题数限制缓存，按插入顺序淘汰。剩余生存期和 HTTP 新鲜度共同限制复用。失败、空答案和过期记录不入缓存。</p>",
        "issues": []
      },
      {
        "key": "lib.host.transfers",
        "title": "文件与异步传输",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>std.io.filesystem</code> 中，<code>random_file</code> 按字节偏移读写，无须共享逻辑游标。传输量小于请求量仍可成功。须按返回的字节数推进偏移。使用受保护区域时须保留区间锁守卫。显式调用 <code>sync()</code> 可获知刷盘失败。直接输入输出的对齐要求、预分配、打洞、克隆、权限和属性名取决于文件系统与宿主。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>已打开文件的 <code>file.permissions</code> 返回所有者和组，以十进制 Unix 标识符或 Windows SID 字符串表示。Unix 模式位在 Windows 上为空。导入 <code>std.io.filesystem.posix</code> 可读取 <code>file.mode</code>，并在 Linux 上读写访问 ACL，在 macOS 上访问扩展 ACL。没有扩展 ACL 时返回空值。导入 <code>std.io.filesystem.windows</code> 可用 SDDL 表示 Windows DACL。通过 <code>file.acl</code> 读取，用 <code>file.set_acl(text)</code> 写入。操作需要相应权限，文本格式取决于宿主。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在 <code>std.io.temporary</code> 中，<code>temporary_file()</code> 独占创建新文件。POSIX 立即移除文件名。Windows 请求关闭时删除。在 <code>std.io.storage</code> 中，<code>volume.volumes()</code> 报告可见挂载点或 Windows 盘符。容量和可用空间均以字节计。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在 <code>std.io.async</code> 中，<code>io_queue</code> 使用共享或调用方提供的工作线程池。每项请求保留设备和字节数组直至完成。每个缓冲区限一个调度线程使用。传输结束前不得关闭设备或通过别名访问存储。提交前检查取消状态。已开始的阻塞操作可能推迟完成。若流读取等待同一池中排队的写入，须为写入留出可用工作线程。<code>io_batch.drain()</code> 取走待处理请求，等待全部完成，按加入顺序返回结果或报告第一个失败。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>目录监听比较连续快照中的名称、种类、长度和修改时间。重命名可表现为删除与创建。采样失败保留前一次快照。同步调用 <code>wait(timeout_ms)</code> 使用系统通知唤醒后比较快照。负值表示无限等待，零表示立即轮询，超时返回空向量。异步等待的间隔须为正。轮询可能漏掉两次采样之间发生又撤销的变化。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>std.io.file</code> 和 <code>std.io.filesystem</code> 的路径须非空且不含零字节。路径长度限制由系统和文件系统决定。Windows 按转换后的 UTF-16 名称及终止符所需的长度分配缓冲区。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>directory.watch_detailed</code> 还比较宿主文件标识和属性。能配对的重命名事件包含相对于监听根目录的新旧路径。同一路径的标识改变时可报告替换。无法唯一配对的移动仍可能表现为删除与创建。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a><code>terminal.read_key_event()</code> 读取一次按键，不回显。字符事件包含一个 Unicode 标量值。可识别的修饰键取决于终端。POSIX 上转义序列的超时按相邻字节之间的毫秒数计，须为非负值。</p>",
        "issues": []
      },
      {
        "key": "lib.host.measurements",
        "title": "进程与宿主测量",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>std.system.process</code> 中，父子进程查询返回观测结果。调用方使用时，对应进程可能已经退出。原生优先级、资源计数和可查询的资源限制因宿主而异。<code>process_group</code> 拥有直接启动的子进程。显式等待按启动顺序返回结果。析构等待尚未结束的子进程，不终止它们。等待前须读完重定向的输出。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>std.system</code> 中，<code>user.current()</code> 标识有效账户。启动时刻由墙上时钟和开机时长估算。在 <code>std.system.hardware</code> 中，使用总计数差为正的连续样本计算处理器利用率。缓存描述和 NUMA 节点以宿主提供的信息为准。内存以字节计，可用内存的估算方法因宿主而异。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>cpu.supports(feature)</code> 查询当前宿主的处理器特性，无法确认支持时返回 <code>false</code>。<code>cpu.features()</code> 返回新的 <code>vector&lt;cpu_feature&gt;</code>，按声明顺序列出当前支持的枚举项，每项只出现一次。这两项查询不改变编译目标的指令集，也不申请额外权限。<code>crc32</code> 表示 Arm CRC 扩展。<code>crc32c</code> 涵盖 Arm CRC 和 x86 SSE4.2 提供的 CRC32C 指令。枚举项 <code>x86_64_baseline</code>、<code>x86_64_v2</code>、<code>x86_64_v3</code> 和 <code>x86_64_v4</code> 依次对应累积的 x86-64 psABI 等级，包含所需的操作系统寄存器状态。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>宿主无法确定是否支持时，<code>cpu.support(feature)</code> 返回空值。<code>cpu.capabilities()</code> 返回的快照保留支持、不支持和未知三种结果，可重复查询。比较两次 <code>cpu.processor_statistics()</code> 的结果时，以处理器组和组内索引配对。同一级缓存可分别列出指令缓存与数据缓存。宿主未提供的拓扑信息和内存压力读数保持缺省。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>向 <code>signal_listener</code> 传入一个信号或非空信号跨度时，以显式选择替换默认集合。存在不支持的信号时，在安装前报错。关闭后恢复原有处理程序。多次信号可合并。</p>",
        "issues": []
      },
      {
        "key": "lib.host.devices",
        "title": "设备与桌面状态",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在 <code>std.device</code> 中，<code>system_device.devices(kind)</code> 按设备种类返回快照。<code>usb_device.devices()</code>、<code>camera.cameras()</code> 和 <code>gamepad.controllers()</code> 分别选取 USB 设备、摄像头和游戏控制器。各入口的 <code>watch()</code> 按相同种类建立监听。枚举不授予打开或操作设备的权限。标识符仅在本机有意义，可能被复用。没有流路径时不能以通用字节流访问。从已打开的流取得的原生句柄随最后一个所有者释放而失效。须分别检查原生错误码与传输字节数。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>例如，<code>system_device.devices(.camera)</code> 由形参确定枚举类型 <code>device_kind</code>。操作设备时，另行导入相应的协议模块。<code>std.device.can</code> 的 <code>open_can</code> 在 Linux 上绑定已有的 CAN 接口。串口适配器须事先进入 SLCAN 数据模式。接口速率与串口波特率分别设置。<code>parse_slcan</code> 只解析一帧，无需打开设备。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>串口默认采用原始模式、八个数据位、无校验位和一个停止位，速率以波特计。RS-485 模式要求 Linux 驱动实现对应的控制操作。设备与显示器监听按请求重新枚举，不隐式启动后台轮询。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在 <code>std.system.desktop</code> 中，主显示器标记、像素模式、刷新率、外接电源状态或电池电量为空时，表示对应信息不可用。Linux 优先读取 XRandR 的当前模式、刷新率和物理 DPI，回退到 DRM 时可能只有首选模式。<code>screen.modes()</code> 列出可用模式。<code>power.batteries()</code> 返回可用的电池读数。Linux 上各电池均提供可比较的能量数据时，按充满时的能量加权计算电量百分比。否则取可用百分比的平均值。休眠抑制对象在生存期内请求阻止空闲休眠。Linux 需要 logind 服务允许持有空闲抑制锁。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>在 <code>std.system.graphics</code> 中，<code>gpu.adapters()</code> 分别报告独立显存、共享内存和建议工作集大小。不可用的字段为空。在界面线程读取显示器的 <code>screen.dpi</code> 或 <code>screen.hdr</code>。两次读取分别查询宿主。需要同一份快照时使用 <code>screen.info()</code>。<code>hdr</code> 表示当前是否启用 HDR，<code>hdr_supported</code> 表示设备是否支持 HDR。二者均可能未知。Linux 不从首选模式推断活动输出的属性。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>对枚举得到的适配器调用 <code>adapter.statistics()</code>。设备忙碌程度以百分比表示。显存用量、容量、进程内存和预算均以字节计。Linux 读取驱动计数器，Windows 报告进程的本地显存用量和预算，macOS 报告 Metal 分配量和建议工作集。缺失的计数器为空，实测零值保留为零。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a><code>screen.wait_vsync()</code> 等待一次系统刷新通知。保留 <code>screen.on_refresh(action)</code> 返回的对象。每次调用 <code>link.dispatch()</code> 都等待一次刷新，再在调用线程执行回调。帧时间戳记录收到通知时的单调时钟读数。此操作不提交画面。宿主无法识别或访问输出时可报告 <code>desktop_error.unavailable</code>。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>时钟监听比较墙上时间、开机时长和唤醒时长。采样抖动可能产生微小差值。时差变更包括夏令时切换。内存监听报告可用字节数越过应用指定阈值的变化。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>在 <code>std.system.clipboard</code> 中，须在界面线程读写 <code>clipboard.text</code>。没有纯文本时读取结果为 <code>null</code>。写入 <code>null</code> 或含空字符的文本时抛出 <code>desktop_error.invalid_argument</code>。发布失败时旧内容可能已被清除。Windows 写入要求存在活动窗口。Linux 通过 libxcb 读写 X11 或 XWayland 的 UTF-8 文本。没有可用的 X 会话时报告不可用。写入进程提供文本直到失去选择权或退出。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a><code>serial_port.ports()</code> 在 macOS 上同时列出 <code>/dev/cu.*</code> 和 <code>/dev/tty.*</code>，两个路径可能对应同一串口。Linux 按 <code>/sys/class/tty</code> 中的设备关联识别设备节点，在没有 sysfs 时仍可识别常见串口名。Windows 列出 COM 端口。枚举不会打开串口。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a>MIDI 解码器的 <code>max_message_bytes</code> 至少为 3，默认值为 65536。存储空间随输入增长。计数包含状态字节及 SysEx 起止字节。消息超限时解码器复位并抛出 <code>device_error.invalid_argument</code>。</p><p id=\"p12\"><a class=\"para\" href=\"#p12\">12</a>在 <code>std.device.midi</code> 中，按端点方向调用 <code>open_midi_input()</code> 或 <code>open_midi_output()</code>。每个输入端口由一个读取方调用 <code>receive()</code> 等待一条完整的 MIDI 1.0 消息。字节序列含状态字节，时间戳记录组装完成时的单调时钟读数。<code>send(message)</code> 或 <code>send(bytes)</code> 立即发送一条消息，忽略时间戳。解码器上限也适用于输入端口。Linux 保留 <code>open_midi()</code> 原始字节流接口。</p><p id=\"p13\"><a class=\"para\" href=\"#p13\">13</a>在 <code>std.device.bluetooth</code> 中，<code>bluetooth_adapters()</code> 枚举本地控制器。<code>bluetooth_device.devices()</code> 读取已配对设备，不发起扫描或配对。经典蓝牙可通过 <code>peer.connect_rfcomm(service)</code> 解析服务 UUID，也可直接传入 1 至 30 的已知通道号。指定本地控制器时使用 <code>adapter.connect_rfcomm(address, channel)</code>，也可将通道号换成服务 UUID。宿主可能无法选择指定控制器。返回的流拥有该通道。在 macOS 上须在打开通道的线程使用并释放它。</p><p id=\"p14\"><a class=\"para\" href=\"#p14\">14</a>HID 报告和相机帧的 <code>max_read_bytes</code> 默认每次读取为 64 MiB。分配返回数组前检查请求容量或帧大小。驱动可能已分配原生缓冲区。PCM 流的 <code>max_channels</code> 默认为 256。容量或通道数为零或超过相应预算时抛出 <code>device_error.invalid_argument</code>。调高预算不改变设备或驱动的支持范围。</p><p class=\"aside\"><b>注</b> <strong>实验性设备 I/O。</strong>三个桌面目标均提供 USB 批量传输、HID 报告、手柄输入、相机采集、PCM 流、MIDI 消息、经典蓝牙 RFCOMM 和磁盘几何信息。Windows 的 USB 传输要求 WinUSB 绑定，相机须在打开它的线程上使用和释放。macOS 和 Windows 的手柄事件来自状态采样，可能漏掉采样间的短按。原始 MIDI 流仍限于 Linux。能枚举到设备不代表能打开它。MIDI 解码器独立于流后端处理字节。</p><p class=\"aside\"><b>注</b> <strong>实验性原生界面。</strong><a href=\"?module=std.ui\"><code>std.ui</code></a> 的原生宿主每次调用 <code>run()</code> 显示一个窗口，在 macOS 上使用主线程，在 Windows 上使用调用方的 UI 线程。标记涵盖原生窗口显示和事件分派。应用也可自行实现宿主来呈现窗口描述。</p><p id=\"p15\"><a class=\"para\" href=\"#p15\">15</a><code>system_device.properties()</code> 按需读取描述信息。厂商与产品标识符在各自总线内解释。<code>disk_geometry</code> 中可用的物理扇区大小、对齐量与传输大小均以字节计。<code>serial_options</code> 可选择驱动支持的数据位、校验位、停止位与流控制。</p><p id=\"p16\"><a class=\"para\" href=\"#p16\">16</a><code>adapter.capabilities()</code> 要求能匹配到 Metal、Direct3D 12 或 Vulkan 设备。无法匹配时报告 <code>desktop_error.unavailable</code>。<code>gpu.vulkan_devices()</code> 独立于显示器列表枚举 Vulkan 设备。每份快照只描述一个后端。查询不可用或不适用时，<code>support(feature)</code> 返回空值。<code>supports(feature)</code> 仅在确认支持时返回真。<code>features()</code> 按声明顺序列出确认支持的项，每项只出现一次。</p><p id=\"p17\"><a class=\"para\" href=\"#p17\">17</a>Vulkan 扩展名称和版本与各特性位分别保留。使用 <code>include_formats: true</code> 请求的快照还可按原生名称查询各格式的能力。仅列出格式不保证支持任何具体用途。应用需要自行启用对应特性并创建资源。</p><p id=\"p18\"><a class=\"para\" href=\"#p18\">18</a>Vulkan 的 <code>queue_families()</code>、<code>memory_types()</code> 和 <code>memory_heaps()</code> 保留原生顺序。设备级各标志可以来自不同的队列族或内存类型。若多项条件须同时满足，应在同一条目上判断。每个内存类型的 <code>heap_index</code> 指向同一快照中的内存堆。容量、进程预算与进程用量以字节计。其他后端的这三个列表为空。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "目标与指令接口",
    "lead": "源文件选择先于名字查找。选入的接口仍可能要求特定执行环境或输出格式。",
    "clauses": [
      {
        "key": "lib.target",
        "title": "源文件选择",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>条件组可以包含整个文件，包括命名空间和导入（<a href=\"?clause=lib.target.conditional\">[lib.target.conditional]</a>）。仅选入的源码贡献声明，选入集合内的冲突仍是错误。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>为兼容已有源码，文件开头的 <code>// jvav:target </code> 后可写一个标签。开头允许 UTF-8 字节序标记。标签之后的首个空格、制表或换行结束标签。可识别的标签匹配编译目标时选入文件。无标签或无法识别的标签均保留文件。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>desktop</code> 选择非移动的宿主目标。<code>desktop_posix</code> 从中排除 Windows。<code>desktop_non_linux</code> 选择 Windows 和 macOS。</p>",
        "issues": []
      },
      {
        "key": "lib.target.conditional",
        "title": "条件编译",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在选入的文件中，指令以注释之外一行的首个非空白字符 <code>#</code> 开始，至下一处换行或文件末尾结束。分支选择先于导入收集、语法分析和名字查找。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>一个条件组由 <code>#if</code>、零个或多个 <code>#elif</code>、可选的 <code>#else</code> 和匹配的 <code>#endif</code> 组成。条件组可以嵌套。选入首个条件为真的分支。若条件均为假，则选入末尾的备选分支（若有）。未选入分支中仅条件组的结构有效。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>条件的类型为 <code>bool</code>。表达式允许使用布尔值、64 位有符号整数、字符串、圆括号、<code>!</code>、关系和相等运算符、<code>&amp;&amp;</code> 与 <code>||</code>。比较的两个操作数类型相同。布尔值只能比较相等或不等。逻辑运算符采用短路求值。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>选入的 <code>#define</code> 为本文件的后续指令引入名字。名字后可跟表达式，表达式前可写 <code>=</code>。默认值为 <code>true</code>。重新定义前须用 <code>#undef</code> 移除原定义。表达式 <code>defined(name)</code> 检查名字是否已定义，即使值为假也可成立。对未绑定的名字求值非良构。定义不替换源码中的词法单元。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>保留前缀 <code>target.</code> 提供布尔属性 <code>windows</code>、<code>linux</code>、<code>darwin</code>、<code>android</code>、<code>ios</code>、<code>posix</code>、<code>desktop</code>、<code>mobile</code>、<code>hosted</code>、<code>provider</code>、<code>freestanding</code>、<code>uefi</code>、<code>x86_64</code>、<code>aarch64</code>、<code>jvm</code>、<code>msil</code>、<code>wasm</code>、<code>vulkan</code>、<code>debug</code> 和 <code>release</code>。托管目标和着色器目标清除原生平台与架构属性。构建配置独立于优化。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>target.desktop</code> 在 Linux、macOS 和 Windows 上为真。<code>target.mobile</code> 在 Android 和 iOS 上为真。两者的并集为 <code>target.hosted</code>。<code>target.posix</code> 选取除 Windows 以外的宿主目标。字符串属性 <code>target.allocation_failure</code> 默认为 <code>\"terminate\"</code>，原生产物要求分配失败可恢复时为 <code>\"propagate\"</code>。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>选入的 <code>#error</code> 使程序非良构。选入的 <code>#warning</code> 请求发出警告。两种指令均须提供诊断消息。</p>",
        "issues": []
      },
      {
        "key": "lib.build",
        "title": "项目描述",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在项目模式下，单独翻译的 <code>build.jvav</code> 导入 <code>std.build</code> 并定义非模板函数 <code>build</code>。该函数按值接收一个 <code>build_context</code>。返回类型为 <code>void</code> 的普通构建函数通过上下文登记一个或多个构建目标。返回 <code>project</code> 或 <code>library</code> 的构建函数以返回对象为唯一目标。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>library</code> 登记库，<code>application</code> 和 <code>executable</code> 登记应用。接收配置闭包的重载在登记后立即以该目标为接收者调用闭包一次，并返回同一对象（<a href=\"?clause=expr.closure\">[expr.closure]</a>）。</p><pre tabindex=\"0\"><code>fun build(context: build_context) {\n    context.library(\"geometry\") {\n        version = \"1.0.0\"\n    }\n}</code></pre><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>build_context</code> 的只读标志映射到同一个 <code>uint16</code>（<a href=\"?clause=storage.bits\">[storage.bits]</a>）。按位号从 0 到 11 依次为 <code>jvm</code>、<code>msil</code>、<code>windows</code>、<code>linux</code>、<code>darwin</code>、<code>aarch64</code>、<code>x86_64</code>、<code>release</code>、<code>android</code>、<code>ios</code>、<code>uefi</code>、<code>freestanding</code>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>普通构建函数在发现源文件之前，以包目录为工作目录在宿主机上执行。<code>consteval</code> 构建函数在翻译期间求值。两种情况下，上下文均描述请求的输出目标。输出为 JVM 或 MSIL 时，所有原生平台标志均为假。<code>release</code> 标志表示是否请求发布构建。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>对于相同的脚本和构建上下文，若输入未变，实现可复用普通构建函数上次成功执行的结果。复用结果时跳过构建函数的执行，仍然发现源文件。在构建目标上调用 <code>rerun_always</code> 可禁止复用该结果。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在构建目标上调用 <code>rerun_if_changed</code> 可指定文件或目录树，相对路径以包目录为基准。调用 <code>rerun_if_env_changed</code> 可指定环境变量，未设置的变量与值为空的变量有别。若两种调用均未出现，则默认以包内文件为输入。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>构建目标的名称提供默认输出文件的主名。名称非空，不得含控制字符或保留的文件名字符，也不得以句点或空格结尾。构造时指定名称和可选的版本，版本默认为 <code>0.1.0</code>。每个对象的依赖列表初始为空。对构建目标的 <code>dependency</code> 调用按调用顺序确定其依赖。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>源文件发现对于单个目标从 <code>src</code> 目录、对于多个目标从各自的 <code>&lt;name&gt;/src</code> 目录递归收集普通 <code>.jvav</code> 文件，按路径排序并跳过嵌套项目目录。须至少有一个源文件。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>在构建目标上调用 <code>define</code> 为该包的各个源文件提供指令的初始定义。定义不在包之间传播。构建脚本本身使用宿主机条件，其 <code>build_context</code> 描述请求的输出目标。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>普通构建函数可以分别给应用或库设置 <code>target</code>、<code>environment</code>、<code>red_zone</code>、<code>simd</code> 和 <code>code_model</code>。未设置的选项沿用请求目标的默认值。构建上下文描述传入的请求，产物源码的条件编译使用解析后的目标。</p><p id=\"p11\"><a class=\"para\" href=\"#p11\">11</a><code>environment = freestanding</code> 选择独立 ELF 目标。此时 <code>target.provider</code> 与 <code>target.freestanding</code> 为真。UEFI 也满足 <code>target.freestanding</code>。<code>red_zone = false</code> 禁止生成的函数使用栈指针下方的保留区。<code>simd = false</code> 限制编译器生成的代码只使用通用寄存器。<code>kernel_model</code> 适用于 x86-64 的 Linux 和独立 ELF 目标，控制寻址方式。程序的装载地址由链接布局决定。</p>",
        "issues": []
      },
      {
        "key": "lib.build.link",
        "title": "独立 ELF 链接布局",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>对独立 ELF 应用，普通构建函数可以调用一次 <code>std.build.link</code> 的 <code>layout</code>，也可以用 <code>linker_script</code> 指定外部脚本路径。两者互斥。相对路径以包目录为基准。均未指定时，入口是 <code>_start</code>，布局由实现决定。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>entry</code> 指定入口符号，默认为 <code>_start</code>。在声明首个输出节之前，<code>address</code> 设置虚拟基址，默认为零；<code>load_address</code> 设置物理基址，默认与虚拟基址相同。未显式指定装载地址的输出节沿用两个基址之差。大小和对齐量以字节为单位。对齐量须为二的非负整数次幂。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>section</code> 按声明顺序收集输入节。<code>include</code> 选取匹配的输入节，<code>keep</code> 还使其免于链接时的垃圾回收，<code>discard_sections</code> 丢弃匹配的输入节。模式可包含 <code>*</code> 和 <code>?</code>。节内的 <code>reserve</code> 推进位置计数器。<code>noload</code> 节占用内存而无文件内容。<code>symbol</code> 为当前虚拟地址命名，<code>align</code> 将当前位置向上取整到给定对齐量的整数倍。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>若显式声明了 <code>segment</code>，则每个输出节须位于一个这样的段内。段默认可读，不得同时请求写入与执行权限。若未显式声明段，链接器根据输出节生成段。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>在独立环境的代码中，<code>std.link</code> 的 <code>symbol_address</code> 接收表示符号名的常量字符串，以 <code>uintptr</code> 返回该符号的地址。此操作不读写内存。引用的符号须在最终链接时解析。</p>",
        "issues": []
      },
      {
        "key": "lib.builtins",
        "title": "编译器操作",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>内存谓词及假定见 <a href=\"?clause=storage.assume\">[storage.assume]</a>。<code>__fastfail</code> 见 <a href=\"?clause=lib.bytes\">[lib.bytes]</a>，<code>__syscall3</code> 见 <a href=\"?clause=lib.syscall\">[lib.syscall]</a>。下列 <code>T</code> 与 <code>enum</code> 是各操作的类型占位记号。使用这些保留名字无需导入。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>__exchange_acquire</code> 以获取顺序原子替换一个字并返回旧值。<code>__store_release</code> 以释放顺序原子写入。两者都要求存活、可写、按四字节对齐的 <code>uint32</code>。替换还要求可读。仅在无法证明这些前提时要求 <code>unsafe</code>（<a href=\"?clause=storage.safety\">[storage.safety]</a>）。<code>__fence</code> 按 <a href=\"?clause=atomics.order\">[atomics.order]</a> 中的枚举位置应用相应顺序。</p>",
        "issues": []
      },
      {
        "key": "lib.symbols",
        "title": "原生符号属性",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>原生符号属性沿用 <a href=\"?clause=temp.annotation\">[temp.annotation]</a> 的方括号语法。可见的同名类型优先。内建属性不计入反射所得的注解。每种属性在同一定义上至多出现一次。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>属性可用于顶层运行期变量和只有一个运行期实现的顶层函数定义。成员、模板、外部声明、协程和仅在编译期存在的声明均不得使用这些属性。名字实参须为非空且不含控制字符的 UTF-8 字符串字面量。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>[section(\"name\")]</code> 指定定义在目标文件中所属的输入段。单独使用此属性时，未使用的定义仍可被消除。段名须符合目标格式的要求，最终布局由链接器决定。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>[keep]</code> 要求在优化和链接器回收未使用的段时保留该定义，前提是其目标文件参与链接。此属性保持原有的链接属性和可见性。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a><code>[export]</code> 使定义以其非限定名参与外部链接。<code>[export(\"name\")]</code> 显式指定外部名字。外部名字须唯一。两种形式均隐含 <code>[keep]</code>，并保持原有的调用约定、数据表示和源码访问规则。</p><pre tabindex=\"0\"><code>[section(\".meta\"), keep]\nprivate val signature: uint8[4] = {74, 86, 65, 86}\n\n[export(\"boot_entry\"), section(\".init.text\")]\nprivate fun start(): int = 0</code></pre>",
        "issues": []
      },
      {
        "key": "lib.assembly",
        "title": "指令语句",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>命名空间 <code>std.intrinsic.aarch64</code>、<code>std.intrinsic.x86_64</code>、<code>std.intrinsic.jvm</code> 和 <code>std.intrinsic.msil</code> 提供指令名。指令语句由可见的指令名和圆括号括起的操作数列表组成。左圆括号必须与指令名位于同一行。指令语句是非纯操作。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>助记符用小写字母书写，句点逐一替换为下划线。<code>break</code>、<code>return</code> 和 <code>throw</code> 末尾须加下划线。条件分支的指令名包含所选条件，如 <code>b_ge(done)</code>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>调用构成更大表达式的一部分时，适用普通表达式的规则。与寄存器同名的局部绑定隐藏该寄存器。以 Jvav 值为实参调用原生指令时，适用 <a href=\"?clause=arch.call\">[arch.call]</a> 的规则。分支可以用标签指明目标。指令所属的目标平台必须唯一确定，并须支持所用指令、操作数形式及所需特性。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>同一块中连续出现且目标相同的指令语句组成一个序列。语句 <code>label(name)</code> 在序列中定义一个位置。标识符在序列内必须唯一，且不得与物理寄存器同名。分支可以引用在后文定义的标签。分支与所引用的标签须位于同一序列。</p>",
        "issues": []
      },
      {
        "key": "lib.native",
        "title": "原生指令",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>原生指令序列若构成整个函数体并以控制转移结束，则由该序列履行调用约定。序列从函数入口规定的位置取得实参，并须按约定保留寄存器和栈状态。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>此类函数不得抛出异常。形参数量须固定，各运行时形参均按值接收标量。返回类型须为标量类型或 <code>void</code>。签名中的整数类型宽度不得超过 64 位。此类函数不得声明为 <code>forceinline</code>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>unsafe naked fun</code> 显式要求上述完整指令体。为兼容已有程序，允许省略 <code>naked</code>。原生裸指令须位于 <code>unsafe</code> 上下文中，或构成 <code>unsafe</code> 函数的完整指令体。使用受检绑定操作数的指令遵循下述规则。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>函数类型的 <code>constexpr</code> 形参可指代具名函数或无捕获闭包。声明身份决定特化，该形参不占用实参寄存器。在裸函数体中，x86-64 的 <code>call(symbol_of(f))</code> 与 AArch64 的 <code>bl(symbol_of(f))</code> 直接调用该形参指定的函数。编写者负责准备实参寄存器、对齐栈并按需保存寄存器。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>在裸函数体中，<code>code_align(N)</code> 将下一条指令对齐到 <code>N</code> 字节边界，并将入口对齐量提高到至少 <code>N</code> 字节。整数字面量 <code>N</code> 须为 1 至 4096 之间的二次幂。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>不安全表达式 <code>__entry_address(f(args))</code> 选择仅有编译期实参的裸函数，以 <code>uintptr</code> 返回入口地址，不执行该函数。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>对于声明为 <code>noalloc unsafe naked</code> 的函数，编写者须保证手写指令不分配动态存储。实现检查该函数所绑定的每个编译期回调的分配效应。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a><code>register_of(name)</code> 将本地整数值绑定到编译器分配的寄存器。绑定指令独立成序列。第一操作数若绑定到值，须为可写局部变量。输入还可使用按值形参。整数位宽须相同，且为 32 或 64。访问控制寄存器时可直接写局部名字，须使用 64 位值并置于显式 <code>unsafe</code> 块内。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>普通代码中的原生指令序列可访问寄存器和内存，也可转移控制。物理寄存器的值不保证跨序列保留。若继续执行普通代码，序列须恢复栈指针等必要状态。若直接返回调用方，序列须遵守所在函数的调用约定。</p><pre tabindex=\"0\"><code>import std.intrinsic.aarch64\n\nfun sum(a: int64, b: int64): int64 {\n    add(x0, x0, x1)\n    ret()\n}</code></pre><p class=\"aside\"><b>示例</b> 在 AArch64 上，两个实参分别位于 <code>x0</code> 和 <code>x1</code>。加法用两数之和替换第一个实参。在 x86-64 上，若实参位于 <code>rdi</code> 和 <code>rsi</code>，结果应写入 <code>rax</code>，则相应的函数体为 <code>mov(rax, rdi); add(rax, rsi); ret()</code>。</p>",
        "issues": []
      },
      {
        "key": "lib.interrupts",
        "title": "内核中断入口",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>独立 ELF 中断模块要求代码只使用通用寄存器。x86-64 上可在当前栈被中断的代码须禁用红区。传给处理函数的现场指针仅在本次调用期间有效。处理函数不得抛出异常或分配动态存储。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在 <code>std.system.x86_64.interrupt</code> 中，<code>install</code> 使用内核代码选择子 8 和 IST 索引零设置中断门。带错误码的重载适用于向量 8、10 至 14、17、21、29、30。另一重载把现场中的错误码槽置零。表在装载期间须保持地址不变。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>interrupt_table</code> 是指向 <code>idt_storage</code> 的视图。装载后，IDTR 保存该存储的地址。下例假设只会出现向量号为 32 的软件中断。内核须在装载前设置所有可能用到的门，修改生效中的门时须做好同步。</p><pre tabindex=\"0\"><code>import std.system.x86_64.interrupt\n\nvar storage: idt_storage = idt_storage()\nvar ticks: uint64 = 0\n\nnoalloc noexcept fun tick(frame: interrupt_frame*) {\n    ticks += 1\n}\n\nfun initialize() {\n    val idt = interrupt_table(&amp;storage)\n    unsafe idt.install(32, tick)\n    unsafe idt.load()\n}</code></pre><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>在 <code>std.system.aarch64.interrupt</code> 中，<code>install_vectors</code> 设置当前处理器的 EL1 向量基址。向量槽号除以四的商表示异常来源，余数依次选择同步异常、IRQ、FIQ 或 SError。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>内核可将尚未解决的同步硬件故障交给 <code>dispatch_fault</code>。x86-64 入口传入当前现场指针和实际 IDT 向量号。AArch64 入口只传入当前现场指针。此操作要求现场有效、栈完整且当前操作可以安全放弃。内核应先尝试按需分页等可恢复原指令执行的处理。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>仅当故障类别与受保护指令相符时，分发才更新返回地址和结果寄存器并返回 <code>true</code>。处理函数随后须立即返回。恢复代码按 <a href=\"?clause=except.handle\">[except.handle]</a> 传播故障，包括跨越同步 Jvav 调用的作用域清理。返回 <code>false</code> 时现场不变，内核继续处理。操作本身不安装中断入口，不进行动态分配，也不在处理函数内抛出异常。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>x86-64 支持内核态的除法错误、断点、无效操作码、错误码为零的一般保护故障、普通管理态数据缺页和对齐检查。AArch64 支持当前 EL1 的未定义指令、受陷的系统指令、断点，以及由地址大小、地址转换、访问标志、权限或对齐引起的数据中止。外部中断、不可屏蔽中断、双重故障、机器检查、SError 和 <code>fastfail()</code> 不参与分发。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>保护只覆盖具有恢复位置的指令。原生代码须保持栈和调用约定，未登记的外部代码由内核处理。该机制不回滚故障前已经完成的写入或设备操作。</p>",
        "issues": []
      },
      {
        "key": "lib.stack",
        "title": "操作数栈",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>JVM 或 MSIL 指令序列的操作数栈在入口处为空。控制路径汇合时，栈高度须相同，各位置的类型须相容。顺序执行至后续普通代码时，栈须为空。返回指令必须与函数的结果类型匹配。槽位操作数可以指名可见的绑定。写入须遵守该绑定的写权限。</p><pre tabindex=\"0\"><code>import std.intrinsic.jvm\n\nfun sum(a: int, b: int): int {\n    iload(a)\n    iload(b)\n    iadd()\n    ireturn()\n}</code></pre><p class=\"aside\"><b>示例</b> 两条加载指令各将一个整数压栈。加法以两数之和替换它们，返回指令将和弹出。相应的 MSIL 函数体为 <code>ldarg_0(); ldarg_1(); add(); ret()</code>。</p>",
        "issues": []
      },
      {
        "key": "lib.features",
        "title": "目标特性",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在机器描述内，<code>target.supports</code> 使用目标自身的 <code>cpu_feature</code> 查询翻译目标启用的特性。特性集合初始为空，与宿主处理器无关。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>在桌面平台，<code>std.system.hardware</code> 中的 <code>cpu.support</code> 查询当前宿主。两个枚举中同名的项可能描述相同的指令组，但二者的类型与序号独立。</p>",
        "issues": []
      },
      {
        "key": "lib.managed",
        "title": "托管指令索引（资料性）",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>左栏给出编码中的操作数布局，右栏列出采用该布局的助记符。短横线表示无编码操作数。索引覆盖 JVM 与 MSIL 指令表，不含保留操作码。表中另有操作码字节与栈效果。AArch64 与 x86-64 的原生汇编目录还包含 <a href=\"?clause=lib.arm\">[lib.arm]</a> 声明之外的参考条目。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "补充资料",
    "lead": "本节为资料性内容，记录编译器推导结果、另行提供的函数和实验性机器接口。",
    "clauses": [
      {
        "key": "lib.facts",
        "title": "编译器推导的签名",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>下列签名展示编译器对标量及整数格式化模块中普通函数的分析。显式说明符予以保留。其他事实包括候选值、谓词蕴含和长度，见 <a href=\"?clause=effect.inference\">[effect.inference]</a>。证明能力提高可以改变显示结果而不改变库契约。未显示某项不能据此断定其不成立。</p>",
        "issues": []
      },
      {
        "key": "lib.compat",
        "title": "无名命名空间源码",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>下列兼容源码须显式纳入。最小值、最大值及符号见 <a href=\"?clause=lib.numbers\">[lib.numbers]</a>。ASCII 操作见 <a href=\"?clause=lib.ascii\">[lib.ascii]</a>。<code>std_decimal_digit_text</code> 将 0 至 9 映射到对应的单字符十进制字符串，其他输入返回空字符串。</p>",
        "issues": []
      },
      {
        "key": "platform.library",
        "title": "十进制格式化",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>对于任一 <code>int</code> 值，<code>std_int_to_string</code> 返回由 ASCII 字节组成的十进制表示。当且仅当实参为负数时，数字前带有负号。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>零表示为 <code>\"0\"</code>。其他结果的首位数字均非零。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>调用</strong></th><th><strong>结果</strong></th></tr><tr><td><code>std_int_to_string(-2147483648)</code></td><td><code>\"-2147483648\"</code></td></tr><tr><td><code>std_int_to_string(0)</code></td><td><code>\"0\"</code></td></tr><tr><td><code>std_int_to_string(42)</code></td><td><code>\"42\"</code></td></tr></table></div>",
        "issues": []
      },
      {
        "key": "platform",
        "title": "饱和算术",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>std_int_saturating_add</code> 和 <code>std_int_saturating_sub</code> 分别返回两个实参的数学和与数学差，结果限制在 <code>int</code> 的取值范围内。若结果超出范围，则取较近的端点值。</p><p class=\"aside\"><b>示例</b> <code>std_int_saturating_add(2147483640, 10)</code> 返回 <code>2147483647</code>。</p>",
        "issues": []
      },
      {
        "key": "library.ascii",
        "title": "ASCII 数字",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>当且仅当编码值在 <code>0x30</code> 至 <code>0x39</code> 之间（含两端）时，<code>ascii_is_digit</code> 返回 <code>true</code>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>对于 ASCII 十六进制数字，<code>ascii_hex_value</code> 返回 0 至 15 之间的对应数值。大小写字母对应的数值相同。对于其他输入，函数返回 <code>-1</code>。</p><p class=\"aside\"><b>示例</b> 编码值 <code>0x41</code> 和 <code>0x61</code> 分别表示大写和小写的字母 A，二者对应的数值均为 10。</p>",
        "issues": []
      },
      {
        "key": "lib.machine",
        "title": "实验性机器模型",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>以下声明配合 <a href=\"?clause=arch.call\">[arch.call]</a> 所属提案。根架构提供收尾操作。寄存器机器提供寄存器组、栈槽及选择操作。栈机器读写局部槽并装入常量。寄存器切片按所列写入模式更新，操作枚举标识选择请求。</p>",
        "issues": []
      },
      {
        "key": "lib.arm",
        "title": "AArch64 描述与编码",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>裸映像入口用 <code>x16</code> 接收帧地址，用 <code>x30</code> 接收返回地址。原生变体对 Darwin、Linux、Windows 分别选择 Mach-O、ELF、COFF。整数和浮点参数类别分别分配寄存器。以下声明保留寄存器编码、分组及指令操作数方向。目标定义提供发射及重定位规则。</p>",
        "issues": []
      },
      {
        "key": "lib.samples",
        "title": "示例目标",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>另行提供的 <code>tiny8</code> 与 <code>stack32</code> 源码分别演示采用八位分量的寄存器机器和采用 32 位局部槽的栈机器。两者均不隐式导入。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "锁保留",
    "lead": "两次调用各自构造和析构锁凭证，调用线程仍可连续持锁。",
    "clauses": [
      {
        "key": "thread.lock.retention",
        "title": "锁保留",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>线程取得互斥锁的独占权时即获取该锁，放弃独占权时即释放该锁。锁保留也适用于用户定义的互斥锁，无须显式标注。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>实现可以将同一线程先后执行的释放和获取操作配对，让该线程在两次操作之间持续持锁。这称为<em>锁保留</em>。两次操作必须作用于同一把互斥锁，且处于该锁的同一生存期内。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>每次保留锁的执行都必须与程序允许的某次未保留锁的执行具有相同的可观察行为。在后者中，每一对操作之间都不得有其他获取该锁的操作。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>比较两次执行时，必须考虑失败、阻塞与终止行为（<a href=\"?issue=O24\">O24</a>）。锁保留必须维持同步语义，并遵守互斥锁对等待线程的公平性和进展所作的保证（<a href=\"?issue=O20\">O20</a>）。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>各个锁凭证的生存期保持不变（<a href=\"?clause=access.dtor\">[access.dtor]</a>）。构造、析构及其间各次求值的可观察副作用必须按规定的顺序发生。</p><pre tabindex=\"0\"><code>fun print(text: string) {\n    val guard = lock_guard(stdout.mutex)\n    stdout.write_unlocked(text)\n}\n\nfun greet() {\n    print(\"Hello, \")\n    print(\"world!\")\n}</code></pre><p class=\"aside\"><b>示例</b> 在上述暂定写法中，两个锁凭证在构造时获取同一把输出锁，在析构时释放它。假定允许调用线程立即重新获取该锁。调用线程可以连续持锁完成两次写入。若它在第一次写入后释放锁，其他线程就可能在两次调用之间写入。若析构函数在释放锁前递增计数器，无论是否保留锁，每次写入后都必须递增一次。</p><p class=\"aside\"><b>示例</b> 若第一次释放锁时必须将锁交给已在排队的线程，则调用线程不能成为下一个持锁者。此时不得保留锁。</p><p class=\"aside\"><b>注</b> 若两个临界区之间的调用始终不返回，就没有第二次获取操作与第一次释放操作配对。即使是 <code>pure</code> 函数也可能不返回（<a href=\"?clause=effect.checking\">[effect.checking]</a>）。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "状态转移",
    "lead": "状态转移描述对特定对象的更新。调用方能计算并保存一次转移，待日后再应用。",
    "clauses": [
      {
        "key": "trans.input",
        "title": "指定的根对象",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><em>根对象</em>提供状态转移的输入状态。计算转移时，为根对象的选定分量指定替换值，根对象本身保持不变。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>暂定写法对输入和结果均使用 <code>transition T</code>。如何在静态分析时区分二者，以及如何将根对象绑定到调用，尚未确定，见 <a href=\"?issue=O11\">O11</a>。</p><pre tabindex=\"0\"><code>pure fun advance(p: transition point, dt: int): transition point {\n    val next = p.velocity + p.acceleration * dt\n    return {\n        position = p.position + next * dt\n        velocity = next\n    }\n}</code></pre><p class=\"aside\"><b>示例</b> 假定四个标量字段相互独立，算术运算精确，根对象有效。函数 <code>advance</code> 先计算新速度，再用它计算新位置。显示颜色与运动无关。</p>",
        "issues": []
      },
      {
        "key": "trans.dependencies",
        "title": "读集与写集",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><em>读集</em>由计算时读取其输入值的分量组成。<em>写集</em>由结果中指定了替换值的分量组成。</p><p class=\"aside\"><b>示例</b> 当 <code>dt = 1</code> 且输入如下表所示时，<code>next</code> 的值为 5。在应用转移之前，位置和速度均保持其输入值。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>分量</strong></th><th><strong>读取值</strong></th><th><strong>替换值</strong></th><th><strong>应用后</strong></th></tr><tr><td>位置</td><td>10</td><td>15</td><td>15</td></tr><tr><td>速度</td><td>3</td><td>5</td><td>5</td></tr><tr><td>加速度</td><td>2</td><td>未指定</td><td>2</td></tr><tr><td>颜色</td><td>未读取</td><td>未指定</td><td>不变</td></tr></table></div>",
        "issues": []
      },
      {
        "key": "trans.apply",
        "title": "应用与权限",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>调用方必须有权修改与转移相容的目标。计算或传递转移不赋予该权限。</p><p class=\"aside\"><b>示例</b> <code>transition(point) = advance(point, 1)</code> 将结果应用于 <code>point</code>。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "状态转移的输入状态",
    "lead": "通过转移的根对象进行的所有读取都观察到同一逻辑状态。因此，交换两个字段无需显式引入临时变量。",
    "clauses": [
      {
        "key": "trans.old",
        "title": "输入状态",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>状态转移的<em>输入状态</em>是计算该转移所依据的指定根对象的逻辑状态。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>通过根对象进行的每次读取均观察到输入状态。为一个分量指定替换值不会改变后续读取所能取得的值。</p><pre tabindex=\"0\"><code>pure fun swap(value: transition pair): transition pair {\n    return {\n        a = value.b\n        b = value.a\n    }\n}</code></pre><p class=\"aside\"><b>示例</b> 对于输入 <i class=\"math\">(2,7)</i>，第一项替换为 <code>a</code> 指定值 7。第二项替换读取 <code>a</code> 的原值 2。将转移应用于输入状态得到 <i class=\"math\">(7,2)</i>。若在读取 <code>a</code> 前先存入 7，就会得到 <i class=\"math\">(7,7)</i>，违反输入状态规则。</p>",
        "issues": []
      },
      {
        "key": "trans.result",
        "title": "稀疏更新",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>设 <i class=\"math\">S<sub>0</sub></i> 为有效根对象的输入状态，<i class=\"math\">W</i> 为根据 <i class=\"math\">S<sub>0</sub></i> 计算出的从字段到替换值的有限映射。成功地将转移应用于 <i class=\"math\">S<sub>0</sub></i> 后，所得状态 <i class=\"math\">S<sub>1</sub></i> 对每个独立字段 <i class=\"math\">p</i> 满足下式。</p><pre>S₁[p] = W[p]      p ∈ dom(W)\nS₁[p] = S₀[p]     p ∉ dom(W)</pre><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>省略的分量保留其输入值。空映射保持所有字段的值不变。是否推进版本号见 <a href=\"?issue=O15\">O15</a>。</p><p class=\"aside\"><b>注</b> 嵌套路径、引用、设值器和别名还需进一步规定（<a href=\"?issue=O14\">O14</a>、<a href=\"?issue=O15\">O15</a>）。</p>",
        "issues": []
      },
      {
        "key": "trans.fusion",
        "title": "立即应用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>计算并立即应用转移，必须与先根据输入状态计算全部替换值、再应用这些替换值产生相同的结果。</p><p class=\"aside\"><b>示例</b> 即使调用方立即应用结果，<code>swap</code> 的两次读取也都使用原来的值对。其他线程能观察到哪些更新见 <a href=\"?issue=O20\">O20</a>。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "状态转移的组合",
    "lead": "保存转移即保留计算结果。其有效性可能取决于目标的身份和历史。",
    "clauses": [
      {
        "key": "trans.timing",
        "title": "计算与应用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>保存的转移包含根据先前输入状态计算得到的替换值。应用该转移不会重新计算这些值。延迟转移将计算推迟到请求结果时进行（<a href=\"?clause=defer.transition\">[defer.transition]</a>）。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>形式</strong></th><th><strong>初始操作</strong></th><th><strong>后续操作</strong></th></tr><tr><td>保存转移</td><td>计算并保存结果。</td><td>尝试应用已保存的结果。</td></tr><tr><td>立即应用</td><td>在一次操作中计算并应用结果。</td><td>不隐含后续的求值请求。</td></tr><tr><td>延迟转移</td><td>建立延迟计算。</td><td>请求结果，若有效则应用。</td></tr></table></div>",
        "issues": []
      },
      {
        "key": "trans.validity",
        "title": "目标的有效性",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>根对象的<em>沿革</em>由其身份和相关历史组成。仅凭字段值相等，无法确定两个根对象具有相同的沿革。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>哪些写入使转移失效、如何验证转移以及尝试应用过期转移会产生什么结果，尚未确定，见 <a href=\"?issue=O12\">O12</a>。</p><p class=\"aside\"><b>示例</b> 在位置为 10 时计算的转移将新位置指定为 15。随后的操作将点移至 30。从位置 30 重新计算将使用不同的输入。已保存的结果是否仍然有效，则是另一个问题。</p>",
        "issues": []
      },
      {
        "key": "trans.composition",
        "title": "合并与顺序组合",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><em>合并</em>将基于同一输入的结果组合起来。在<em>顺序组合</em>中，每一步的输出状态都是下一步的输入状态。如何解决冲突尚未确定，见 <a href=\"?issue=O13\">O13</a>。</p><p class=\"aside\"><b>示例</b> 设 <i class=\"math\">A</i> 将输入加一，<i class=\"math\">B</i> 将输入加倍。从同一输入 10 出发，<i class=\"math\">A</i> 和 <i class=\"math\">B</i> 为同一字段提出了互相冲突的值 11 和 20。先应用 <i class=\"math\">A</i> 再计算 <i class=\"math\">B</i> 得到 <i class=\"math\">10 → 11 → 22</i>。在得到 11 后应用先前保存的值 20，无法产生这一序列。</p><p class=\"aside\"><b>注</b> <strong>术语。</strong><em>merge</em> 和 <em>then</em> 分别指合并和顺序组合，不指定具体的库调用。<em>commit</em> 指应用转移。部分失败、回滚、重入和可见性尚待讨论，见 <a href=\"?issue=O15\">O15</a> 和 <a href=\"?issue=O20\">O20</a>。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "延迟求值",
    "lead": "创建延迟计算与请求其结果是两个不同的事件。二者发生的时机决定程序何时能观察到副作用。",
    "clauses": [
      {
        "key": "defer.general",
        "title": "创建与请求",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><em>创建</em>建立一项延迟计算。<em>请求</em>要求取得其结果。哪些工作在创建时完成，哪些留待请求时执行，以及何种操作触发请求，尚未确定，见 <a href=\"?issue=O17\">O17</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>副作用发生在执行相应操作的事件中。请求结果所产生的副作用计入发出请求的计算。</p><pre tabindex=\"0\"><code>val result: defer int = defer combine(first(), second())</code></pre><p class=\"aside\"><b>示例</b> 假设 <code>first()</code> 从流中读取数据。按下列两种拟议规则，程序消耗输入的时机不同。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>拟议规则</strong></th><th><strong>创建时</strong></th><th><strong>请求时</strong></th></tr><tr><td>捕获实参</td><td>对实参求值并保留所得的值。</td><td>用保留的值调用 <code>combine</code>。</td></tr><tr><td>延迟整个表达式</td><td>保留所需的环境。</td><td>对实参求值并调用 <code>combine</code>。</td></tr></table></div>",
        "issues": []
      },
      {
        "key": "defer.demand",
        "title": "重复请求",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>按早期提案，首次请求启动求值，后续请求复用成功求得的结果。是否采用该策略尚未确定，见 <a href=\"?issue=O16\">O16</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>重复请求策略必须处理递归请求、失败、取消和并发访问。失败后重试时，尚待执行的操作可能与首次尝试时不同。</p>",
        "issues": []
      },
      {
        "key": "defer.transition",
        "title": "延迟转移",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>延迟转移只能在引用或视图有效期间保留它。在哪些事件中选择根对象、确定输入状态和验证结果，尚未确定，见 <a href=\"?issue=O18\">O18</a>。</p><p class=\"aside\"><b>示例</b> 对于 <code>defer transition point</code>，若点在创建与请求之间移动，则创建时读取位置和请求时读取位置可能得到不同的结果。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "上下文形参",
    "lead": "上下文形参在函数接口中声明一项依赖。调用环境能隐式提供其值。",
    "clauses": [
      {
        "key": "context.general",
        "title": "上下文实参",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><em>提供方</em>为上下文形参提供有类型的实参。所提供的值是调用的输入，与显式实参以相同的方式影响结果。</p><pre tabindex=\"0\"><code>pure fun quote(units: int, rates: context rate_table): int {\n    return units * rates.unit_price\n}</code></pre><p class=\"aside\"><b>示例</b> 假定价目表不可变、单价为整数且运算不溢出。购买三件商品时，单价为 4 得到总价 12，单价为 5 得到总价 15。价目表是每次调用的输入，因此这两次调用都可能满足纯度要求。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>操作</strong></th><th><strong>必须保留的依赖</strong></th></tr><tr><td>内联调用</td><td>所提供的单价，以及取得单价所需的全部依赖。</td></tr><tr><td>缓存结果</td><td>相关单价和商品数量。</td></tr><tr><td>保留计算</td><td>提供方的生存期及其值的绑定时机。</td></tr></table></div>",
        "issues": []
      },
      {
        "key": "context.capability",
        "title": "解析与访问",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>上下文实参与显式实参遵循相同的访问限制和副作用规则。</p><p class=\"aside\"><b>示例</b> 为 <code>rates</code> 确定提供方并不赋予 <code>quote</code> 修改价目表或读取无关时钟的权限。</p>",
        "issues": []
      },
      {
        "key": "context.retained",
        "title": "绑定时机",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>提供方的查找、歧义处理、覆盖规则和被保留的上下文实参的绑定时机尚未确定，见 <a href=\"?issue=O19\">O19</a>。</p><p class=\"aside\"><b>示例</b> 周一创建一项延迟报价计算。周二，价格在首次请求前发生变动。周一捕获价目表和周二解析提供方可能得到不同的报价。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "值的表示",
    "lead": "普通形参的类型决定它所表示的值。无论采用哪种允许的表示方式，调用方和被调用方观察到的值都相同。",
    "clauses": [
      {
        "key": "repr.general",
        "title": "分量选择",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>若函数仅使用聚合值的一个独立分量，则可以只传递该分量。实参求值的可观察行为必须保持不变。</p><pre tabindex=\"0\"><code>pure fun horizontal(v: vector): int {\n    return v.x\n}\n\nval distance = horizontal(make_vector())</code></pre><p class=\"aside\"><b>示例</b> 假定 <code>vector</code> 的各字段相互独立。调用 <code>horizontal</code> 只需要 <code>x</code> 的值。若 <code>make_vector()</code> 会记录一个事件，则该事件仍必须发生。</p>",
        "issues": []
      },
      {
        "key": "repr.elision",
        "title": "省略",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>仅当省略未使用分量的计算能保留规定的副作用、失败、终止行为、数值结果和生存期时，才可以省略该计算（<a href=\"?issue=O24\">O24</a>）。</p><p class=\"aside\"><b>示例</b> 若未使用字段的初始化式执行输入操作，则实参求值仍必须消耗该输入。</p>",
        "issues": []
      },
      {
        "key": "implementation",
        "title": "接口处的表示",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>通过外部接口传递的值必须采用该接口规定的表示方式。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>状态转移的任何表示都必须保留根对象的身份、对输入状态的所有读取、指定的替换值和应用转移的时机。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "目标架构",
    "lead": "架构描述翻译目标所提供的存储和指令。本节采用提案中的暂定写法。",
    "clauses": [
      {
        "key": "arch.contract",
        "title": "架构契约",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>架构没有运行时实例。每个架构成员函数均隐含 <code>consteval</code>（<a href=\"?clause=expr.constant\">[expr.constant]</a>）。声明可以显式指定一次 <code>consteval</code>，其含义不变。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>契约声明不带函数体的成员签名。继承关系不得成环。派生架构继承基架构的存储和指令。具体目标必须实现继承的契约。对于运算成员，仅当该运算需要单独的指令序列时，才要求提供其实现（<a href=\"?clause=arch.selection\">[arch.selection]</a>）。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>重写成员必须指定 <code>override</code>，并匹配继承成员的返回类型和替换后的形参类型序列。带函数体的成员可以指定 <code>final</code> 禁止后续重写。其余成员默认允许重写。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>公共契约要求提供 <code>finish()</code>。寄存器架构还要求提供 <code>copy</code>、<code>load</code>、<code>store</code> 和 <code>materialize</code>，栈架构要求提供其中后三项。成员按顺序展开为目标指令。展开必须终止，并保持无关的活跃值不变。</p><pre tabindex=\"0\"><code>architecture tiny8 : register_architecture {\n    address_space program: ubitint(14)\n    address_space data: uint8\n    register r0: uint8 = 0\n    register r1: uint8 = 1\n    val general: register[] = { r0, r1 }\n    register flags: uint8\n    register carry = flags[0..&lt;1]\n}</code></pre><p class=\"aside\"><b>示例</b> 该节选省略了其余成员。<code>carry</code> 指定 <code>flags</code> 的最低位。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>目标可以用名为 <code>cpu_feature</code> 的枚举声明处理器特性。该枚举与定义地址空间的架构位于同一命名空间。派生架构沿用该枚举。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在架构成员或指令体中，表达式 <code>target.supports(f)</code> 的类型为 <code>bool</code>。实参必须具有该目标的 <code>cpu_feature</code> 类型。当且仅当翻译目标启用了该特性时，表达式的值为真。</p><p class=\"aside\"><b>示例</b> 若翻译目标为已启用 SVE 的 AArch64，即使翻译器运行在其他架构上，<code>target.supports(cpu_feature.sve)</code> 的值仍为真。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>在指令选择或编码期间，架构成员或指令体中的 <code>target.choose(n)</code> 每次求值都从 <i class=\"math\">0</i> 到 <i class=\"math\">n-1</i> 等概率选取一个 <code>int</code> 值。实参须为正的 <code>int</code> 值。查询目标属性或修补分支时不得对该表达式求值。每个候选实现都须保持被翻译操作的语义。</p>",
        "issues": []
      },
      {
        "key": "arch.register",
        "title": "寄存器存储",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>寄存器的大小可以固定或可变（<a href=\"?clause=arch.extent\">[arch.extent]</a>），声明时可指定编码。位片与父寄存器共享存储，若未另行指定，则继承父寄存器的编码。第零位为最低有效位。位片从下界起，至上界前一位止。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>架构中的 <code>val</code> 声明可以将编译期寄存器数组绑定到一个名字（<a href=\"?clause=expr.array\">[expr.array]</a>）。类型标注 <code>register[]</code> 可以省略。架构契约中的 <code>register[]</code> 形参在重写时由具体的寄存器数组名限定。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>架构成员和相应指令的函数体可以访问该架构声明或继承的寄存器数组。对于数组 <code>general</code>，<code>general.length</code> 表示元素个数。下标按初始化式中的元素顺序确定。<code>general[i].encoding</code> 在编译期给出所选寄存器的编码，类型为 <code>uint32</code>，不读取该寄存器的运行时值。</p><p class=\"aside\"><b>示例</b> 若 <code>general</code> 中第一个寄存器的编码为 7，则 <code>general[0].encoding</code> 的值为 7。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>数组名用于操作数声明时，该操作数只能选用数组中的寄存器。该数组不得为空。数组中各寄存器的形状和位宽必须相同，存储区域互不重叠，且各有不同的编码。不同数组中的寄存器可以共享存储区域。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>复制在寄存器间传递值。加载读取栈帧槽，存储写入栈帧槽。立即数装载将立即值写入寄存器。这些操作须保留宽整数分段运算所需的进位或借位。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a><code>register(m)</code> 为寄存器指定写入模式。实参 <code>m</code> 必须是 <code>std.intrinsic</code> 中枚举类型 <code>write_mode</code> 的常量表达式。省略实参时，写入模式为 <code>preserving</code>。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>除 <code>preserving</code> 外，其余模式只适用于从直接父寄存器第 0 位开始的位片。写入位片时，直接父寄存器中高于该位片的各位按下表确定。写入不会触发父寄存器自身的写入模式。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>枚举成员</strong></th><th><strong>写入后的高位</strong></th></tr><tr><td><code>preserving</code></td><td>保持原值。</td></tr><tr><td><code>zero_extending</code></td><td>各位均为零。</td></tr><tr><td><code>sign_extending</code></td><td>各位均等于写入值的最高位。</td></tr><tr><td><code>undefined_upper</code></td><td>各位的值未定义。</td></tr></table></div><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>指令可以用 <code>out(m)</code> 或 <code>inout(m)</code> 覆盖寄存器的写入模式。该模式必须适用于数组中的每个寄存器。写入须保持同一数组中其他寄存器的所有位不变，并保留其他所有活跃值，包括与所写寄存器共享存储的活跃值。</p><pre tabindex=\"0\"><code>register wide: uint64 = 0\nregister(write_mode.zero_extending) low = wide[0..&lt;32]\nregister byte = low[0..&lt;8]</code></pre><p class=\"aside\"><b>示例</b> 设 <code>wide</code> 的初值为 <code>0x123456789abcdef0</code>。向 <code>byte</code> 写入零后，<code>wide</code> 的值为 <code>0x123456789abcde00</code>。再向 <code>low</code> 写入 1 后，<code>wide</code> 的值为 1。</p>",
        "issues": []
      },
      {
        "key": "arch.instruction",
        "title": "指令与编码",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>同一目标可以重载指令名。各重载的操作数类型序列必须互不相同。<code>in</code> 操作数提供值，<code>out</code> 操作数接收值，<code>inout</code> 操作数在同一位置提供并接收值。标有 <code>early</code> 的输出可在读完全部输入前写入（<a href=\"?clause=arch.constraints\">[arch.constraints]</a>）。</p><pre tabindex=\"0\"><code>instruction(tiny8) adc(inout dst: general, in src: general) {\n    read(carry)\n    emit&lt;ubitint(14)&gt;(0x1800 | (dst.encoding &lt;&lt; 2) | src.encoding)\n    invalidate(carry)\n}</code></pre><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>每次执行 <code>emit&lt;T&gt;(x)</code>，先对 <code>x</code> 求值一次，再按执行顺序追加一个程序字。<code>T</code> 必须是与程序字等宽的无符号整数类型，且能表示 <code>x</code> 的整数值。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>在直接拼接字段的编码中，左移指定字段在程序字中的起始位。各字段不得重叠，不得占用固定为一的位，且须覆盖各操作数编码的全部位。普通计算表达式的移位遵循 <a href=\"?clause=expr.bits\">[expr.bits]</a>。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>read</code> 要求进入指令时指定状态可用。<code>invalidate</code> 使该状态的旧值失效。这些命令描述隐式操作数，不产生程序字。</p>",
        "issues": []
      },
      {
        "key": "arch.stack",
        "title": "操作数栈",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>栈架构规定最大栈深度和局部槽数量。加载将局部值压栈，存储将栈顶值弹出并写入局部槽，立即数装载将立即值压栈。二元运算先取出右操作数，最后留下一个结果。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>pop(T)</code> 和 <code>push(T)</code> 描述栈变化，不产生指令。每次弹出都要求栈顶有指定类型的值。栈深度限制适用于成员执行的中间状态和成员边界。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>每个成员对栈的净影响必须符合其契约。入口处操作数栈为空。<code>finish</code> 消耗返回值。</p><pre tabindex=\"0\"><code>instruction(stack32) sub() {\n    pop(uint32)\n    pop(uint32)\n    emit&lt;uint8&gt;(0x11)\n    push(uint32)\n}</code></pre><p class=\"aside\"><b>示例</b> 若栈顶两个值从下至上为 7 和 2，减法先弹出 2，再弹出 7，最后压入 5。</p>",
        "issues": []
      },
      {
        "key": "arch.expansion",
        "title": "架构成员与指令的展开",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>架构成员和指令的函数体使用普通的表达式与语句。每次展开都必须在翻译期间完成。局部绑定、分支、循环、返回和函数调用遵循常量求值规则（<a href=\"?clause=expr.constant\">[expr.constant]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>只有架构成员和指令可以调用目标架构的成员。调用时选用最终重写的定义，成员可以返回值。展开期间，指令调用的类型为 <code>void</code>。普通函数中的指令调用遵循 <a href=\"?clause=arch.call\">[arch.call]</a>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>形参是只读的。指令选择先于寄存器分配（<a href=\"?clause=arch.selection\">[arch.selection]</a>）。指令体以及以寄存器或帧槽为形参的成员在相应位置确定后执行。<code>r.encoding</code> 给出所分配寄存器的无符号编码。求值不得读取目标程序运行时的寄存器或内存内容。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>只有指令体和架构成员可以执行 <code>emit</code>，且仅限于编码期间。未执行的分支不产生程序字。每次迭代和嵌套调用所产生的程序字均保留其执行顺序。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>指令在其函数体最外层声明寄存器约束、隐式操作数、内存访问和栈变化。每次调用指令时，这些声明均适用，与编码期间执行的分支无关。</p><pre tabindex=\"0\"><code>instruction(stack32) constant(in value: uint32) {\n    emit&lt;uint8&gt;(0x03)\n    for (var i = 0; i &lt; 4; i += 1) {\n        val byte = (value &gt;&gt; (8 * i)) as uint8\n        emit&lt;uint8&gt;(byte)\n    }\n    push(uint32)\n}</code></pre><p class=\"aside\"><b>示例</b> 若实参为 <code>0x12345678</code>，展开产生的字节依次为 <code>03 78 56 34 12</code>。循环在翻译期间执行。</p>",
        "issues": []
      },
      {
        "key": "arch.aggregate",
        "title": "复合操作数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>架构内的 <code>struct</code> 声明引入一个在展开期间使用的独立类型。该架构及其派生架构的成员和指令均可使用此类型名。派生架构不得重新声明该类型。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>每个字段必须显式指定 <code>val</code> 或 <code>var</code>，二者只能选其一。字段名在同一结构体中必须唯一。字段可以保存标量值、枚举值或指定数组中的寄存器。寄存器字段标识寄存器本身，与其运行时内容无关。</p><pre tabindex=\"0\"><code>struct memory_operand {\n    val base: general64\n    val index: general64\n    val scale: uint8\n    var displacement: int32\n}\n\nfun base_encoding(address: memory_operand): uint32 {\n    return address.base.encoding\n}</code></pre><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>调用结构体名在编译期构造一个值。实参与字段按声明顺序一一对应。每个实参必须能转换为相应字段的类型。寄存器实参必须属于指定的数组。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>表达式 <code>x.name</code> 选取 <code>x</code> 中名为 <code>name</code> 的字段。给字段赋值时，<code>x</code> 必须是局部 <code>var</code> 绑定，该字段也必须以 <code>var</code> 声明。通过形参或 <code>val</code> 绑定只能读取字段。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>初始化、赋值和传递实参时，逐个复制字段的值。修改一个副本不影响其他副本。</p><pre tabindex=\"0\"><code>var address = memory_operand(base, index, 8, 0)\nval saved = address\naddress.displacement += 8\nassert(saved.displacement == 0)\nassert(base_encoding(address) == base.encoding)</code></pre><p class=\"aside\"><b>示例</b> 假定指令的操作数 <code>base</code> 和 <code>index</code> 均来自 <code>general64</code>。赋值后，<code>address</code> 的位移量变为 8。两个副本仍标识同一个基址寄存器。</p>",
        "issues": []
      },
      {
        "key": "arch.selection",
        "title": "指令选择",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>寄存器架构可以重写二元运算对应的成员，为该运算选择指令。该成员的三个形参均为 <code>operand</code> 类型，依次表示结果位置、左输入和右输入。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>operand</code> 在寄存器分配之前描述输入值或结果位置。该类型没有 <code>encoding</code> 成员。含 <code>operand</code> 形参的成员不得执行 <code>emit</code>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>bool</code> 类型的表达式 <code>x.is_constant</code> 表示 <code>x</code> 是否为整数常量。其值为真时，<code>x.constant</code> 给出当前数据分量的位模式，高位补零至 <code>uint64</code>。否则，对 <code>x.constant</code> 求值失败。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>表达式 <code>x.operation</code> 的类型为 <code>std.intrinsic</code> 中的枚举类型 <code>operation</code>。其值表示产生 <code>x</code> 的二元运算。<code>x.left</code> 和 <code>x.right</code> 分别表示该运算的两个输入，类型均为 <code>operand</code>。若没有可见的二元运算，<code>x.operation</code> 为 <code>operation.none</code>，对任一输入求值均失败。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>在重载解析中，<code>operand</code> 隐式匹配与其分量等宽的寄存器形参（<a href=\"?clause=arch.width\">[arch.width]</a>）。形参指定可选寄存器的数组。表达式 <code>x.use_register(low)</code> 将匹配限定为数组 <code>low</code>。表达式 <code>x.use_register(r0)</code> 要求本次使用寄存器 <code>r0</code>。该寄存器必须属于形参指定的数组。<code>operand</code> 不能隐式转换为立即数。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在成员函数体内，若同名指令能匹配调用，则优先于该成员自身。若没有唯一的最佳匹配，则调用非良构。</p><pre tabindex=\"0\"><code>override fun add(destination: operand, left: operand, right: operand) {\n    if (right.is_constant &amp;&amp; right.constant &lt;= 4095) {\n        add(destination, left, right.constant as ubitint(12))\n        return\n    }\n    add(destination, left, right)\n}</code></pre><p class=\"aside\"><b>示例</b> 设 <code>a</code> 是类型为 <code>uint64</code> 的运行时值，两条 <code>add</code> 指令只有最后一个形参不同。对于 <code>a + 7</code>，显式转换选中 <code>ubitint(12)</code> 立即数形式。对于 <code>a + 4097</code>，末尾的调用请求寄存器。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>指令选择期间的每个指令调用确定所选指令、实参及其访问方式。指令体在寄存器分配后执行。所选指令保持调用顺序。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>成员返回时，所选指令序列必须包含对结果位置的写入。首次访问该位置时必须使用 <code>out</code> 操作数。输入不得用作 <code>out</code> 或 <code>inout</code> 操作数。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>合并运算时，必须保留各运算结果的其他所有用途。</p><p class=\"aside\"><b>示例</b> 对于 <code>a + (b &lt;&lt; 3)</code>，成员可以检查 <code>right.operation == operation.shift_left</code>，选用一条带移位的加法指令。其他使用 <code>b &lt;&lt; 3</code> 的表达式仍须取得移位后的值。</p>",
        "issues": []
      },
      {
        "key": "arch.width",
        "title": "存储位宽与整数转换",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>在寄存器架构中，<code>address_space data: T</code> 规定一个可寻址数据单元与 <code>T</code> 等宽。栈帧槽默认与数据单元等宽。声明 <code>address_space stack: U</code> 时，每个栈帧槽与 <code>U</code> 等宽。寄存器位宽独立于这两项声明。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>一个整数可由一个或多个分量组成，每个分量可存入一个寄存器。重写 <code>copy</code> 时，两个形参须指定同一个寄存器数组。数组中寄存器的位宽确定一种受支持的分量位宽。该数组必须包含至少两个寄存器。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>对每种受支持的位宽，目标的 <code>copy</code>、<code>load</code>、<code>store</code> 和 <code>materialize</code> 必须各有唯一的实现。四个成员须指定同一寄存器数组。该位宽的寄存器从此数组中分配。其他数组可以限定个别操作数。在 <code>materialize</code> 中，<code>data_type</code> 替换为该位宽的无符号整数类型。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>若限定操作数的数组中的每个寄存器都属于形参指定的数组，则该操作数与该形参匹配。指定同一数组的匹配优先。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>栈帧槽位宽为 <i class=\"math\">S</i> 时，<i class=\"math\">W</i> 位分量占用连续的 <i class=\"math\">⌈ W/S ⌉</i> 个完整栈帧槽。<code>stack_slot</code> 实参指定其中的首个槽。</p><p class=\"aside\"><b>示例</b> 若声明 <code>address_space data: uint8</code> 和 <code>address_space stack: uint64</code>，则每个栈帧槽跨八个数据单元。32 位分量和 64 位分量各占一个槽。若省略后一项声明，则两者分别占四个槽和八个槽。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>对于操作数 <code>x</code>，<code>x.bit_width</code> 的类型为 <code>int</code>，表示当前分量的位数。<code>bool</code> 类型的表达式 <code>x.is_signed</code> 表示该分量所属的原整数类型是否有符号。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>架构可以重写 <code>convert</code>，为不同位宽之间的整数转换选择指令。只有结果位置可写。缩窄转换保留低位。拓宽转换对有符号源操作数作符号扩展，对无符号源操作数作零扩展（<a href=\"?clause=expr.cast\">[expr.cast]</a>）。同位宽的有符号整数与无符号整数之间的转换无需指令。</p><pre tabindex=\"0\"><code>override fun convert(destination: operand, source: operand) {\n    if (destination.bit_width &lt; source.bit_width) truncate(destination, source)\n    else if (source.is_signed) sign_extend(destination, source)\n    else zero_extend(destination, source)\n}</code></pre><p class=\"aside\"><b>示例</b> 假定目标为 32 位和 64 位寄存器提供了上述三条指令。将位模式为 <code>0xffffffff</code> 的值拓宽至 <code>uint64</code> 时，若源类型为 <code>int32</code>，则结果为 <code>0xffffffffffffffff</code>。若源类型为 <code>uint32</code>，则结果为 <code>0x00000000ffffffff</code>。</p>",
        "issues": []
      },
      {
        "key": "arch.call",
        "title": "普通函数中的指令调用",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>本条适用于以 Jvav 值为实参的调用。指令语句见 <a href=\"?clause=lib.assembly\">[lib.assembly]</a>。若函数名查找未找到声明且未产生歧义，普通函数可以按名称调用可见的指令。所选目标必须提供该指令。其操作数只限寄存器和立即数，且不得声明操作数栈的变化。调用在运行时执行。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>实参按声明顺序与操作数对应，跳过所有 <code>temporary</code> 操作数。寄存器实参必须是与寄存器等宽的整数。立即数操作数必须声明为 <code>in</code>，其实参必须是所声明的无符号类型能表示的整数常量。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>若恰有一个 <code>out</code> 操作数，调用方可以省略该实参，以其输出值作为调用结果。若首个 <code>in</code> 或 <code>inout</code> 寄存器实参与输出等宽，结果类型与该实参相同。否则结果为与输出等宽的无符号整数。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>显式给出全部输出的调用具有 <code>void</code> 类型。每个 <code>inout</code> 实参和显式给出的 <code>out</code> 实参必须分别指称不同的可写 <code>var</code> 绑定。若有多个 <code>out</code> 操作数，调用方必须全部给出。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>每个输入只求值一次。所有输入均读取指令写入结果前的值，包括 <code>inout</code> 操作数的输入。调用同时更新所有输出变量。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>在匹配的指令形式中，总代价最低的形式必须唯一。将常量转换为立即数类型的代价为一，将常量传给 <code>in</code> 寄存器的代价为二，其余匹配的代价为零。没有匹配形式的调用非良构。</p><pre tabindex=\"0\"><code>import std.intrinsic.aarch64\n\nfun sum_pair(base: uint64): uint64 {\n    var cursor = base\n    var first: uint64 = 0\n    var second: uint64 = 0\n    ldp_post(first, second, cursor)\n    return add(first, second)\n}</code></pre><p class=\"aside\"><b>示例</b> 假定 <code>base</code> 指向两个可读的 64 位字。加载指令把这两个字分别写入两个输出变量，并将 <code>cursor</code> 后移 16 字节。<code>add</code> 调用省略了唯一的输出，返回一个 <code>uint64</code> 值。</p>",
        "issues": []
      },
      {
        "key": "arch.constraints",
        "title": "寄存器约束与隐式状态",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>若两个寄存器共享存储，或写入其中一个可能改变另一个，则二者冲突（<a href=\"?clause=arch.register\">[arch.register]</a>）。寄存器分配必须同时满足一次调用的全部约束。不存在可行分配的调用非良构。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>输入提供相同的值时，可以共用一个寄存器。各输出所占用的寄存器之间不得冲突。普通输出可以在输入寄存器最后一次被读取后复用它。<code>inout</code> 操作数在同一寄存器上读写。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>只有 <code>out</code> 或 <code>inout</code> 寄存器操作数可以指定 <code>early</code>。该操作数所占的寄存器不得与其他操作数的输入寄存器冲突，即使两个输入提供相同的值。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>temporary</code> 操作数在整条指令执行期间独占一个寄存器。调用方无需传入实参，也不从该操作数取得结果。该寄存器不得与其他操作数所占的寄存器冲突，包括其他临时寄存器。临时寄存器所在的数组无需提供 <code>copy</code> 操作。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>命令 <code>distinct(a, b)</code> 要求 <code>a</code> 和 <code>b</code> 是两个不同的寄存器操作数，且所分配的寄存器互不冲突。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>命令 <code>consecutive(a, b, k)</code> 还要求两个操作数指定同一个数组。<code>a</code> 的寄存器编码必须是 <code>k</code> 的倍数，<code>b</code> 的寄存器编码必须恰好比它大一，不得回绕。可选的对齐参数 <code>k</code> 必须是二的非负整数次幂，默认值为一。</p><pre tabindex=\"0\"><code>consecutive(expected_low, expected_high, 2)\ndistinct(expected_low, base)\ndistinct(expected_high, base)</code></pre><p class=\"aside\"><b>示例</b> 这对寄存器可以依次采用编码 6 和 7。编码 7 和 8 不满足对齐要求，即使这两个寄存器在数组中相邻。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>每个 <code>read(r)</code> 或 <code>invalidate(r)</code> 都指称一个为隐式状态保留的寄存器。其存储与写入范围不得与分配给操作数的寄存器或临时寄存器冲突。每条指令对同一寄存器至多各声明一次这两个命令。同时声明两者表示指令依赖旧值且可能修改该值。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>若指令可以改变 <code>r</code>，直接调用指令读取 <code>r</code> 时，同一连续指令调用序列中必须已有一次调用声明了 <code>invalidate(r)</code>。分支或其间的普通操作会结束该序列。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>使用进位或借位的分量必须读取前一分量产生的状态，并为后一分量更新该状态。其间执行的操作必须保持这一依赖关系。</p>",
        "issues": []
      },
      {
        "key": "arch.extent",
        "title": "可变大小的寄存器与内存访问",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>寄存器声明中的无符号整数类型指定固定位宽。<code>scalable(N)</code> 和 <code>matrix(N)</code> 均指定最小向量宽度为 <code>N</code> 位。两种形式中的 <code>N</code> 都必须是八的正整数倍。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a><code>scalable(N)</code> 寄存器的运行时位宽为 <code>N</code> 乘以目标当前的向量伸缩倍数。伸缩倍数为正整数。位片的宽度固定，范围必须完全落在父寄存器的最小位宽内。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>matrix(N)</code> 寄存器占用整个矩阵。目标根据当前向量长度确定矩阵的各维大小。矩阵寄存器不得切片。<a href=\"?clause=arch.width\">[arch.width]</a> 中确定分量位宽的数组只能包含固定位宽的寄存器。</p><pre tabindex=\"0\"><code>register z0: scalable(128) = 0\nregister v0 = z0[0..&lt;128]\nregister d0 = v0[0..&lt;64]\nregister p0: scalable(16) = 0\nregister za: matrix(128) = 0</code></pre><p class=\"aside\"><b>示例</b> 伸缩倍数为二时，<code>z0</code> 的位宽为 256，谓词寄存器 <code>p0</code> 的位宽为 32。<code>z0</code>、<code>v0</code> 和 <code>d0</code> 的低 64 位指称同一片存储。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>命令 <code>memory_read(base, n, a)</code> 和 <code>memory_write(base, n, a)</code> 分别声明通过给定基址寄存器进行的读取和写入。基址必须是 <code>in</code> 或 <code>inout</code> 寄存器操作数。有效地址由指令确定。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>访问大小 <code>n</code> 表示正整数字节数。<code>scalable(n)</code> 表示将该字节数乘以当前向量伸缩倍数。有效地址必须按 <code>a</code> 字节对齐。可选的对齐参数必须是二的非负整数次幂，默认按一字节对齐。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>指令可以同时声明通过同一个基址读取和写入。仅凭这两项声明不保证原子性，也不构成内存屏障。</p><pre tabindex=\"0\"><code>memory_read(left, scalable(16))\nmemory_read(right, scalable(16))\nmemory_write(destination, scalable(16))</code></pre><p class=\"aside\"><b>示例</b> 伸缩倍数为二时，这三次访问各涉及 32 字节。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>对于存放在连续栈帧槽中的数组，<code>load_element(dst, index, first, count, bits)</code> 读取指定下标处的元素。前两个实参为寄存器编码，其余实参依次指定首个槽、元素个数和元素位宽。若下标超出 <i class=\"math\">[0,<i>count</i>)</i>，则必须在访问前触发陷阱。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>成员 <code>fence(order)</code> 和 <code>dynamic_fence(order)</code> 实现 <a href=\"?clause=atomics.fences\">[atomics.fences]</a> 规定的内存顺序。前者接受常量内存顺序的枚举序号，后者接受运行时保存该序号的寄存器。常量宽松顺序无需生成指令。</p>",
        "issues": []
      },
      {
        "key": "arch.branch",
        "title": "分支与活跃值",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>分支在同一次函数调用内转移控制。其目标位置必须符合选择、迭代和跳转语句的语义（<a href=\"?clause=stmt.selection\">[stmt.selection]</a>、<a href=\"?clause=stmt.iteration\">[stmt.iteration]</a>、<a href=\"?clause=stmt.jump\">[stmt.jump]</a>）。条件分支每次执行时只对条件求值一次。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>成员 <code>jump(displacement)</code> 无条件转移控制。成员 <code>jump_if_zero(condition, displacement)</code> 在条件寄存器中的值为零时转移控制，否则从分支序列之后继续执行。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>位移量按字节计算，起点为分支序列的首字节，终点为目标位置。<code>uint32</code> 实参保存该位移量作为 32 位有符号整数的补码表示。跳转目标位于分支之前时，位移量为负。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>目标位置确定后，分支编码的长度必须保持不变。位移量必须满足所选编码的范围和对齐要求。违反任一要求的分支非良构。</p><p class=\"aside\"><b>示例</b> 从字节偏移 48 跳到字节偏移 36 的位移量为 <i class=\"math\">-12</i>，对应的实参为 <code>0xfffffff4</code>。若编码以四字节的字为单位，则有符号位移字段表示 <i class=\"math\">-3</i>。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>多条路径汇合时，每个活跃值均取自实际经过的路径。将这些值移至目标位置时，必须保留每个源值直至其最后一次使用。控制回到循环条件时也适用此规则。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>若两个候选值均已就绪，<code>select(destination, condition, yes, no)</code> 可以省去分支。条件为真时写入 <code>yes</code>，否则写入 <code>no</code>。选择操作必须保留所选路径上的副作用与陷阱，且不得引入另一条路径上的副作用或陷阱。</p><pre tabindex=\"0\"><code>fun exchange(count: int32, x: int64, y: int64): int64 {\n    var a = x\n    var b = y\n    for (var i = 0; i &lt; count; i += 1) {\n        val saved = a\n        a = b\n        b = saved\n    }\n    return a - b\n}</code></pre><p class=\"aside\"><b>示例</b> 在 <code>exchange(1, 3, 8)</code> 中，再次检查循环条件时 <code>a</code> 为 8，<code>b</code> 为 3。函数返回 5。若迭代两次，函数返回 <i class=\"math\">-5</i>。</p>",
        "issues": []
      },
      {
        "key": "arch.abi",
        "title": "实参位置与调用帧",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>寄存器架构可以为形参数量固定的函数定义应用程序二进制接口（ABI）。每个形参的类型为 <code>double</code> 或 32 位、64 位整数类型。调用方与被调用方对每个实参和返回值的位置、位宽及表示必须约定一致（<a href=\"?clause=platform.abi\">[platform.abi]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>ABI 按形参顺序对运行时实参分类。整数实参和浮点实参分别从零开始编号。类别标记 <code>floating</code> 对整数为零，对 <code>double</code> 为一。<code>bits</code> 表示形参类型的位宽。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>若序号小于 <code>argument_register_count(floating)</code>，则该序号指定这一类中的实参寄存器。其余实参依形参顺序放在栈上，起始位置相对于调用时调用方的栈指针偏移零字节。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>对每个栈上传递的实参，将下一个空闲偏移量向上对齐至 <code>argument_alignment(bits)</code>，再从该位置预留 <code>argument_size(bits)</code> 字节。预留的空间必须容纳整个实参。最终大小向上对齐至 <code>stack_alignment()</code>。对齐值均以字节计，且必须为二的非负整数次幂。</p><p class=\"aside\"><b>示例</b> 假定每类各有八个实参寄存器。传入八个整数后，再传入的 <code>double</code> 仍使用第一个浮点寄存器。若随后的两个实参均为 32 位整数，大小和对齐值均为四字节，则它们在栈上的偏移量分别为 0 和 4。若栈按 16 字节对齐，此次调用需要 16 字节。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>每次调用都有独立的帧。成员 <code>begin_frame(slots, outgoing_bytes)</code> 为所需数量的帧槽（<a href=\"?clause=arch.width\">[arch.width]</a>）和本函数各次调用中最大的传出实参区预留空间。后者以字节计。两个区域不得重叠。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>成员 <code>receive_parameter</code> 将传入的实参移至帧槽，成员 <code>pass_argument</code> 将帧槽中的值移至传出位置。两者按下表顺序接收实参。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>实参</strong></th><th><strong>含义</strong></th></tr><tr><td><code>slot</code></td><td>值所占的首个帧槽，类型为 <code>stack_slot</code>。</td></tr><tr><td><code>position</code></td><td>该类实参中从零开始的序号。</td></tr><tr><td><code>bits</code></td><td>实参的位宽。</td></tr><tr><td><code>stack_offset</code></td><td>栈上传递时以字节计的偏移量，寄存器传递时为零。</td></tr><tr><td><code>floating</code></td><td>类别标记。</td></tr></table></div><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>除帧槽外，该 ABI 各成员的实参和查询结果均为 <code>uint32</code> 类型。查询不得产生程序字。</p>",
        "issues": []
      },
      {
        "key": "arch.linkage",
        "title": "调用、返回与重定位",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>按 <a href=\"?clause=arch.abi\">[arch.abi]</a> 进行调用时，放置一个实参必须保留其余实参尚需使用的值。调用方必须保留调用后仍然活跃的值，包括存放在被调用方可以改写的寄存器中的值。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>实参全部就位后，直接调用通过 <code>invoke()</code> 将控制转移给被调用方。对于间接调用（<a href=\"?clause=expr.indirect\">[expr.indirect]</a>），调用方在实参求值前保存目标地址。成员 <code>invoke_indirect(slot)</code> 从指定帧槽读取该地址。地址为空时终止执行，否则以已经就位的实参调用目标函数。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>被调用方正常返回后，<code>resume_frame(outgoing_bytes)</code> 恢复对调用方帧的访问并保留返回值。每次递归调用都有独立的返回位置和活跃值。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>成员 <code>return_value(slot, bits, floating)</code> 将结果从被调用方的帧移至约定的返回位置。成员 <code>call_result(slot, bits, floating)</code> 将调用方需要的结果从该位置移入调用方的帧。<code>void</code> 调用无需这两次传递。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>每次正常退出时，<code>end_frame()</code> 恢复栈指针和被调用方须保留的寄存器，再将控制交还调用方。无论是显式执行 <code>return</code>，还是执行到 <code>void</code> 函数末尾，均适用此规则。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>对于可重定位代码，<code>object_format()</code> 和 <code>machine_id()</code> 分别标识目标格式和目标机器。成员 <code>call_relocation()</code> 指定如何将 <code>invoke()</code> 所产生序列起点处的引用绑定到被调用方的符号。该引用指向函数入口，附加值为零。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>对本地定义的调用必须解析到该定义，递归调用亦然。外部引用采用声明的链接名（<a href=\"?clause=platform.abi\">[platform.abi]</a>）。引用解析必须保持调用约定和调用的返回位置不变。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>分两步形成外部函数地址时，<code>external_page_relocation()</code> 和 <code>external_offset_relocation()</code> 分别指定两步使用的重定位。依次执行 <code>address_page(d)</code> 和 <code>external_address_offset(d)</code> 后，寄存器 <code>d</code> 中必须存有可调用的函数地址。</p><pre tabindex=\"0\"><code>extern \"\" fun report(value: int64): int64\n\nfun calculate(a: int32, b: int64): int64 {\n    var result = b\n    for (var i = 0; i &lt; a; i += 1) {\n        result += i\n    }\n    return report(result)\n}</code></pre><p class=\"aside\"><b>示例</b> 调用 <code>calculate(4, 10)</code> 时，实参 16 传给外部定义的 <code>report</code>。该函数的返回值即为 <code>calculate</code> 的结果。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "声明语法",
    "lead": "引号内的字符串表示词法单元。方括号括起可选项，花括号表示重复，竖线分隔各备选项。",
    "clauses": [
      {
        "key": "grammar",
        "title": "编译单元与声明",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>符号 <code>name</code> 表示标识符。名字查找见 <a href=\"?clause=basic.import\">[basic.import]</a>。</p><pre tabindex=\"0\"><code>unit       = { \";\" } [ [ primitive ] \"namespace\" path { \";\" } ]\n             { ( \"import\" importSpec | link ) { \";\" } }\n             { global | action | \";\" }\nimportSpec = path | \"C\" string [ link ] | \"cpp\" ( string | \"&lt;\" headerName \"&gt;\" )\nlink       = \"link\" string\npath       = name { \".\" name }\nprimitive  = \"[\" \"primitive\" [ \"(\" \")\" ] \"]\"\nglobal     = { group } [ visibility ] ( function | enum | record\n                                      | annotationDecl | interfaceDecl )\n           | { group } [ \"private\" ] binding\n           | [ visibility ] ( named | conceptDecl )\n           | external\ngroup      = \"[\" annotation { \",\" annotation } \"]\"\nannotation = path [ \"(\" [ arguments ] \")\" ]\nannotationDecl = \"annotation\" \"struct\" name primaryCtor\nenum       = \"enum\" name [ patterns ] \"{\" variant { \",\" variant } [ \",\" ] \"}\"\nvariant    = name [ \"(\" payload \")\" ] [ \"{\" { method | \";\" } \"}\" ]\npayload    = type | fieldParam { \",\" fieldParam } [ \",\" ]\nfieldParam = name typeClause\nvisibility = \"public\" | \"private\"\nfunction   = { specifier } ( header | opHeader ) [ constraint ] { contract }\n             definition\ndefinition = block | \"=\" ( expression | \"default\" )\nspecifier  = inlining | \"pure\" | \"noexcept\" | \"constexpr\" | \"consteval\"\n           | \"noalloc\" | \"isolated\" | \"noreturn\" | \"nodiscard\" | \"unsafe\"\n           | \"constant_time\" | \"naked\" | \"async\"\ninlining   = \"inline\" | \"forceinline\"</code></pre><pre tabindex=\"0\"><code>external   = \"extern\" string [ \"import\" string ]\n             ( decl | \"{\" { decl | \";\" } \"}\" )\n           | \"extern\" string \"dynamic\" \"import\" [ \"?\" ] string\n             ( dynDecl | \"{\" { dynDecl | \";\" } \"}\" )\ndynDecl    = decl [ \"else\" ( path | block ) ]\ndecl       = { group } { inlining | \"noexcept\" | \"nodiscard\" | \"unsafe\" } header\n             { precondition | resultSource }\nheader     = \"fun\" [ receiver \".\" ] name [ patterns ]\n             \"(\" [ parameters [ \",\" \"...\" ] ] \")\" [ resultType ]\nresultType = \":\" [ reference ] type\nreference  = [ \"mut\" ] \"ref\"\nreceiver   = path [ templateArgs ]\npatterns   = \"&lt;\" pattern { \",\" pattern } \"&gt;\"\npattern    = \"val\" name typeClause [ \"...\" ]\n           | ( name typeClause | type ) [ \"...\" ] | literal\n           | name \"&lt;\" classParam { \",\" classParam } \"&gt;\"\nclassParam = \"class\" [ name ]\nliteral    = [ \"-\" ] ( integer | floating ) | character | string\n           | \"true\" | \"false\" | \"null\"</code></pre><pre tabindex=\"0\"><code>type       = ( baseType | pointerType ) { suffix } [ extent [ \"?\" { suffix } ] ]\n           | functionType | \"(\" functionType \")\" \"?\" { \"?\" }\nsuffix     = \"[]\" | \"?\"\nextent     = \"[\" ( digits | name ) \"]\"\nbaseType   = path [ templateArgs ] | bitType\nqualifier  = \"view\" | \"volatile\"\npointerType = { qualifier } baseType \"*\" { { qualifier } \"*\" } [ \"view\" ]\nfunctionType = [ \"extern\" string | receiver \".\" ] \"(\" [ inputs ] \")\" \"-&gt;\" type\ninputs     = input { \",\" input } [ \",\" ]\ninput      = [ name \":\" ] type\nparameters = parameter { \",\" parameter } [ \",\" ]\nparameter  = { group } param\nparam      = [ \"constexpr\" ] name [ typeClause [ \"...\" | \"=\" expression ] ]\n           | name \":\" ( \"view\" | \"mut\" ) type [ \"...\" ]\n           | \"view\" name typeClause\n           | name \":\" \"view\" \"(\" pointerType \")\"\n           | reference name typeClause | \"inline\" name \":\" functionType\ntypeClause = \":\" type\nbitType    = ( \"bitint\" | \"ubitint\" ) \"(\" width \")\"\nwidth      = ( digits | name ) [ ( \"+\" | \"-\" | \"*\" | \"/\" | \"%\" )\n                                 ( digits | name ) ]\nbinding    = kind name [ typeClause ] \"=\" ( expression | \"{\" \"}\" )\nalias      = reference name [ typeClause ] \"=\" expression\nkind       = [ \"constexpr\" ] \"val\" | \"var\"</code></pre><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>位宽见 <a href=\"?clause=types.integer\">[types.integer]</a>。说明符与编译期求值见 <a href=\"?clause=expr.constant\">[expr.constant]</a> 和 <a href=\"?clause=expr.inline\">[expr.inline]</a>。注解见 <a href=\"?clause=temp.annotation\">[temp.annotation]</a>。<code>async</code>、<code>await</code> 和 <code>yield</code> 的限制见 <a href=\"?clause=stmt.async\">[stmt.async]</a> 和 <a href=\"?clause=stmt.yield\">[stmt.yield]</a>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>可见性遵循 <a href=\"?clause=basic.scope\">[basic.scope]</a>。外部声明遵循 <a href=\"?clause=platform.ffi\">[platform.ffi]</a>。只有链接时解析的外部函数才可在固定形参后使用 <code>, ...</code>（<a href=\"?clause=platform.abi\">[platform.abi]</a>）。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>模式见 <a href=\"?clause=temp.decl\">[temp.decl]</a>。声明值形参时必须写 <code>val</code>。省略 <code>val</code> 时，名字后的 <code>typeClause</code> 表示类型约束。仅函数模板可以使用含 <code>classParam</code> 的形式。外部声明不得带 <code>patterns</code>。位宽位置的名字必须指称整数模板值形参。模板实参与比较表达式的区分见 <a href=\"?clause=temp.deduct\">[temp.deduct]</a>，编译期分支见 <a href=\"?clause=temp.if\">[temp.if]</a>。</p>",
        "issues": []
      },
      {
        "key": "grammar.operator",
        "title": "运算符函数头",
        "html": "<pre tabindex=\"0\"><code>opHeader   = \"operator\" opName [ patterns ] \"(\" [ parameters ] \")\"\n             [ resultType ]\n           | [ \"explicit\" ] \"operator\" [ patterns ] \"(\" parameter \")\" typeClause\nopName     = [ \"fun\" ] \"await\" | unaryOp | binaryOp | compoundOp | \"[\" \"]\" [ \"=\" ] | \"(\" \")\"\nunaryOp    = \"+\" | \"-\" | \"!\" | \"~\" | \"*\" | \"++\" | \"--\"\nbinaryOp   = \"+\" | \"-\" | \"*\" | \"/\" | \"%\" | \"&amp;\" | \"|\" | \"^\" | \"&lt;&lt;\" | \"&gt;&gt;\"\n           | compareOp | \"&lt;=&gt;\"\ncompoundOp = \"+=\" | \"-=\" | \"*=\" | \"/=\" | \"%=\" | \"&lt;&lt;=\" | \"&gt;&gt;=\"\n           | \"&amp;=\" | \"|=\" | \"^=\"</code></pre><p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>上下文标识符 <code>operator</code> 引入运算符声明。仅 <code>operator await</code> 可在运算符名前加 <code>fun</code>。按符号和操作数数量区分一元、二元、调用和下标形式。转换没有运算符符号且须显式声明结果类型。允许的操作数和结果见 <a href=\"?clause=expr.operator\">[expr.operator]</a>、<a href=\"?clause=expr.conversion\">[expr.conversion]</a> 和 <a href=\"?clause=expr.subscript\">[expr.subscript]</a>。</p>",
        "issues": []
      },
      {
        "key": "grammar.statement",
        "title": "语句",
        "html": "<pre tabindex=\"0\"><code>block      = \"{\" { statement | localBind | \";\" } \"}\"\nlocalBind  = ( \"val\" | \"var\" ) bindGroup \"=\" expression\nbindGroup  = \"(\" bindItem { \",\" bindItem } [ \",\" ] \")\"\n           | \"[\" fieldBind { \",\" fieldBind } [ \",\" ] \"]\"\nbindItem   = name | bindGroup\nfieldBind  = name [ \":\" bindItem ]\nbody       = statement | \";\"\nstatement  = binding | alias | action\naction     = [ \"constexpr\" | \"unsafe\" ] block | [ \"discard\" ] expression\n           | selection | iteration | instructionStatement | transfer\n           | \"try\" block handler { handler } | \"yield\" [ expression ]\ntransfer   = \"break\" [ expression ] | \"continue\" | \"throw\" expression\n           | \"return\" [ [ \"ref\" ] expression ]\ninstructionStatement = name \"(\" [ targetOperands ] \")\"\nhandler    = catchHead block\ncatchHead  = \"catch\" [ \"(\" ( name \":\" path | path \".\" name ) \")\" ]\nselection  = \"if\" [ \"constexpr\" ] expression body [ [ \";\" ] \"else\" body ]\n           | matchHead \"{\" arm { arm } \"}\"\nmatchHead  = \"match\" [ \"(\" expression \")\" ]\nlabels     = ( alternatives | unpack ) [ \"if\" expression ] | \"else\"\nalternatives = label { \",\" label }\nlabel      = expression [ ( \"..\" | \"..&lt;\" ) expression ]\nunpack     = \"val\" bindGroup\n           | \"val\" path \"(\" name { \",\" name } \")\"\narm        = labels \"-&gt;\" body\nvalueMatch = matchHead \"{\" valueArm { valueArm } \"}\"\nvalueArm   = labels \"-&gt;\" branch\nbranch     = expression | valueBlock</code></pre><pre tabindex=\"0\"><code>iteration  = \"while\" expression body\n           | \"for\" [ \"constexpr\" ] \"(\" bindItem \"in\" iterationSource \")\" body\n           | \"for\" \"await\" \"(\" bindItem \"in\" expression \")\" body\n           | \"do\" statement \"while\" expression\n           | \"for\" \"(\" statement \";\" expression \";\"\n                   [ \"discard\" ] expression \")\" body\niterationSource = expression [ ( \"..\" | \"..&lt;\" ) expression ]</code></pre><p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>指令识别及目标特有的操作数序列 <code>targetOperands</code> 见 <a href=\"?clause=lib.assembly\">[lib.assembly]</a>。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>语句边界遵循 <a href=\"?clause=lex.syntax\">[lex.syntax]</a>。<code>body</code> 中的单个分号表示空体。三段式 <code>for</code> 循环头中的两个分号均不可省略（<a href=\"?clause=stmt.iteration\">[stmt.iteration]</a>）。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>上下文名称 <code>match</code> 后可以直接跟左花括号，或先跟圆括号括起的主体表达式，再在右圆括号所在行跟左花括号。语句开头的匹配采用语句形式，其他表达式位置采用 <code>valueMatch</code>。各分支按语句的规则分隔。<code>else -&gt;</code> 引入最后一个分支，优先于下述结合规则。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a><code>else</code> 与最近的尚未匹配的 <code>if</code> 结合（<a href=\"?clause=stmt.selection\">[stmt.selection]</a>）。第一分支与 <code>else</code> 之间至多有一个分号，包括表示空体的分号。</p>",
        "issues": []
      },
      {
        "key": "grammar.contract",
        "title": "类型别名、具名标量、约束与契约",
        "html": "<pre tabindex=\"0\"><code>record     = [ \"abstract\" | \"final\" ] ( \"struct\" | \"class\" ) name\n             [ patterns ] [ primaryCtor ] [ bases ] [ recordBody ]\n           | layout { layout } \"struct\" name recordBody\n           | { layout } \"union\" name \"{\" alternative { alternative } \"}\"\nlayout     = ( \"pack\" | \"alignas\" ) \"(\" digits \")\"\nalternative = [ access ] \"var\" name typeClause [ \",\" ]\naccess     = [ grant ] ( visibility | \"protected\" | \"internal\"\n           | \"private\" \"protected\" | \"protected\" \"internal\" )\ngrant      = \"friend\" \"(\" target { \",\" target } \")\"\ntarget     = path [ \"(\" [ type { \",\" type } ] \")\" ]\nrecordBody = \"{\" { member | \";\" } \"}\"\nmember     = { group } [ access ] ( field [ \",\" ] | method\n                                   | constructor | function )\n           | \"init\" block | \"~\" name \"(\" \")\" block\nprimaryCtor = \"(\" [ primaryParam { \",\" primaryParam } [ \",\" ] ] \")\"\nprimaryParam = { group } [ [ access ] ( \"val\" | [ \"mut\" ] \"var\" ) ]\n               name typeClause [ \"=\" expression ]\n             | [ access ] reference name typeClause\nbases      = \":\" interfaceId [ \"(\" [ arguments ] \")\" ] { \",\" interfaceId }\ninterfaceId = path [ templateArgs ]\nfield      = ( \"val\" | [ \"mut\" ] \"var\" | reference ) name\n             ( typeClause [ \"=\" expression ] | \"=\" expression )\n           | ( \"val\" | [ \"mut\" ] \"var\" ) name [ typeClause ] \"at\" storagePath\n           | ( \"val\" | [ \"mut\" ] \"var\" ) name [ typeClause ] [ \"=\" expression ]\n             accessor [ accessor ]\naccessor   = \"get\" [ \"(\" \")\" ] accessorBody\n           | [ setterAccess ] \"set\" [ \"(\" name \")\" ] accessorBody\n           | setterAccess \"set\"\nsetterAccess = \"private\" | \"protected\" | \"internal\"\naccessorBody = \"=\" expression | block\nstoragePath = name { \".\" name\n                   | \"[\" expression [ ( \"..\" | \"..&lt;\" ) expression ] \"]\" }\nconstructor = name \"(\" [ ctorParams ] \")\" [ delegation ] { contract }\n              [ block | \"=\" ( \"default\" | \"delete\" ) ]\nctorParams = parameters | ( \"view\" | \"move\" ) name typeClause\ndelegation = \":\" ( \"this\" | \"super\" ) \"(\" [ arguments ] \")\"\nmethod     = { specifier | \"view\" | \"mut\" | \"static\" | \"virtual\"\n               | \"override\" | \"abstract\" | \"final\" }\n             \"fun\" name [ patterns ] \"(\" [ parameters ] \")\" [ resultType ]\n             [ constraint ] { contract } [ definition ]</code></pre><pre tabindex=\"0\"><code>named      = \"distinct\" name [ patterns ] \"=\" scalar\n           | \"using\" name [ patterns ] \"=\" ( type | reflected )\n           | \"using\" name [ patterns ] \"=\" scalar \"[\" [ bound ] \"..\" [ bound ] \"]\"\nreflected  = \"typeof\" \"(\" ( type | expression ) \")\" { \".\" name }\nscalar     = name | bitType\nbound      = [ \"-\" ] digits | typeLimit\ntypeLimit  = name \".\" ( \"min_value\" | \"max_value\" )\ninterfaceDecl = [ \"concept\" ] \"interface\" name [ interfaceParams ]\n                [ \":\" interfaceId { \",\" interfaceId } ]\n                \"{\" { associated | method | \";\" } \"}\"\ninterfaceParams = \"&lt;\" interfaceParam { \",\" interfaceParam } \"&gt;\"\ninterfaceParam = [ \"in\" | \"out\" ] pattern\nassociated = \"type\" name \":\" interfaceId</code></pre><pre tabindex=\"0\"><code>conceptDecl = \"concept\" name \"&lt;\" name { \",\" name } \"&gt;\"\n              [ \"(\" [ localParam { \",\" localParam } ] \")\" ]\n              ( \"=\" fallback | requirements )\nlocalParam = name \":\" type\nconstraint = \"where\" fallback\nrequirements = \"{\" requirement { separator requirement } [ separator ] \"}\"\nrequirement = expression [ \":\" type ]\nseparator  = \";\" | lineBreak\ncontract   = precondition | \"ensures\" post { \"&amp;&amp;\" post } | resultSource\nresultSource = \"ensures\" \"result\" \"from\" source\nsource     = name | \"(\" name { \",\" name } \")\" | \"(\" name \"?\" name \":\" name \")\"\nprecondition = \"requires\" ( \"true\" | pre { \"&amp;&amp;\" pre } )\n           | \"unsafe\" \"requires\" safety { \"&amp;&amp;\" safety }\npre        = guarded | exclusive\npost       = relation | [ \"!\" ] exclusive\nexclusive  = \"__exclusive\" \"(\" name \")\"\nsafety     = pre | predicate \"(\" name \",\" ( name | digits ) \")\"\n           | \"disjoint\" \"(\" name \",\" name \",\" ( name | digits ) \")\"\npredicate  = \"__readable\" | \"__writable\" | \"__aligned\"\nguarded    = [ [ \"!\" ] name \"||\" ] relation\nrelation   = term compareOp term\nterm       = name | bound | contractCall\ncontractCall = path \"(\" [ contractArg { \",\" contractArg } [ \",\" ] ] \")\"\ncontractArg = [ name \":\" ] contractValue\ncontractValue = name | digits | typeLimit | contractCall\n              | \"(\" contractValue \")\"\n              | ( \"+\" | \"-\" ) contractValue</code></pre><p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>方法遵循 <a href=\"?clause=expr.method\">[expr.method]</a> 和 <a href=\"?clause=class.override\">[class.override]</a>。无方法体的声明须为接口要求或抽象声明。构造函数和析构函数的名称须与所属类型一致（<a href=\"?clause=storage.construct\">[storage.construct]</a>、<a href=\"?clause=access.dtor\">[access.dtor]</a>）。使用 <code>friend</code> 须显式声明成员可见性（<a href=\"?clause=class.friend\">[class.friend]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>类型别名和具名标量见 <a href=\"?clause=types.named\">[types.named]</a>。在别名右侧，整数位宽和数组长度还可使用以 <code>typeof</code> 开头的表达式。函数契约见 <a href=\"?clause=effect.limits\">[effect.limits]</a>、<a href=\"?clause=effect.return\">[effect.return]</a>、<a href=\"?clause=effect.contract\">[effect.contract]</a>、<a href=\"?clause=effect.inference\">[effect.inference]</a> 和 <a href=\"?clause=effect.safety\">[effect.safety]</a>。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>distinct</code> 和 <code>using</code> 在声明中按上下文识别。<code>where</code> 引入模板约束。表达式中的 <code>requires</code> 位于要求列表前（<a href=\"?clause=temp.constraints\">[temp.constraints]</a>）。声明头后的 <code>requires</code> 和 <code>ensures</code> 引入契约。结果来源关系遵循 <a href=\"?clause=access.source\">[access.source]</a>。</p>",
        "issues": []
      }
    ]
  },
  {
    "title": "表达式语法",
    "lead": "产生式决定分组方式。求值规则见 <a href=\"?clause=expr.eval\">[expr.eval]</a> 和 <a href=\"?clause=expr.assign\">[expr.assign]</a>。",
    "clauses": [
      {
        "key": "grammar.expression",
        "title": "表达式与实参",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>词法规则见第 <a href=\"?chapter=3\">3</a> 至 <a href=\"?chapter=4\">4</a> 节。<code>digits</code> 表示一位或多位十进制数字。只有非空列表才可以带尾随逗号。</p><pre tabindex=\"0\"><code>expression  = assignment\nassignment  = unary assignOp assignment | conditional\nconditional = fallback [ \"?\" expression \":\" expression ]\nfallback    = disjunction [ \"?\" \":\" fallbackRhs ]\nfallbackRhs = unary assignOp assignment | fallback\nassignOp    = \"=\" | compoundOp\ndisjunction = conjunction { \"||\" conjunction }\nconjunction = equality { \"&amp;&amp;\" equality }\nequality    = comparison { ( \"==\" | \"!=\" ) comparison }\ncomparison  = bitOr { ( orderOp | \"&lt;=&gt;\" ) bitOr | [ \"!\" ] \"is\" type }\norderOp     = \"&lt;\" | \"&lt;=\" | \"&gt;\" | \"&gt;=\"\ncompareOp   = \"==\" | \"!=\" | orderOp\nbitOr       = bitXor { \"|\" bitXor }\nbitXor      = bitAnd { \"^\" bitAnd }\nbitAnd      = shift { \"&amp;\" shift }\nshift       = sum { ( \"&lt;&lt;\" | \"&gt;&gt;\" ) sum }\nsum         = product { ( \"+\" | \"-\" ) product }\nproduct     = conversion { ( \"*\" | \"/\" | \"%\" ) conversion }\nconversion  = unary { \"as\" [ \"?\" ] type }\nunary       = ( unaryOp | \"&amp;\" | \"move\" | \"unsafe\" | \"await\" ) unary | postfix\n            | \"try\" [ \"?\" | \"!\" ] unary\n            | \"try\" valueBlock valueHandler { valueHandler }\nvalueBlock  = \"{\" { statement | localBind | \";\" } [ expression ] [ \";\" ] \"}\"\nvalueHandler = catchHead valueBlock\npostfix     = primary { [ \"?\" ] \"[\" indices \"]\" | \"!\" \"!\" | \"++\" | \"--\"\n                      | callSuffix | \"?\" \".\" callSuffix\n                      | [ \"?\" ] \".\" name [ [ templateArgs ] callSuffix ] }\nindices     = expression { \",\" expression }\n            | expression ( \"..\" | \"..&lt;\" ) expression\ncallSuffix  = \"(\" [ arguments ] \")\" [ trailingBlock ] | trailingBlock\ntrailingBlock = closure | block\nprimary     = valueMatch | \"if\" expression branch \"else\" branch\n            | \"do\" valueBlock | iteration | transfer\n            | \"requires\" requirements | path templateArgs\n            | literal | query \"(\" ( type | expression ) \")\"\n            | \"offsetof\" \"(\" type \",\" path \")\"\n            | \"(\" [ expression op ] \"...\" op name \")\"\n            | \"(\" name op \"...\" [ op expression ] \")\"\n            | \"noexcept\" \"(\" expression \")\" | \"super\" [ \"&lt;\" interfaceId \"&gt;\" ]\n            | \"::\" path [ templateArgs callSuffix ]\n            | path \"[]\" \"(\" [ \"length\" \":\" ] expression \")\"\n            | path | \"(\" expression \")\" | \"{\" elements \"}\" | closure\nquery       = \"sizeof\" | \"alignof\" | \"typeof\"\nop          = compareOp | \"+\" | \"-\" | \"*\" | \"/\" | \"%\" | \"&lt;&lt;\" | \"&gt;&gt;\"\n            | \"&amp;\" | \"|\" | \"^\" | \"&amp;&amp;\" | \"||\"</code></pre><pre tabindex=\"0\"><code>templateArgs = \"&lt;\" templateArg { \",\" templateArg } \"&gt;\"\ntemplateArg = [ \"view\" | \"mut\" ] type | expression | name \"...\"\narguments   = argument { \",\" argument } [ \",\" ]\nargument    = [ name \":\" ] ( [ \"ref\" ] expression | rangeArg ) | name \"...\"\nrangeArg    = expression ( \"..\" | \"..&lt;\" ) expression\nelements    = element { \",\" element } [ \",\" ]\nelement     = expression | name \"...\"\nfloating    = ( ( digits \".\" [ digits ] | \".\" digits ) [ exponent ]\n              | digits exponent ) [ \"f\" | \"F\" ]\nexponent    = ( \"e\" | \"E\" ) [ \"+\" | \"-\" ] digits</code></pre>",
        "issues": []
      },
      {
        "key": "grammar.closure",
        "title": "闭包表达式",
        "html": "<pre tabindex=\"0\"><code>closure     = \"{\" [ [ formals ] \"-&gt;\" ] { statement | localBind | \";\" } \"}\"\nformals     = formal { \",\" formal }\nformal      = bindItem [ \":\" type ]</code></pre><p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a><code>-&gt;</code> 的两个字符必须相邻。尾随闭包可省略箭头。变量或函数返回值显式写出函数类型时，直接用作初始化式或返回值的闭包也可省略箭头（<a href=\"?clause=expr.closure\">[expr.closure]</a>）。在其他表达式位置，<code>{ x, y }</code> 是数组字面量（<a href=\"?clause=expr.array\">[expr.array]</a>），<code>{ x, y -&gt; x + y }</code> 是闭包表达式（<a href=\"?clause=expr.closure\">[expr.closure]</a>）。</p>",
        "issues": []
      },
      {
        "key": "expr",
        "title": "分组",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>赋值、<code>?:</code> 和 <code>? :</code> 向右结合。同级其他二元运算符向左结合（<a href=\"?clause=expr.general\">[expr.general]</a>）。重复类型后缀 <code>T??</code> 构成两层可选类型。求值顺序由其他规则决定（<a href=\"?issue=O07\">O07</a>）。</p><div class=\"rule-table\" tabindex=\"0\"><table><tr><th><strong>表达式</strong></th><th><strong>分组及其影响</strong></th></tr><tr><td><code>a - b - c</code></td><td><code>(a - b) - c</code>。第一次减法所得的差是第二次减法的左操作数。</td></tr><tr><td><code>x = y = 1</code></td><td><code>x = (y = 1)</code>。两个变量都被赋值为 1。</td></tr><tr><td><code>p || q &amp;&amp; r</code></td><td><code>p || (q &amp;&amp; r)</code>。若 <code>p</code> 为真，则跳过 <code>q</code> 和 <code>r</code>。</td></tr><tr><td><code>a &lt; b &lt; c</code></td><td><code>(a &lt; b) &lt; c</code>。布尔值不能用于大小比较。</td></tr></table></div>",
        "issues": []
      }
    ]
  },
  {
    "title": "语言的未决问题",
    "lead": "以下问题涉及语言扩展，以及本修订版尚未规定行为的情形。",
    "clauses": [
      {
        "key": "open",
        "title": "源文本与值",
        "html": "<p id=\"O01\"><a href=\"?issue=O01\">O01</a> <strong>源文本</strong>　允许哪些源码编码？如何规范化含非 ASCII 字符的标识符？字符串字面量和注释中可以出现哪些字节序列？</p><p id=\"O02\"><a href=\"?issue=O02\">O02</a> <strong>语法</strong>　还有哪些位置可以使用分隔符？如何区分状态转移结果与块？</p><p id=\"O03\"><a href=\"?issue=O03\">O03</a> <strong>数值类型</strong>　浮点运算如何对结果舍入并处理特殊值？</p><p id=\"O04\"><a href=\"?issue=O04\">O04</a> <strong>对象身份与所有权</strong>　超出 <a href=\"?clause=access.move\">[access.move]</a> 的范围时，自引用和外部可观察的地址如何限制搬移和存储复用？</p>",
        "issues": [
          "O01",
          "O02",
          "O03",
          "O04"
        ]
      },
      {
        "key": "open.program",
        "title": "程序结构",
        "html": "<p id=\"O05\"><a href=\"?issue=O05\">O05</a> <strong>模块与初始化</strong>　导入如何使公开名字跨模块可见？入口点由什么决定？在初始化式执行前读取变量会发生什么？</p><p id=\"O06\"><a href=\"?issue=O06\">O06</a> <strong>声明</strong>　还需要哪些值类别？根据 <a href=\"?clause=access.param.mut\">[access.param.mut]</a>，转换后的哪些实参可保留可写权限？</p><p id=\"O07\"><a href=\"?issue=O07\">O07</a> <strong>求值顺序</strong>　除 <a href=\"?clause=expr.args\">[expr.args]</a> 规定的调用顺序外，操作数和赋值目标按何种顺序求值？转移的计算与应用之间有怎样的先后关系？</p><p id=\"O08\"><a href=\"?issue=O08\">O08</a> <strong>副作用</strong>　<code>transition fun</code> 如何约束调用？内存分配、可写引用、间接调用和请求延迟计算的结果如何影响所在函数的纯度？</p>",
        "issues": [
          "O05",
          "O06",
          "O07",
          "O08"
        ]
      }
    ]
  },
  {
    "title": "状态与生存期问题",
    "lead": "操作是否有效，可能取决于目标的身份、引用的有效期或计算出结果后发生的变化。",
    "clauses": [
      {
        "key": "open.access",
        "title": "访问与身份",
        "html": "<p id=\"O09\"><a href=\"?issue=O09\">O09</a> <strong>别名与生存期</strong>　再别名与生存期时哪些重叠别名可以共存？通过延迟计算别名与生存期时，在 <a href=\"?clause=access.source\">[access.source]</a> 之外还需要哪些规则？</p><p id=\"O10\"><a href=\"?issue=O10\">O10</a> <strong>修饰符</strong>　泛型声明和可调用类型还需要哪些修饰符组合？如何规范化等价的组合？</p><p id=\"O11\"><a href=\"?issue=O11\">O11</a> <strong>转移的根对象</strong>　调用如何将对象绑定为转移的根对象？类型系统如何区分输入与结果？在嵌套调用中或有多个候选对象时，如何选择根对象？</p><p id=\"O12\"><a href=\"?issue=O12\">O12</a> <strong>有效性与重放</strong>　哪些写入使保存的转移失效？分量被读取、仅被写入或既不在读集也不在写集，对结论有何影响？复用存储或应用过期结果时会发生什么？</p>",
        "issues": [
          "O09",
          "O10",
          "O11",
          "O12"
        ]
      },
      {
        "key": "open.application",
        "title": "应用与延迟求值",
        "html": "<p id=\"O13\"><a href=\"?issue=O13\">O13</a> <strong>组合</strong>　合并基于同一输入的结果与顺序组合多个转移，两者的规则有何差异？哪些替换互相冲突？解决冲突时可以执行哪些操作？</p><p id=\"O14\"><a href=\"?issue=O14\">O14</a> <strong>根对象的范围</strong>　哪些嵌套字段、引用所指的对象和集合元素属于根对象？包含别名或动态下标的两条路径何时指称同一分量？</p><p id=\"O15\"><a href=\"?issue=O15\">O15</a> <strong>应用失败</strong>　验证何时可能失败？部分更新中的哪些更改可见？能如何恢复？设值器或回调能否重入应用过程？应用空转移是否推进版本元数据？</p><p id=\"O16\"><a href=\"?issue=O16\">O16</a> <strong>延迟结果</strong>　重复请求时，复用结果、保留失败还是重新计算？递归请求、复制和取消如何影响结果？结果何时对其他线程可见？</p>",
        "issues": [
          "O13",
          "O14",
          "O15",
          "O16"
        ]
      }
    ]
  },
  {
    "title": "接口与执行",
    "lead": "这些问题涉及依赖的绑定时机、副作用在线程之间的可见性，以及接口提供的保证。",
    "clauses": [
      {
        "key": "open.dependencies",
        "title": "依赖与并发",
        "html": "<p id=\"O17\"><a href=\"?issue=O17\">O17</a> <strong>捕获与请求</strong>　在 <code>defer combine(first(), second())</code> 中，哪些调用发生在创建时？什么操作触发请求？嵌套的延迟计算如何交互？结果能保留哪些别名与生存期？</p><p id=\"O18\"><a href=\"?issue=O18\">O18</a> <strong>延迟转移</strong>　何时确定根对象、输入状态及根对象的沿革？请求、复用缓存结果、重放以及期间的写入如何影响这些选择？</p><p id=\"O19\"><a href=\"?issue=O19\">O19</a> <strong>上下文解析</strong>　哪些提供方在作用域内？覆盖如何影响优先级？如何处理提供方缺失、歧义和间接调用？上下文形参能否传递写权限？如何声明该权限？</p><p id=\"O20\"><a href=\"?issue=O20\">O20</a> <strong>并发</strong>　循环的各次迭代或多个转移在何种条件下可以并行执行？哪些操作使线程同步？内存访问如何排序？什么情形构成数据竞争？提交何时可见？互斥锁何时必须交给等待中的线程？交接顺序有何要求（<a href=\"?clause=thread.lock.retention\">[thread.lock.retention]</a>）？</p>",
        "issues": [
          "O17",
          "O18",
          "O19",
          "O20"
        ]
      },
      {
        "key": "open.platform",
        "title": "语言与平台接口",
        "html": "<p id=\"O21\"><a href=\"?issue=O21\">O21</a> <strong>语言设施</strong>　继承和多态记录采用何种布局和外部 ABI？被重写的声明给出不同默认实参时，通过派生类型调用如何省略该实参？带类型信息的变换如何保留名称和副作用？</p><p id=\"O22\"><a href=\"?issue=O22\">O22</a> <strong>库与外部调用</strong>　错误和副作用如何跨接口传递？除直接调用外，指针生存期、资源所有权和函数类型的兼容性由什么决定？</p><p id=\"O23\"><a href=\"?issue=O23\">O23</a> <strong>诊断与符合性</strong>　哪些违规须诊断？何时诊断必然失败的可选值访问？如何区分不支持的特性和程序错误？符合性声明适用哪些限制？</p><p id=\"O24\"><a href=\"?issue=O24\">O24</a> <strong>失败与终止</strong>　哪些失败和陷阱可被观察？资源限制与不终止如何影响程序行为？何时可以省略、重复纯计算或调整纯计算的顺序？</p>",
        "issues": [
          "O21",
          "O22",
          "O23",
          "O24"
        ]
      }
    ]
  },
  {
    "title": "修订历史",
    "lead": "J0001R1 修订了 2026 年 9 月 21 日的工作草案。以下变更涉及程序的写法与含义。",
    "clauses": [
      {
        "key": "sources.revision",
        "title": "声明与表达式",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>顶层绑定限于本文件。函数默认公开，也可设为文件私有（<a href=\"?clause=basic.scope\">[basic.scope]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>行注释和块注释分隔词法单元。判断 <code>return</code> 语句是否带有操作数时，注释中的物理换行仍然计入（<a href=\"?clause=lex.comment\">[lex.comment]</a>、<a href=\"?clause=lex.syntax\">[lex.syntax]</a>）。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a><code>float</code> 和 <code>double</code> 支持无损隐式转换。<code>as</code>、<code>as?</code>、<code>is</code> 和 <code>!is</code> 表达转换和类型测试（<a href=\"?clause=expr.cast\">[expr.cast]</a>）。转换运算符可为隐式或 <code>explicit</code>（<a href=\"?clause=expr.conversion\">[expr.conversion]</a>）。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>枚举成员可携带数据并声明方法（<a href=\"?clause=dcl.enum\">[dcl.enum]</a>）。匹配成功的成员提供已收窄的接收者（<a href=\"?clause=stmt.selection\">[stmt.selection]</a>）。可选值可嵌套，支持 <code>?:</code>、<code>!!</code> 和安全访问（<a href=\"?clause=except.optional\">[except.optional]</a>）。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>结构体和类支持成员访问控制、继承、类型名构造、字段默认初始化、<code>init</code> 块和析构函数（<a href=\"?clause=storage.construct\">[storage.construct]</a>、<a href=\"?clause=class.access\">[class.access]</a>、<a href=\"?clause=access.dtor\">[access.dtor]</a>）。普通接口支持运行时分派（<a href=\"?clause=temp.dynamic\">[temp.dynamic]</a>）。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>选择和循环可以产生值。<code>break</code> 可向外围循环提供结果（<a href=\"?clause=expr.control\">[expr.control]</a>、<a href=\"?clause=expr.loop\">[expr.loop]</a>）。编译期循环可展开范围、形参包和反射查询（<a href=\"?clause=temp.for\">[temp.for]</a>、<a href=\"?clause=temp.reflect\">[temp.reflect]</a>）。</p>",
        "issues": []
      },
      {
        "key": "revision.functions",
        "title": "函数",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>函数可以同名且形参类型列表不同。调用根据实参转换和使用默认值的个数选出唯一最佳匹配（<a href=\"?clause=expr.overload\">[expr.overload]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>函数调用允许命名实参和运行时默认表达式。显式实参按源码顺序求值，随后按形参声明顺序求值所需的默认表达式（<a href=\"?clause=expr.args\">[expr.args]</a>）。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>可以为结构体和类定义前缀及二元运算符重载（<a href=\"?clause=expr.operator\">[expr.operator]</a>）。在 <code>constant_time</code> 函数中，选定的重载必须通过恒定时间检查（<a href=\"?clause=expr.constant.time\">[expr.constant.time]</a>）。</p><p id=\"p4\"><a class=\"para\" href=\"#p4\">4</a>关键字 <code>static</code> 可在结构体或类中声明无需对象即可调用的成员函数（<a href=\"?clause=expr.method\">[expr.method]</a>）。</p><p id=\"p5\"><a class=\"para\" href=\"#p5\">5</a>外部声明为单个函数或块内的一组函数指定调用约定（<a href=\"?clause=platform.ffi\">[platform.ffi]</a>）。</p><p id=\"p6\"><a class=\"para\" href=\"#p6\">6</a>原生库的静态导入可为整个声明块指定库，也可为单个函数指定库和符号（<a href=\"?clause=platform.import\">[platform.import]</a>）。</p><p id=\"p7\"><a class=\"para\" href=\"#p7\">7</a>动态导入在首次使用时解析符号，支持可选调用、具名备用函数和备用代码块（<a href=\"?clause=platform.dynamic\">[platform.dynamic]</a>）。</p><p id=\"p8\"><a class=\"para\" href=\"#p8\">8</a>纯度规则涵盖局部修改、全局绑定的访问和跨文件调用。标有 <code>pure</code> 的函数定义必须符合这些规则（<a href=\"?clause=effect.pure\">[effect.pure]</a>）。</p><p id=\"p9\"><a class=\"para\" href=\"#p9\">9</a>函数、类和结构体模板允许类型形参、值形参及参数包。全特化、偏特化和 <code>if constexpr</code> 决定实例化哪些代码（<a href=\"?clause=temp.decl\">[temp.decl]</a> 至 <a href=\"?clause=temp.class\">[temp.class]</a>）。</p><p id=\"p10\"><a class=\"para\" href=\"#p10\">10</a>函数定义可省略返回类型，也可用有值或 <code>void</code> 表达式作为函数体（<a href=\"?clause=expr.call\">[expr.call]</a>）。每个未标注类型的形参各引入一个独立的类型形参（<a href=\"?clause=temp.decl\">[temp.decl]</a>）。</p>",
        "issues": []
      },
      {
        "key": "revision.proposals",
        "title": "设计提案",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>第 <a href=\"?chapter=25\">25</a> 节提出目标架构契约、指令编码、直接调用指令（<a href=\"?clause=arch.call\">[arch.call]</a>）以及函数间调用的规则（<a href=\"?clause=arch.abi\">[arch.abi]</a>、<a href=\"?clause=arch.linkage\">[arch.linkage]</a>）。</p><p id=\"p2\"><a class=\"para\" href=\"#p2\">2</a>第 <a href=\"?chapter=18\">18</a>–<a href=\"?chapter=24\">24</a> 节讨论锁保留、状态转移、延迟求值、上下文形参和值表示。第 <a href=\"?chapter=28\">28</a>–<a href=\"?chapter=30\">30</a> 节保留 J0001 的问题标识符。</p><p id=\"p3\"><a class=\"para\" href=\"#p3\">3</a>锁保留提案允许线程在两个相邻临界区之间持续持有互斥锁，两个锁凭证的生存期均不延长（<a href=\"?clause=thread.lock.retention\">[thread.lock.retention]</a>）。</p>",
        "issues": []
      },
      {
        "key": "revision.library",
        "title": "存储与标准库",
        "html": "<p id=\"p1\"><a class=\"para\" href=\"#p1\">1</a>第 <a href=\"?chapter=10\">10</a> 节规定原生存储、安全与文本编码。第 <a href=\"?chapter=12\">12</a> 至 <a href=\"?chapter=17\">17</a> 节汇集库契约、目标接口与资料性概要。推导及显式义务见 <a href=\"?clause=effect.facts\">[effect.facts]</a> 和 <a href=\"?clause=effect.safety\">[effect.safety]</a>。</p>",
        "issues": []
      }
    ]
  }
];
