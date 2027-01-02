"""Exercise record, sum, expression and reflection support through the editor protocol."""

from completion import Editor, library, main, root


class LanguageEditor(Editor):
    def request(self, method, marker, **params):
        source = self.texts[main]
        prefix = source[:source.rindex(marker) + len(marker)]
        position = {"line": prefix.count("\n"), "character": len(prefix.split("\n")[-1].encode("utf-16-le")) // 2}
        return self.send(method, {"textDocument": {"uri": main}, "position": position, **params}, True)

    def open_source(self, text, error=None):
        self.edit(main, text)
        self.query("hover", "fun ")
        errors = [item["message"] for item in self.diagnostics[main, self.versions[main]] if item["severity"] == 1]
        if error:
            assert any(error in message for message in errors), errors
        else:
            assert not errors, errors
        lines = text.splitlines()
        data = self.query("semanticTokens/full", "fun ")["data"]
        assert data and len(data) % 5 == 0
        line = column = end = 0
        for delta, start, length, kind, modifiers in zip(*[iter(data)] * 5):
            line += delta
            column = start if delta else column + start
            assert delta or column >= end, (line, column, end)
            end = column + length
            assert length and end <= len(lines[line].encode("utf-16-le")) // 2, (line, end)

    def hover(self, marker):
        result = self.query("hover", marker)
        assert result, marker
        return result["contents"]["value"]

    def labels(self, marker):
        items = self.query("completion", marker)
        return {item["label"] for item in (items["items"] if isinstance(items, dict) else items)}

    def symbols(self):
        return {item["name"]: item for item in self.query("documentSymbol", "fun ")}

    def expansion(self, marker, title):
        request = "jvav/templateExpansion"
        instances = self.request(request, marker)["instances"]
        labels = [item["label"] for item in instances]
        return self.request(request, marker, instance=labels.index(title), label=title)


def check_library_conditions(editor):
    editor.open_source("""#if target.desktop
import std.network
fun inspect(adapter: network_interface) {}
#endif
""")
    definition = editor.query("definition", "network_interfa")
    assert definition["uri"] == "jvav-stdlib:/stdlib/network/interface.jvav", definition
    text = editor.send("jvav/stdlibSource", {"uri": definition["uri"]}, True)
    assert text.startswith("#if target.desktop\n") and text.endswith("#endif\n")
    start = definition["range"]["start"]
    assert text.splitlines()[start["line"]][start["character"]:].startswith("network_interface")

    # Without an explicit target the two alternatives still have disjoint scopes.
    editor.edit(library, "#if target.mobile\nnamespace platform\nfun code(): int = 1\n#endif\n")
    editor.open_source("#if target.desktop\nnamespace platform\nfun code(): int = 2\n#endif\n")
    mobile = "#if target.mobile\nfun mobile_only(): int = 1\n#endif\n"
    editor.edit(library, mobile)
    editor.edit(library, mobile + "fun shared_code(): int = 3\n")
    editor.open_source("#if target.desktop\nfun sample(): int = shared_code()\n#endif\n")
    editor.edit(library, mobile)
    editor.open_source("#if target.desktop\nfun mobile_only(): int = 2\n#endif\n")
    editor.edit(library, "")


def check_library_checkout(editor):
    # An unchanged checkout can reuse the bundled index. Definitions must
    # still point to the selected file in the workspace.
    providers = {"target.desktop && target.posix": "posix", "target.windows": "windows", "target.mobile": "mobile", "target.wasm": "provider"}
    files = {}
    for condition, provider in providers.items():
        path = f"/stdlib/memory/pages_{provider}.jvav"
        text = editor.send("jvav/stdlibSource", {"uri": "jvav-stdlib:" + path}, True)
        files[condition] = {"uri": root + path, "text": text}
    editor.send("jvav/workspaceFiles", {"reset": True, "files": list(files.values())})
    for condition, source in files.items():
        editor.open_source(f"#if {condition}\nimport std.memory.pages\nfun sample(): usize = page_bytes\n#endif\n")
        definition = editor.query("definition", "page_byte")
        assert definition["uri"] == source["uri"], definition
        start = definition["range"]["start"]
        assert source["text"].splitlines()[start["line"]][start["character"]:].startswith("page_bytes")
    editor.send("jvav/workspaceFiles", {"reset": True, "files": []})


def check_byte_type(editor):
    editor.open_source("""
import std.memory
fun read(value: byte): byte = value
fun example() {
    val data = "abc".as_bytes()
    val first: byte = read(42)
}
""")
    assert "byte" in editor.labels("val first: by")
    assert "255" in editor.hover("val first: by")
    assert "span<view byte>" in editor.hover("val dat")


def check_scan_fields(editor):
    source = """import std.io
import std.concurrency.async

async fun main(): awaitable<int> {
    scan(val input: string)
    if (!try_scan(var score: float, val limit: double)) return 1
    println(input)
    if (score < 0.0F || limit < 0.0) return 2
    return 0
}
"""
    editor.open_source(source)
    assert "val input: string" in editor.hover("println(inpu")
    editor.open_source("import std.io\nfun main(): int { try_scan(val input: string); return 0 }", "successful call")
    editor.open_source(source)


def check_access(editor):
    source = """class Voice(val value: int = 5) {
    friend(expose) private val secret = 7
    protected val hidden = 9
    private fun inside(): int = value
    virtual fun speak(): int = value
    fun read(other: Voice): int = other.secret
    ~Voice() {}
}
class Loud() : Voice() {
    override fun speak(): int = 10
    fun derived(other: Loud): int = other.hidden
}
fun expose(a: Voice): int = a.secret
fun test(b: Loud): int = b.value
fun use(x: Voice?): int = x?.value ?: 0
fun main(): int = Voice(value: 3).speak()
"""
    editor.open_source(source)
    assert {"secret", "hidden", "inside", "value"} <= editor.labels("other.se")
    assert "secret" in editor.labels("a.se")
    assert "hidden" in editor.labels("other.hi") and "secret" not in editor.labels("other.hi")
    for marker in ("b.va", "x?.va"):
        labels = editor.labels(marker)
        assert {"value", "speak"} <= labels and not {"secret", "hidden", "inside"} & labels
        assert editor.query("definition", marker)["range"]["start"]["line"] == 0
    hover = editor.hover("class Voi")
    assert "Size" in hover and "Alignment" in hover and "secret" not in hover
    assert "override" in editor.hover("override fun spe")
    assert "Voice(value: int = 5)" in editor.query("signatureHelp", "Voice(value: ")["signatures"][0]["label"]
    symbols = editor.symbols()
    assert symbols["Voice"]["kind"] == 5 and "Voice.Voice" not in symbols
    assert [item["name"] for item in symbols["Voice"]["children"]].count("~Voice") == 1
    editor.open_source(source.replace("friend(expose) ", ""), "secret")
    assert "secret" not in editor.labels("a.se")
    editor.open_source(source)
    assert "secret" in editor.labels("a.se")


def check_dispatch(editor):
    source = """interface Value { pure fun read(): int }
struct Box(mut var count: int = 41) : Value {
    override fun read(): int = count
    view fun change() { count++ }
}
fun call(x: Value): int = x.read()
fun main(): int {
    val box = Box(count: 41)
    box.change()
    val n = while (true) { val x = true ? break box.count : 0; break }
    return n
}
"""
    editor.open_source(source)
    assert "pure" in editor.hover("fun ca") and "pure" in editor.hover("override fun re")
    assert "mut var count: int" in editor.hover("box.co")
    assert editor.query("definition", "box.co")["range"]["start"]["line"] == 1
    assert "val n: int\n" in editor.hover("val n")
    editor.open_source(source.replace("= count", "{ count++; return count }"), "pure functions cannot")
    editor.open_source(source)
    editor.open_source(source.replace("true ? break", "box.count == 42 ? break").replace("return n", "return n ?: 0"))
    assert "val n: int?" in editor.hover("val n")


def check_values(editor):
    editor.open_source("""import std.memory
enum Msg { Ping, Text(string), Smile(x: int, y: int) }
struct Point(var x: int, var y: int = 2)
fun first(mut ref p: Point): mut ref int ensures result from p { return ref p.x }
fun inspect(o: object): bool = o is int
fun f32(a: float): double = a
fun score(m: Msg): int = match (m) {
    Msg.Ping -> 0
    Msg.Text -> it.size() as int
    Msg.Smile -> x + this.y
}
fun read_value(p: view indirect<Point>): int = p.x
fun test(): int {
    var pos = Point(y: 4, x: 2)
    mut ref alias = first(ref pos)
    val n = Msg.Smile(y: 2, x: 3)
    var count = 0
    for constexpr (field in typeof(Point).fields) {
        count += field.get(pos)
    }
    return alias + score(n) + count // 📦
}
""")
    symbols = editor.symbols()
    assert symbols["Msg"]["kind"] == 10
    assert [item["name"] for item in symbols["Msg"]["children"]] == ["Ping", "Text", "Smile"]
    assert {"Text", "Smile", "Ping"} <= editor.labels("Msg.Smi")
    assert "Msg.Smile" in editor.hover("val n")
    assert "it: string" in editor.hover("Msg.Text -> i")
    assert "y: int" in editor.hover("this.y")
    assert editor.query("definition", "y: 2, x")["range"]["start"]["line"] == 1
    assert {"x", "y"} <= editor.labels("p.x")
    assert editor.query("definition", "p.x")["range"]["start"]["line"] == 2
    assert "indirect" in editor.hover("int = p")
    erased = editor.hover("o: obj")
    assert "\nobject\n" in erased and "type-erased" in erased and "Size" in erased and "Alignment" in erased, erased
    types = editor.labels("o: obj")
    assert "object" in types and "Object" not in types, types
    assert editor.query("definition", "o: obj") is None
    assert "binary32" in editor.hover("a: fl")
    assert "mut ref alias: int" in editor.hover("mut ref ali")
    assert "mut ref int ensures result from p" in editor.hover("fun fir")
    assert "mut ref p" in editor.query("signatureHelp", "first(ref ")["signatures"][0]["parameters"][0]["label"]
    for marker in ("Point(y: ", "Msg.Smile(y: "):
        assert editor.query("signatureHelp", marker)["activeParameter"] == 1
    assert "fields" in editor.labels("typeof(Point).fi")
    assert {"get", "set", "is_static", "is_mutable"} <= editor.labels("field.ge")
    assert "get(obj)" in editor.hover("field.ge")
    assert editor.query("definition", "field.g") is None


def check_constructor_arguments(editor):
    source = """class Row(val cells: int[2] = {10, 32}, val width: int = 3) {
    Row(height: double) : this(width: height as int)
}
struct Grid<T>(val cells: T[2], val height: int = 1)
struct Settings {
    private val secret = 2
    protected val hidden = 3
    val width = 42
}
class Item(private val id: int)
fun main(): int {
    val r = Row(cells: {10, 32}, width: 1)
    val g = Grid<int>(height: 2, cells: {1, 2})
    val s = Settings(width: 1)
    val i = Item(id: 42)
    var object: object = 42
    val p = &object
    val raw: void* = unsafe (p as void*)
    val checked = unsafe (raw as? object*)
    return r.cells[0]
}
"""
    editor.open_source(source)
    template = editor.hover("g = Gri")
    assert "Grid<T>(cells: T[2], height: int = 1)" in template and "Grid<int>(cells: int[2]" in template, template
    assert "var object: object" in editor.hover("p = &obj")
    assert "type-erased" in editor.hover("object: obj")
    assert "val checked: object*?" in editor.hover("val che")
    assert editor.query("signatureHelp", "r = Row(cells: {10, ")["activeParameter"] == 0
    assert editor.query("signatureHelp", "g = Grid<int>(height: 2, ")["activeParameter"] == 0
    assert editor.query("definition", "g = Grid<int>(height: 2, cel")["range"]["start"]["line"] == 3
    assert "id:" in editor.labels("i = Item(")
    def labels(marker):
        return {item for item in editor.labels(marker) if item.endswith(":")}
    assert labels("s = Settings(") == {"width:"}
    assert "secret" not in editor.hover("s = Set")
    assert labels("g = Grid<int>(height: 2, ") == {"cells:"}
    assert not labels("r = Row(cells: {10, ")
    assert labels("r = Row(cells: {10, 32}, ") == {"width:"}
    # Signature help must work before the first argument resolves an overload.
    for call, expected in (("Row(", {"width:", "height:", "cells:"}), ("Row(width: 1, ", {"cells:"}), ("Settings(", {"width:"})):
        editor.edit(main, source[:source.index("    val r")] + "    val r = " + call + "\n}")
        assert labels(call) == expected, call
        signatures = editor.query("signatureHelp", call)["signatures"]
        if call == "Row(":
            assert len(signatures) == 2 and "width: int = 3" in signatures[0]["label"]
    for label, parameter in (("height", 0), ("width", 1)):
        call = f"Row({label}: "
        editor.edit(main, source[:source.index("    val r")] + "    val r = " + call + "\n}")
        help = editor.query("signatureHelp", call)
        assert len(help["signatures"]) == 2
        active = help["signatures"][help["activeSignature"]]
        assert help["activeParameter"] == parameter and active["parameters"][parameter]["label"].startswith(label + ":"), help
    editor.open_source(source.replace("unsafe (p as void*)", "p as void*"), "unsafe")
    editor.open_source(source.replace("unsafe (p as void*)", "p"), "expected void*")
    editor.open_source(source.replace("unsafe (raw as? object*)", "raw as? object*"), "unsafe")
    editor.open_source(source)


def check_precision(editor):
    source = """fun convert(n: int): float requires n >= -16777216 requires n <= 16777216 = n
fun total(n: int, f: float): float {
    if (n < 0 || n > 42) return f
    val result = n + f
    return result
}
fun main(): int = total(41, 1.0f) as int
"""
    editor.open_source(source)
    assert "val result: float" in editor.hover("val res")
    editor.open_source(source.replace("<= 16777216", "<= 16777217"), "exactly representable")
    editor.open_source(source)
    wider = source.replace("n > 42", "n > 16777217")
    editor.open_source(wider, "exactly representable")
    def fixes():
        diagnostic, = [item for item in editor.diagnostics[main, editor.versions[main]] if item["severity"] == 1]
        request = {"textDocument": {"uri": main}, "range": diagnostic["range"], "context": {"diagnostics": [diagnostic], "only": ["quickfix"]}}
        return [item for item in editor.send("textDocument/codeAction", request, True) if "(as " in item["title"]]

    def apply_conversion(title, expected):
        action, = fixes()
        assert action["kind"] == "quickfix" and action["title"] == title, action
        edit, = action["edit"]["changes"][main]
        start, end = edit["range"]["start"], edit["range"]["end"]
        lines = editor.texts[main].splitlines(keepends=True)
        assert start["line"] == end["line"]
        line = lines[start["line"]].encode("utf-16-le")
        line = line[:2 * start["character"]] + edit["newText"].encode("utf-16-le") + line[2 * end["character"]:]
        lines[start["line"]] = line.decode("utf-16-le")
        assert "".join(lines) == expected, edit
        editor.open_source("".join(lines))

    apply_conversion("Allow rounding (as float)", wider.replace("n + f", "(n as float) + f"))
    editor.open_source("fun f(n: double): int = n / 2.0", "expected int")
    apply_conversion("Convert explicitly (as int)", "fun f(n: double): int = ((n / 2.0) as int)")
    editor.open_source("fun f(n: float): int = (n + 2)", "expected int")
    apply_conversion("Convert explicitly (as int)", "fun f(n: float): int = ((n + 2) as int)")
    editor.open_source("fun f(n: int): float = 16777217", "expected float")
    apply_conversion("Allow rounding (as float)", "fun f(n: int): float = (16777217 as float)")
    editor.open_source("fun f(n: bool): float = n", "expected float")
    assert not fixes()


def check_function_try_body(editor):
    editor.open_source("fun main(): int try {}")
    editor.open_source("""enum failure { missing }
fun read<T>(n: T): T try {
    if (n == 0) throw failure.missing
    return n
}
fun recover<T>(n: T, backup: int64) try {
    return read(n)
} catch (e) {
    return backup
}
fun use(backup: int64) = recover(0, backup)
""")
    signature = editor.hover("fun us")
    assert "noexcept" in signature and "use(backup: int64): int64" in signature, signature
    assert "int try {" in editor.expansion("fun rea", "read<int>")
    expansion = editor.expansion("fun reco", "recover<int>")
    assert expansion.partition("{")[0].rstrip().endswith("try") and "} catch (e) {" in expansion, expansion
    editor.open_source("fun nested() { try {} }", "expected 'catch'")
    for body in ("try {} catch { return 1 }", "try { throw failure.missing } catch {}", "try { throw failure.missing } catch (failure.missing) {} catch { return 1 }"):
        source = "enum failure { missing }\nfun missing(): int " + body
        editor.open_source(source, "not all paths")
        issue, = [item for item in editor.diagnostics[main, editor.versions[main]] if item["severity"] == 1]
        request = {"textDocument": {"uri": main}, "range": issue["range"], "context": {"diagnostics": [issue], "only": ["quickfix"]}}
        actions = editor.send("textDocument/codeAction", request, True)
        fix, = [action for action in actions if action["title"] == "Return 0"]
        edit, = fix["edit"]["changes"][main]
        assert edit["range"]["start"] == {"line": 1, "character": source.splitlines()[1].index("{}") + 1}, edit
        editor.open_source(source.replace("{}", "{" + edit["newText"] + "}"))


def check_condition_bindings(editor):
    editor.open_source("""enum fault { busy, missing }
fun fetch(value: int?): int {
    if (val amount = value) return amount
    throw fault.missing
}
fun handle(value: int?): int try {
    return fetch(value)
} catch (reason: fault) if (reason == fault.busy) {
    return 1
} catch (fault.missing, fault.busy) {
    return 0
}
fun fallback(input: int?) = try fetch(input) catch 0
""")
    assert "amount: int" in editor.hover("return amo")
    assert "amount" in editor.labels("return amo")
    assert editor.query("definition", "return amo")["range"]["start"]["line"] == 2
    assert "reason: fault" in editor.hover("if (rea")
    assert "reason" in editor.labels("if (rea")
    assert "noexcept" in editor.hover("fun hand")
    assert "noexcept" in editor.hover("fun fall")


def check_for_match(editor):
    editor.open_source("""import std.collections
enum event { stop, data(int) }
fun count(events: vector<event>, limit: int): int {
    var total = 0
    for match (1..<8 if it > 1 in 0..limit) total += it
    for match (event.data if it > 0 in events) total += it
    for match (val event.data(n) if n > 0 in events) total += n
    return total
}
""")
    assert "val it: int" in editor.hover("1..<8 if it")
    assert "it" in editor.labels("1..<8 if i")
    assert "it" not in editor.labels("it > 1 in ")
    assert "val it: int" in editor.hover("event.data if it")
    assert "it" in editor.labels("events) total += i")
    assert "n: int" in editor.hover("total += n")
    assert "n" in editor.labels("if n")
    assert "n" not in editor.labels("n > 0 in ")
    assert "it" not in editor.labels("events) total += ")
    assert "it" not in editor.labels("return ")
    editor.open_source("""fun pick<T>(value: T): T {
    for match (value in 0..44) return it
    return value
}
fun test(): int = pick(42)
""")
    assert "for match (value in 0..44) return it" in editor.expansion("fun pic", "pick<int>")

    editor.open_source("""import std.concurrency.async
async fun values(): async_generator<int> { yield 42 }
async fun count(): awaitable<int> {
    var total = 0
    for await match (1..42 if it > 2 in values()) total += it
    for constexpr match (1..4 if it > 1 in 0..<5) total += it
    return total
}
async fun find<T>(n: T): awaitable<int> {
    var total = 0
    for await match (n in values()) total += it
    for constexpr match (1..2 in 1..2) total += it
    return total
}
async fun app(): awaitable<int> = await find(42)
""")
    for marker in ("42 if i", "2 in values()) total += i", "4 if i", "5) total += i"):
        assert "it" in editor.labels(marker)
        assert "val it: int" in editor.hover(marker)
    expanded = editor.expansion("fun fin", "find<int>")
    assert "for await match (n in values()) total += it" in expanded
    assert "val it = 1" in expanded and "val it = 2" in expanded
    assert "match ((1..2)" not in expanded


def check_templates(editor):
    editor.open_source("""interface Value { fun compute(): int }
class Child(val a: int = 2) : Value { override fun compute(): int = a }
struct Box<T>(var value: T)
enum Result<T> { Ok(T), Error(code: int) }
fun read<T>(ref box: Box<T>): ref T ensures result from box { return ref box.value }
fun convert<T>(value: T): int? = value as? int
fun rank<T>(r: Result<T>): int = match (r) {
    Result.Ok -> it as int
    Result.Error -> this.code
}
fun demo(): int {
    val box = Box<int>(2)
    val r: Result<int> = Result.Ok(3)
    return rank(r) + read(ref box) + convert(4.0f)!!
}
""")
    assert editor.symbols()["Value"]["kind"] == 11
    assert "ref box: Box<int>" in editor.expansion("fun rea", "read<int>")
    assert "value as? int" in editor.expansion("fun con", "convert<float>")
    assert "Result.Error -> this.code" in editor.expansion("fun ran", "rank<int>")
    expansion = editor.expansion("enum Res", "Result<int>")
    assert "Ok(int)" in expansion and "Error(code: int)" in expansion
    editor.open_source("""struct Pair<T>(var x: T, val y: T) {
    fun sum(): T = x + y
    Pair(v: T) : this(v, v) {}
}
fun inspect<T>(value: T): int {
    var n = 0
    for constexpr (field in typeof(T).fields) {
        if constexpr (!field.is_static) n += field.get(value)
    }
    for constexpr (m in typeof(T).methods) {
        for constexpr (p in m.parameters) {
            if constexpr (p.has_default) n += 1
        }
    }
    return n
}
fun main(): int {
    val pair = Pair<int>(x: 1, y: 2)
    return pair.x
}
""")
    assert "get" in editor.labels("field.ge")
    assert "has_default" in editor.labels("p.has")
    assert "parameters" in editor.hover("m.par")
    assert len(editor.query("signatureHelp", "Pair<int>(x: ")["signatures"]) == 2
    for marker in ("var x", "pair.x", "Pair<int>(x"):
        locations = editor.request("textDocument/references", marker, context={"includeDeclaration": True})
        edits = editor.request("textDocument/rename", marker, newName="row")["changes"][main]
        assert len(edits) == len(locations) == 4, edits
        assert all(item["newText"] == "row" for item in edits)


def check_inference(editor):
    source = """fun convert(n: bool): bool = n
fun convert(n: int): int = n
struct Item(val n: int) {
    private val seed = n + 1
    val value = convert(seed)
}
class Box { val count = convert(42) }
fun main(): int { val x = Item(41); val b = Box(); return x.value + b.count }
"""
    changed = source.replace("convert(seed)", "convert(true)").replace("return x.value + b.count", "return x.value ? b.count : 0")
    for text, expected in ((source, "int"), (changed, "bool"), (source, "int")):
        editor.open_source(text)
        assert f"val value: {expected}" in editor.hover("x.va")
        assert editor.query("definition", "x.va")["range"]["start"]["line"] == 4
        assert "value" in editor.labels("x.va") and "seed" not in editor.labels("x.va")
        assert "Box(count: int = convert(42))" in editor.query("signatureHelp", "b = Box(")["signatures"][0]["label"]


def check_scope_functions(editor):
    editor.edit(main, "fun demo(x: int) { x.le }")
    assert any(edit["newText"] == "import std.scope\n" for item in editor.complete("x.le", "let") for edit in item.get("additionalTextEdits", []))
    editor.edit(main, "import std.scope\nstruct Point(val x: int)\nfun demo(x: Point) { x.ap }")
    assert not editor.complete("x.ap", "apply")

    editor.open_source("""import std.scope
class Settings(var port: int)
fun positive(n: int?): int = n?.take_if { it > 0 }?.let { it * 2 } ?: 0
fun negative(n: int): int = n.take_unless { it >= 0 }?.let { it + 1 } ?: 0
fun configure(n: int): int {
    val cfg = Settings(0).apply { this.port = n }.also { it.port }
    return cfg.run { port } + with(cfg) { this.port }
}
""")
    assert {"let", "also", "apply", "run", "take_if", "take_unless"} <= editor.labels("Settings(0).")
    assert "port" in editor.labels("also { it.")
    assert "port" in editor.labels("apply { this.")
    assert "T.take_if" in editor.hover("n?.take_i")
    assert "it >= 1" in editor.hover("it > 0 }?.let { it")
    assert "it <= -1" in editor.hover("it >= 0 }?.let { it")

    editor.open_source("""import std.scope
inline fun take_if<F: (int) -> bool>(x: int, predicate: F): int? {
    if (predicate(x)) return x
    return x
}
fun unchanged(n: int): int = take_if(n) { it > 0 }?.let { it * 2 } ?: 0
""")
    assert "it >= 1" not in editor.hover("?.let { it")


def check_optional_equality(editor):
    editor.open_source("""import std.network
import std.collections
fun active() = network_interface.interfaces().filter { it.speed != 0 }
fun read_rate(speed: uint64?): uint64 {
    if (speed == 42) return speed
    if (speed != 0) return speed ?: 12
    return 0
}
""")
    assert "speed: uint64?" in editor.hover("it.spe")
    assert "speed == 42" in editor.hover("42) return sp")
    assert "speed == 42" not in editor.hover("0) return sp")
    editor.open_source("fun read_rate(speed: uint64?): uint64 { if (speed != 0) return speed; return 0 }", "expected uint64")


def check_optional_storage(editor):
    source = """struct Slot { val data: int?[2] }
fun read(a: view int?[2]): int = a.length as int
fun demo(): int {
    val s = Slot({42, null})
    val index = do { val n = 0; n }
    val item = s.data[index]
    if (item.has_value) return item!!
    return read(s.data)
}
"""
    editor.open_source(source)
    assert "val data: int?[2]" in editor.hover("s.dat")
    assert "val item: int?" in editor.hover("val it")
    assert "view int?[2]" in editor.query("signatureHelp", "read(s.")["signatures"][0]["label"]
    for marker, title, file in (("a.le", "length: usize", "fixed_array"), ("item.has", "has_value: bool", "optional")):
        assert title in editor.hover(marker)
        definition = editor.query("definition", marker)
        uri = definition["uri"]
        assert uri == f"jvav-stdlib:/builtins/{file}.jvav"
        start = definition["range"]["start"]
        text = editor.send("jvav/stdlibSource", {"uri": uri}, True)
        assert text.splitlines()[start["line"]][start["character"]:].startswith(title)
    editor.open_source(source.replace("val n = 0", "val n = 2"), "outside the accessible range")
    editor.open_source(source)
    editor.open_source("""class User(var n: int)
fun bad(x: view User): User { val y = do { x }; return y }
""", "a view cannot escape")
    editor.open_source("""struct Value(val has_value: int)
fun read(x: view Value?): bool = x.has_value
""")
    assert "val has_value: bool" in editor.hover("x.has")
    items = editor.query("completion", "x.has")
    members = items["items"] if isinstance(items, dict) else items
    assert [item["detail"] for item in members if item["label"] == "has_value"] == ["has_value: bool"]


def check_type_arguments(editor):
    source = """struct Tag<val V: float>(val value: int)
interface Source<out T, val N: int> {
    fun read(): T
    fun count(): int = N
}
class Base(val x: int)
class Derived() : Base(41)
class Child() : Source<Derived, 7> {
    override fun read(): Derived = Derived()
}
fun consume(view a: int?[]?): int {
    if (a == null || a.length == 0) return 0
    return a?[0] ?: 42
}
fun demo(): int {
    val tag = Tag<1.0000001f>(42)
    val items: int?[] = {null, tag.value}
    val x: Source<Base, 7> = Child()
    val o: object = tag
    val b = o as? Tag<1.0000002f>
    return x.read().x + consume(items)
}
"""
    for text in (source, source.replace("Source<Base, 7>", "Source<Base, 6>"), source):
        if "Source<Base, 6>" in text:
            editor.open_source(text, "Source<Base, 6>")
            continue
        editor.open_source(text)
        assert "Tag<1.0000001f>" in editor.hover("val ta")
        assert "Tag<1.0000002f>" in editor.hover("b = o as? Ta")
        assert "int?[]" in editor.hover("val it")
        assert {"length", "has_value"} <= editor.labels("a.le")
        assert editor.query("definition", "a.le")["uri"] == "jvav-stdlib:/builtins/array.jvav"
        assert "Tag<1.0000001f>(value: int)" in editor.query("signatureHelp", "Tag<1.0000001f>(")["signatures"][0]["label"]
        signature = editor.hover("x.re")
        assert "fun read(): T" in signature and "Source<Base, 7>.read(): Base" in signature
        assert "read<Base" not in signature and "Inferred template arguments" not in signature
        assert editor.query("definition", "x.re")["range"]["start"]["line"] == 2
        assert {"count", "read"} <= editor.labels("x.re")
        point = {"line": 20, "character": 14}
        actions = editor.send("textDocument/codeAction", {"textDocument": {"uri": main}, "range": {"start": point, "end": point}, "context": {"diagnostics": []}}, True)
        assert not any("Insert template arguments" in item["title"] for item in actions)

    handler = """enum Err { fail }
struct Item(val value: int) { ~Item() {} }
fun fail() { throw Err.fail }
fun test(): int {
    val x = Item(42)
    try { fail(); val a = move x } catch { return x.value }
    return 0
}
"""
    editor.open_source(handler)
    editor.open_source(handler.replace("fail(); val a = move x", "val a = move x; fail()"), "after it was moved")
    editor.open_source(handler)


def check_default_methods(editor):
    source = """interface Scaled<T> {
    fun plus<U>(amount: U, scale: double, base: T): T = base + ((scale * (amount as double)) as T)
}
interface Source<T> : Scaled<T> {
    fun read(): T
    fun plus<U>(amount: U, base: T = read()): T = base + (amount as T)
    fun count<val N: int>(): int = N
    fun consume<P...>(values: P...): int = 2
}
class Item() : Source<int> { override fun read(): int = 40 }
fun main(): int {
    val source: Source<int> = Item()
    val concrete = Item()
    val a = source.plus(amount: 2)
    val b = concrete.plus(base: 42, amount: 2, scale: 1.5)
    val c = source.count<2>()
    val d = source.consume(1, true)
    return a
}
"""
    for text in (source, source.replace('source.plus(amount: 2)', 'source.plus(scale: 1.5, )'), source):
        if 'source.plus(scale:' in text:
            editor.open_source(text, "no matching overload for 'plus'")
            result = editor.query("signatureHelp", "source.plus(scale: 1.5, ")
            assert len(result["signatures"]) == 2, result
            assert result["activeParameter"] == 0
            selected = result["signatures"][result["activeSignature"]]
            assert "scale: double, base: int" in selected["label"]
            continue
        editor.open_source(text)
        assert "plus<int>(amount: int, base: int = read()): int" in editor.hover("source.pl")
        assert "count<2>(): int" in editor.hover("source.cou")
        assert editor.query("definition", "source.pl")["range"]["start"]["line"] == 5
        assert editor.query("definition", "concrete.pl")["range"]["start"]["line"] == 1
        assert editor.query("definition", "source.plus(am")["range"]["start"]["character"] == 16
        assert editor.query("signatureHelp", "source.count<")["signatures"][0]["parameters"] == [{"label": "val N: int"}]
        assert editor.query("signatureHelp", "concrete.plus(base: 42, amount: 2, scale: ")["activeParameter"] == 1
        assert editor.query("signatureHelp", "source.consume(1, ")["activeParameter"] == 1
        for marker in ("source.", "concrete."):
            completions = editor.query("completion", marker)
            items = completions["items"] if isinstance(completions, dict) else completions
            plus = [item["detail"] for item in items if item["label"] == "plus"]
            assert len(plus) == 2 and all("base: int" in label for label in plus), plus


def check_method_overloads(editor):
    for kind in ("class Scale<V>()", "interface Scale<V>"):
        declarations = kind + """ {
    fun f<T>(x: T): int = 40
    fun f<U>(x: U, n: V): int = 2
    fun f<U>(x: U, n: double): int = 3
    fun f<bool>(x: bool, n: double): int = 2
}
"""
        implementation = kind.startswith("interface")
        if implementation:
            declarations += "class Child() : Scale<int> {}\n"
        initialize = "Child()" if implementation else "Scale<int>()"
        prefix = declarations + "fun main(): int {\n    val a: Scale<int> = " + initialize + "\n"
        editor.open_source(prefix + """    val x = a.f(2)
    val y = a.f(n: 1, x: true)
    return a.f<bool>(true, 2.0) + x
}
""")
        expected = {"fun f<T>(x: T): int", "fun f<U>(x: U, n: int): int", "fun f<U>(x: U, n: double): int"}
        assert {item["detail"] for item in editor.complete("a.", "f")} == expected
        for marker, line in (("x = a.f", 1), ("y = a.f", 2), ("return a.f", 4)):
            assert editor.query("definition", marker)["range"]["start"]["line"] == line
        for partial in ("a.f(", "a.f(n: 1, ", "a.f<"):
            editor.edit(main, prefix + "    return " + partial)
            result = editor.query("signatureHelp", partial)
            assert {item["label"] for item in result["signatures"]} == expected, result
            if partial.endswith("<"):
                assert all(len(item["parameters"]) == 1 for item in result["signatures"])
            if "n:" in partial:
                assert "n:" in result["signatures"][result["activeSignature"]]["label"]
                assert result["activeParameter"] == 0

    for first, second in (("T", "val N: bool"), ("val N: bool", "T")):
        editor.edit(main, "struct A() { fun f<" + first + ">(): int = 2; fun f<" + second + ">(x: int): int = 40 }\nfun main(): int { val a = A(); return a.f<")
        for label in ("true", "false", "int", "A"):
            assert editor.complete("a.f<", label), label

    static_prefix = """class Scale<T>() {
    static fun f<U>(x: U): int = 40
    static fun f<V>(x: V, n: T): int = 2
}
fun main(): int = """
    editor.open_source(static_prefix + "Scale.f<int>(true) + Scale.f<bool>(1, false)")
    assert "f<int, bool>" in editor.hover("= Scale.f")
    assert editor.query("definition", "+ Scale.f")["range"]["start"]["line"] == 2
    editor.edit(main, static_prefix + "Scale.f<int, ")
    result = editor.query("signatureHelp", "Scale.f<int, ")
    assert result["activeParameter"] == 1
    assert {tuple(p["label"] for p in s["parameters"]) for s in result["signatures"]} == {("T", "U"), ("T", "V")}

    editor.open_source("""concept interface Transform {
    fun f<T>(arg: T): T
    fun f<U>(arg: U, n: int): U = arg
}
struct A() { fun f<V>(arg: V): V = arg }
fun run(item: A): int = item.f(40) + item.f(2, 0)
""")
    assert len(editor.complete("item.", "f")) == 2
    for marker, line in (("= item.f", 4), ("+ item.f", 2)):
        assert editor.query("definition", marker)["range"]["start"]["line"] == line


def check_inherited_templates(editor):
    source = """namespace storage
class Base<T>() {
    fun adjust<U>(v: U, n: T = 2): T = (v as T) + n
    private fun hidden<U>(x: U): int = 0
}
class Middle<T>() : Base<T>()
class Child() : Middle<TYPE>() {
    fun adjust(): int = 0
}
"""
    for index, current in enumerate(("int", "double", "int")):
        editor.edit(library, source.replace("TYPE", current))
        editor.query("hover", "fun adjust", library)
        if index == 0:
            editor.open_source("""namespace app
import storage
fun use(): double {
    val child = Child()
    val x = child.adjust(v: 1.0)
    val y = child.adjust<double>(n: 1, v: 1)
    return x + y
}
""")
        assert f"val x: {current}" in editor.hover("val x")
        assert f"Base<{current}>.adjust<double>(v: double, n: {current} = 2): {current}" in editor.hover("child.adj")
        definition = editor.query("definition", "child.adj")
        assert definition["uri"] == library and definition["range"]["start"]["line"] == 2
        signature, = editor.query("signatureHelp", "child.adjust<")["signatures"]
        assert signature["parameters"] == [{"label": "U"}]
        assert f"n: {current} = 2" in signature["label"]
        labels = [item["detail"] for item in editor.complete("child.", "adjust")]
        assert len(labels) == 2 and signature["label"] in labels
        assert not editor.complete("child.", "hidden")
        assert not [d for d in editor.diagnostics[main, editor.versions[main]] if d["severity"] == 1]


def check_optional_callbacks(editor):
    editor.open_source("""using Callback = (count: int) -> int
struct Holder(val action: Callback?)
fun add(x: int): int = x + 2
fun get(): Callback? = add
fun run(g: Callback?): int = g?.(7) ?: 1
fun main(): int {
    val n = 2
    val f: ((value: int) -> int)? = { x -> x + n }
    val a = f?.(40) ?: 0
    val h = Holder(add)
    val b = h.action?.(8) ?: 0
    val row: int[2]? = {a, b}
    return get()?.(22) ?: row!![0]
}
""")
    assert "int[2]?" in editor.hover("val ro")
    for name, rest, parameter, declaration in (("= f", "", "value", 7), ("= g", "", "count", 4), ("h.act", "ion", "count", 1)):
        assert "((int) -> int)?" in editor.hover(name)
        assert editor.query("definition", name)["range"]["start"]["line"] == declaration
        signature, = editor.query("signatureHelp", name + rest + "?.(")["signatures"]
        assert f"({parameter}: int) -> int" in signature["label"]
    signature, = editor.query("signatureHelp", "get()?.(")["signatures"]
    assert "(int) -> int" in signature["label"]
    editor.open_source("""using F = (amount: int?) -> int?
fun apply(f: F?): int {
    if (f != null) return f(null) ?: 42
    return 0
}
""")
    signature, = editor.query("signatureHelp", "return f(")["signatures"]
    assert "(amount: int?) -> int?" in signature["label"]


def check_reference_signatures(editor):
    editor.open_source("""extern "C" dynamic import? "fixture!lookup"
fun lookup(ref data: int): ref int ensures result from data
fun test(): int {
    val original = 42
    val copy = lookup?.(ref original)
    return copy ?: 0
}
""")
    assert "val copy: int?" in editor.hover("val cop")
    signature, = editor.query("signatureHelp", "lookup?.(")["signatures"]
    assert "lookup(ref data: int): ref int" in signature["label"]
    assert signature["parameters"][0]["label"] == "ref data: int"

    editor.edit(main, "fun swap<T>(mut ref a: T, mut ref b: T) {}\nfun main() { swap(")
    signature, = editor.query("signatureHelp", "swap(")["signatures"]
    assert signature["parameters"][0]["label"] == "mut ref a: T"

    def change_library(declaration):
        editor.edit(library, "namespace storage\n" + declaration)
        editor.query("hover", "fun ", library)
        assert not [d for d in editor.diagnostics[library, editor.versions[library]] if d["severity"] == 1]

    writable = "fun access(mut ref data: int): mut ref int { return ref data }"
    readonly = writable.replace("): mut ref", "): ref")
    change_library(writable)
    editor.open_source("""namespace app
import storage
fun use(): int {
    var n = 41
    mut ref selected = access(ref n)
    selected++
    return n
}
""")
    for declaration, result, errors in ((readonly, "ref int", True), (writable, "mut ref int", False)):
        change_library(declaration)
        assert f"access(mut ref data: int): {result}" in editor.hover("access")
        messages = [d["message"] for d in editor.diagnostics[main, editor.versions[main]] if d["severity"] == 1]
        assert bool(messages) == errors, messages
        if errors:
            assert "matching permissions" in messages[0], messages


def check_chain_indentation(editor):
    options = {"tabSize": 4, "insertSpaces": True}
    expected = """fun demo() {
    val x = source()
        .map {
            it.items()
                ?.first()
        }
        .filter { it.valid }
    return
}
"""
    editor.edit(main, "\n".join(line.lstrip() for line in expected.splitlines()) + "\n")
    edits = editor.send("textDocument/formatting", {"textDocument": {"uri": main}, "options": options}, True)
    lines = editor.texts[main].splitlines(True)
    for edit in edits:
        start = edit["range"]["start"]
        assert start == edit["range"]["end"] and start["character"] == 0, edit
        lines[start["line"]] = edit["newText"] + lines[start["line"]]
    assert "".join(lines) == expected, lines
    editor.edit(main, expected)
    assert not editor.send("textDocument/formatting", {"textDocument": {"uri": main}, "options": options}, True)

    for suffix, ch, depth in (("    .", ".", 2), ("    ?.", ".", 2), ("    .map {\n", "\n", 3),
                              ("    .map {\n    }", "}", 2), ("    .map { it }\n", "\n", 1)):
        editor.edit(main, "fun demo() {\n    val x = source()\n" + suffix + "\n}\n")
        edit, = editor.request("textDocument/onTypeFormatting", "source()\n" + suffix, ch=ch, options=options)
        assert edit["newText"] == "    " * depth, edit
    editor.edit(main, "fun demo() {\nsource.\n}\n")
    assert not editor.request("textDocument/onTypeFormatting", "source.", ch=".", options=options)


def check_operators(editor):
    editor.open_source("""struct Matrix(var n: int) {
    operator [](row: int, col: int): int = n + row + col
    operator []=(row: int, col: int, value: int) { n = value - row - col }
    operator ()(amount: int): int = n * amount
    explicit operator(x: Matrix): int = x.n
}
operator +(one: Matrix, two: Matrix): Matrix = Matrix(one.n + two.n)
fun main(): int {
    var a = Matrix(4)
    a[1, 2] = 3
    val b = a + a
    return b[1, 2] + a(2) + (b as int)
}
""")
    for marker, line in (("a[", 2), ("b[", 1), ("+ a(", 3), ("b as", 4), ("a +", 6)):
        assert editor.query("definition", marker)["range"]["start"]["line"] == line
        assert "operator" in editor.hover(marker)
    assert "explicit operator" in editor.hover("b as")
    assert "32-bit" in editor.hover("b as i")
    assert editor.query("signatureHelp", "a[1, ")["activeParameter"] == 1
    assert editor.query("signatureHelp", "b[1, ")["activeParameter"] == 1
    assert "amount" in editor.query("signatureHelp", "a(2")["signatures"][0]["label"]


if __name__ == "__main__":
    editor = LanguageEditor()
    try:
        check_library_conditions(editor)
        check_library_checkout(editor)
        check_byte_type(editor)
        check_scan_fields(editor)
        check_access(editor)
        check_dispatch(editor)
        check_values(editor)
        check_constructor_arguments(editor)
        check_precision(editor)
        check_function_try_body(editor)
        check_condition_bindings(editor)
        check_for_match(editor)
        check_templates(editor)
        check_inference(editor)
        check_chain_indentation(editor)
        check_operators(editor)
        check_scope_functions(editor)
        check_optional_equality(editor)
        check_optional_storage(editor)
        check_type_arguments(editor)
        check_reference_signatures(editor)
        check_optional_callbacks(editor)
        check_default_methods(editor)
        check_inherited_templates(editor)
        check_method_overloads(editor)
    finally:
        editor.close()
