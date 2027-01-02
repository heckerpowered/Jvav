"""Compare completion while typing with the final compiler view over LSP stdio."""

import json
import subprocess
import sys


root = "file:///typing"
main = root + "/main.jvav"
library = root + "/pricing.jvav"


class Editor:
    def __init__(self):
        self.server = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.versions = {}
        self.texts = {}
        self.diagnostics = {}
        self.send("initialize", {"rootUri": root, "locale": "en", "initializationOptions": {"cHeaders": False},
                                 "capabilities": {"general": {"staleRequestSupport": {"cancel": True, "retryOnContentModified": []}}}}, True)
        self.send("initialized", {})

    def send(self, method, params, request=False):
        message = dict(jsonrpc="2.0", method=method, params=params)
        if request:
            message["id"] = method
        data = json.dumps(message, ensure_ascii=False).encode()
        self.server.stdin.write(b"Content-Length: %d\r\n\r\n" % len(data) + data)
        self.server.stdin.flush()
        while request:
            line = self.server.stdout.readline()
            assert line.startswith(b"Content-Length:"), line
            size = int(line.split(b":")[1])
            while self.server.stdout.readline().strip():
                pass
            reply = json.loads(self.server.stdout.read(size))
            if reply.get("method") == "textDocument/publishDiagnostics":
                p = reply["params"]
                self.diagnostics[p["uri"], p.get("version")] = p["diagnostics"]
            if reply.get("id") == method:
                assert "result" in reply, reply
                return reply["result"]

    def edit(self, uri, text):
        version = self.versions.get(uri, 0) + 1
        self.versions[uri] = version
        self.texts[uri] = text
        doc = {"uri": uri, "version": version}
        if version == 1:
            self.send("textDocument/didOpen", {"textDocument": dict(doc, languageId="jvav", text=text)})
        else:
            self.send("textDocument/didChange", {"textDocument": doc, "contentChanges": [{"text": text}]})

    def query(self, method, marker, uri=main, trigger=None):
        text = self.texts[uri]
        prefix = text[:text.rindex(marker) + len(marker)]
        position = {"line": prefix.count("\n"), "character": len(prefix.split("\n")[-1].encode("utf-16-le")) // 2}
        params = {"textDocument": {"uri": uri}, "position": position}
        if trigger:
            params["context"] = {"triggerKind": 2, "triggerCharacter": trigger}
        return self.send("textDocument/" + method, params, True)

    def complete(self, marker, label):
        items = self.query("completion", marker)
        if isinstance(items, dict):
            items = items["items"]
        return [item for item in items if item["label"] == label]

    def close(self):
        self.send("shutdown", {}, True)
        self.send("exit", {})
        self.server.stdin.close()
        assert self.server.wait(timeout=10) == 0
        self.server.stdout.close()


def visible(editor, marker, label):
    items = editor.complete(marker, label)
    assert items and all("additionalTextEdits" not in item for item in items), items
    return items


def check_typing():
    editor = Editor()
    try:
        api = "namespace pricing\nfun charge_0429(n: int): int = n - 429\nstruct Parcel { code: int }\nfun pack(): Parcel = Parcel(4)\n"
        editor.send("jvav/workspaceFiles", {"reset": True, "files": [{"uri": library, "text": api}]})
        original = 'namespace app\nimport std.io\nfun test(): int {\n    val cost = 12500\n    println("箱📦")\n    return charge_042(cost)\n}\n'
        editor.edit(main, original)
        visible(editor, "    prin", "println")
        editor.query("hover", "fun tes")
        for amount in ("100", "100 + 25", "12000"):
            editor.edit(main, original.replace("12500", amount))
            items = editor.complete("return charge_042", "charge_0429")
            assert len(items) == 1, items
            edit, = items[0]["additionalTextEdits"]
            assert edit["newText"].strip() == "import pricing", edit
            assert edit["range"]["start"] == {"line": 1, "character": len("import std.io")}, edit
        editor.edit(main, original.replace("charge_042(cost)", "Parc(42)"))
        assert any("import pricing" in str(item.get("additionalTextEdits")) for item in editor.complete("return Parc", "Parcel"))
        shadow = original.replace('    return charge_042(cost)', '    val charge_0429 = 1\n    return charge_04')
        editor.edit(main, shadow)
        local, = visible(editor, "return charge_04", "charge_0429")
        assert local["kind"] == 21, local
        editor.edit(main, original.replace("12500", "42").replace("    return charge_042(cost)", '    println("📦", cos)\n    return 0'))
        visible(editor, '📦", cos', "cost")
        imported = original.replace("import std.io", "import pricing\nimport std.io").replace("charge_042(", "charge_0429(")
        editor.edit(main, imported)
        visible(editor, "return charge_04", "charge_0429")
        assert editor.query("definition", "return charge_0429")["uri"] == library
        assert not editor.diagnostics[main, editor.versions[main]]
        for expression, marker, label, detail in [
            ("val fee = charge_0429(cost)\n    return fee", "return fe", "fee", "val fee: int"),
            ("val item = pack()\n    return item.code", "return ite", "item", "val item: pricing.Parcel"),
            ("val item = pack()\n    return item.code", "item.co", "code", "int"),
        ]:
            editor.edit(main, imported.replace("return charge_0429(cost)", expression))
            first, = visible(editor, marker, label)
            assert first["detail"] == detail, first
            editor.query("hover", "fun tes")
            final, = visible(editor, marker, label)
            assert first["detail"] == final["detail"]
        for suffix in ("", "c", "co", ""):
            editor.edit(main, imported.replace("return charge_0429(cost)", "val item = pack()\n    return item." + suffix))
            result = editor.query("completion", "item." + suffix, trigger=None if suffix else ".")
            items = result if isinstance(result, list) else result["items"]
            assert [item["detail"] for item in items if item["label"] == "code"] == ["int"], items
        editor.query("hover", "fun tes")
        editor.edit(main, imported.replace("return charge_0429(cost)", "val item = cost\n    return item.co"))
        assert not editor.complete("item.co", "code")
        first = editor.complete("item.co", "coerce_in")
        assert first and "import std.math" in str(first[0].get("additionalTextEdits")), first
        editor.query("hover", "fun tes")
        assert first == editor.complete("item.co", "coerce_in")
        editor.edit(main, imported.replace("println(", "io.println("))
        overloads = visible(editor, "io.pr", "println")
        editor.query("hover", "fun tes")
        assert overloads == visible(editor, "io.pr", "println")
        editor.edit(main, imported.replace("charge_0429(", "missing("))
        assert editor.query("definition", "return missing") is None
        assert any("missing" in item["message"] for item in editor.diagnostics[main, editor.versions[main]])
    finally:
        editor.close()


def check_import_prefix():
    editor = Editor()
    try:
        files = []
        for i in range(6):
            functions = "".join(f"fun charge_{j:04}(n: int): int = n - {j}\n" for j in range(i * 40, (i + 1) * 40))
            files.append({"uri": f"{root}/prices{i}.jvav", "text": f"namespace shop.m{i}\n" + functions})
        editor.send("jvav/workspaceFiles", {"reset": True, "files": files})
        # Backspace exposes more than one page of imports. Refining the
        # prefix must find declarations outside the previous page again.
        for prefix, name, module in [("02", "0239", "m5"), ("0", "0000", "m0"), ("02", "0239", "m5")]:
            editor.edit(main, f"fun demo(): int = charge_{prefix}(100)\n")
            item, = editor.complete("charge_" + prefix, "charge_" + name)
            edit, = item["additionalTextEdits"]
            assert edit["newText"] == "import shop." + module + "\n", item
    finally:
        editor.close()


def observe(editor, api, consumer):
    editor.edit(library, api)
    editor.edit(main, consumer)
    # Semantic requests are a barrier for the revision under test.
    hover = editor.query("hover", "fun total")
    target = editor.query("definition", " = price")
    details = editor.complete(" = pri", "price")
    return hover, target, details, editor.diagnostics[main, editor.versions[main]]


def check_invalidation():
    editor = Editor()
    try:
        api = "namespace pricing\nfun price(x: int): int = 7\n"
        consumer = "namespace app\nimport pricing\nfun total() = price(1)\n"
        observe(editor, api, consumer)
        for changed in (api.replace("7", "13"), api.replace(": int = 7", " = false"),
                        api + "fun price(x: bool) = 2\n", api.replace("price", "renamed"), api):
            editor.edit(library, changed)
            hover = editor.query("hover", "fun total")
            actual = hover, editor.query("definition", " = price"), editor.complete(" = pri", "price"), editor.diagnostics[main, editor.versions[main]]
            fresh = Editor()
            try:
                expected = observe(fresh, changed, consumer)
                assert actual == expected, (changed, actual, expected)
            finally:
                fresh.close()
    finally:
        editor.close()


def dot_items(editor, marker):
    result = editor.query("completion", marker, trigger="." if marker.endswith(".") else None)
    return result if isinstance(result, list) else result["items"]


def member_labels(editor, marker, barrier="fun demo"):
    first = dot_items(editor, marker)
    editor.query("hover", barrier)
    final = dot_items(editor, marker)
    # Effects and contracts can be refined in the background. Compare the
    # selectable names and imports independently of signature formatting.
    def keys(items):
        return sorted((item["label"], item["kind"], str(item.get("additionalTextEdits", []))) for item in items)
    assert keys(first) == keys(final), (marker, keys(first), keys(final))
    return {item["label"] for item in first}


def check_reflected_alias():
    editor = Editor()
    try:
        editor.edit(library, "namespace pricing\nfun get_value(): int = 42\n")
        editor.edit(main, "namespace app\nimport pricing\nusing Result = typeof(get_value())\nfun test(): Result = 42\n")

        def errors():
            editor.query("hover", "fun test")
            return [d["message"] for d in editor.diagnostics[main, editor.versions[main]] if d.get("severity") == 1]

        assert not errors()
        editor.edit(library, "namespace pricing\nfun get_value() = false\n")
        assert any("expected bool" in message for message in errors())
        editor.edit(library, "namespace pricing\nfun renamed(): int = 1\n")
        assert any("undeclared function 'get_value'" in message for message in errors())
        editor.edit(library, "namespace pricing\nfun get_value() = 7\n")
        assert not errors()
        editor.edit(main, "namespace app\nimport pricing\nusing Result = typeof(seed)\nfun test(): Result = 42\n")
        editor.edit(library, "namespace pricing\nconstexpr val seed = 1\n")
        assert not errors()
        editor.edit(library, "namespace pricing\nconstexpr val seed = false\n")
        assert any("expected bool" in message for message in errors())
        editor.edit(main, "namespace app\nusing Result = typeof(test())\nfun test(): Result = 42\n")
        assert not errors()
        editor.edit(main, "namespace app\nusing Result = typeof(test())\nfun test(): Result = test()\n")
        assert any("cycle" in message for message in errors())
        factory = "namespace app\nfun zero<T>(): T = 0\n"
        editor.edit(main, factory + "fun test(): int = zero()\n")
        assert not errors()
        editor.edit(main, factory + "fun test() = zero()\n")
        assert any("cannot infer" in message for message in errors())
        record = "namespace app\nstruct Box<T>(val item: T)\n"
        editor.edit(main, record + "fun test(): Box<bool> = Box(42)\n")
        assert any("expected bool" in message for message in errors())
        editor.edit(main, record + "fun test(): Box<int> = Box(42)\n")
        assert not errors()
    finally:
        editor.close()


def check_namespaces():
    editor = Editor()
    try:
        editor.send("jvav/workspaceFiles", {"reset": True, "files": [{"uri": library, "text": "namespace shop.cart.tax\nfun estimate() = 3\n"}]})
        for expr, want, avoid in [("std.", "io", "println"), ("std.io.", "println", "abs"),
                                  ("shop.", "cart", "tax"), ("shop.cart.", "tax", "estimate"), ("shop.cart.tax.", "estimate", "cart")]:
            editor.edit(main, "fun demo() { " + expr + " }\n")
            labels = member_labels(editor, expr)
            assert want in labels and avoid not in labels, (expr, labels)
            items = editor.complete(expr, want)
            if want == "println":
                assert all(item["additionalTextEdits"][0]["newText"].strip() == "import std.io" for item in items)
            else:
                assert all("additionalTextEdits" not in item for item in items)
        editor.edit(main, "import std.io\nfun demo() { std.io.pr }\n")
        visible(editor, "std.io.pr", "println")
        editor.edit(main, "import std.\nfun demo() {}\n")
        item, = editor.complete("std.", "std.io")
        assert item["textEdit"]["newText"] == "io", item
        item, = editor.complete("std.", "std.type_traits")
        assert item["textEdit"]["newText"] == "type_traits", item
        for namespace, prefix, name in [("std.type_traits", "is_trivially_cop", "is_trivially_copyable"), ("std.meta", "pack_si", "pack_size")]:
            editor.edit(main, f"fun demo() {{ {prefix} }}\n")
            items = editor.complete(prefix, name)
            assert items and all(item["additionalTextEdits"][0]["newText"].strip() == "import " + namespace for item in items), items
            editor.edit(main, f"import {namespace}\nfun demo() {{ {prefix} }}\n")
            visible(editor, prefix, name)
        editor.edit(main, "using Word = make_uns\n")
        item, = editor.complete("make_uns", "make_unsigned")
        assert item["additionalTextEdits"][0]["newText"].strip() == "import std.type_traits", item
        editor.edit(main, "import std.type_traits\nusing Word = make_uns\n")
        item, = visible(editor, "make_uns", "make_unsigned")
        assert item["detail"].startswith("using make_unsigned<T>"), item
        editor.edit(main, "struct Parcel { val name: int }\nfun demo(std: Parcel) { std. }\n")
        labels = member_labels(editor, "std.")
        assert "name" in labels and "math" not in labels
    finally:
        editor.close()


def check_rooted_static():
    editor = Editor()
    try:
        editor.edit(library, """namespace storage
class file {
    static fun open(n: int): int = n
    private static fun hidden(): int = 0
    fun read(): int = 2
}
""")
        prefix = "import storage\nfun demo(): int {\n    val file = file()\n    return file.read() + "
        editor.edit(main, prefix + "::file.\n}\n")
        labels = member_labels(editor, "::file.")
        assert "open" in labels and "read" not in labels and "hidden" not in labels, labels
        editor.edit(main, prefix + "::file.open(40)\n}\n")
        visible(editor, "::fi", "file")
        visible(editor, "::file.op", "open")
        assert editor.query("definition", "::fi")["uri"] == library
        assert editor.query("definition", "::file.op")["range"]["start"]["line"] == 2
        assert "open(n: int)" in editor.query("hover", "::file.op")["contents"]["value"]
        assert "n: int" in editor.query("signatureHelp", "::file.open(")["signatures"][0]["label"]
        assert not [d for d in editor.diagnostics[main, editor.versions[main]] if d["severity"] == 1]
        editor.edit(main, prefix + "file.\n}\n")
        labels = member_labels(editor, "file.")
        assert "read" in labels and "open" not in labels, labels
    finally:
        editor.close()


def check_library_visibility():
    editor = Editor()
    try:
        editor.edit(main, "fun demo() { stream_re }\n")
        assert not editor.complete("stream_re", "stream_readable")
        editor.edit(main, "import std.io.device\nfun demo() { stream_re }\n")
        visible(editor, "stream_re", "stream_readable")
        editor.edit(main, "fun demo() { ::std.io.device. }\n")
        visible(editor, "device.", "stream_writable")
        assert not editor.complete("device.", "__stream_buffer")
        editor.edit(main, "import std.network.tcp.device\nfun demo() { ip_end }\n")
        assert not editor.complete("ip_end", "__ip_endpoint")
        editor.edit(main, "import std.network.tcp.device\nfun demo() { __ip_end }\n")
        visible(editor, "__ip_end", "__ip_endpoint")
        editor.edit(library, "namespace custom\nfun jvav_custom(): int = 1\n")
        editor.edit(main, "import custom\nimport std.concurrency.async\nfun demo() { unsafe { jvav_ } }\n")
        visible(editor, "jvav_", "jvav_custom")
        assert not editor.complete("jvav_", "jvav_async_step")
    finally:
        editor.close()


def check_enum_arguments():
    editor = Editor()
    try:
        for prefix, trigger in [("", "("), ("cam", None), (".", "."), (".cam", None), ("kind: ", " "), ("kind: .", ".")]:
            marker = "system_device.devices(" + prefix
            editor.edit(main, "import std.device\nimport std.collections\nfun demo() { " + marker + ") }")
            for phase in ("typing", "bound"):
                if phase == "bound":
                    editor.query("hover", "fun demo")
                result = editor.query("completion", marker, trigger=trigger)
                items = result["items"] if isinstance(result, dict) else result
                camera = [item for item in items if item["label"] == "camera" and item["kind"] == 20]
                assert len(camera) == 1, (phase, marker, items[:4])
                item = camera[0]
                assert item.get("insertText", item["label"]) == ("camera" if "." in prefix else ".camera"), item
                assert item["sortText"].startswith("00"), item
        editor.edit(main, "enum K { camera, can }\nfun use(i: int, k: K) {}\nfun demo() { use(1,) }")
        items = editor.query("completion", "use(1,", trigger=",")
        assert any(item.get("insertText") == ".can" for item in items), items
        editor.edit(main, "enum K { camera, can }\nenum M { camera, manual }\nfun use(k: K) {}\nfun use(m: M) {}\nfun demo() { use() }")
        items = editor.query("completion", "use(", trigger="(")
        assert {item["insertText"] for item in items if item["label"] == "camera"} == {"K.camera", "M.camera"}, items
        assert any(item.get("insertText") == ".manual" for item in items), items
        editor.edit(main, "import std.device\nfun demo() { system_device.devices(kind: .xyz) }")
        editor.query("hover", "fun demo")
        assert not editor.query("completion", "kind: .xyz")
        editor.edit(main, "import std.device\nfun demo() { system_device.devices(.camera) }")
        assert "device_kind.camera" in str(editor.query("hover", "devices(.cam"))
        assert editor.query("definition", "devices(.cam")["uri"].endswith("/device/device.jvav")
        editor.edit(main, "import std.system.graphics\nfun demo(): bool = gpu.adapters().first().support(.metal_depth_bounds) ?: false")
        assert "gpu_feature.metal_depth_bounds" in str(editor.query("hover", "support(.metal_dep"))
        assert editor.query("definition", "support(.metal_dep")["uri"].endswith("/desktop/gpu_features.jvav")
        assert not [issue for issue in editor.diagnostics[main, editor.versions[main]] if issue["severity"] == 1]
    finally:
        editor.close()


def check_completion_context():
    api = "namespace shop\nstruct Cart { val id: int }\nenum Card { cash, debit }\nfun checkout(price: int) = price\n"
    editor = Editor()
    try:
        editor.send("jvav/workspaceFiles", {"reset": True, "files": [{"uri": library, "text": api}]})
        for text, marker in [
            ("fun demo() { val item: shop. }", "item: shop."),
            ("fun demo(n: shop.) {}", "n: shop."),
            ("fun demo(): shop. {}", "demo(): shop."),
            ("struct Bag { val item: shop. }\nfun demo() {}", "item: shop."),
            ("using Basket = shop.\nfun demo() {}", "Basket = shop."),
        ]:
            editor.edit(main, text)
            assert member_labels(editor, marker) == {"Cart", "Card"}, text
        for text, marker in [("fun demo(n:  ) {}", "n: "), ("fun demo() { val item:  }", "item: ")]:
            editor.edit(main, text)
            labels = member_labels(editor, marker)
            assert {"int", "Cart", "Card"} <= labels and not {"checkout", "return", "val", "true", "demo"} & labels, labels
            assert ("mut" in labels) == (marker == "n: "), labels
        editor.edit(main, "fun demo() { val x = shop. }")
        assert {"Cart", "Card", "checkout"} <= member_labels(editor, "= shop.")
        for marker in ("return ", "val n = ", "if (", "1 + ", "price > ", "checkout(", "checkout(price: ", "checkout(1, "):
            editor.edit(main, "fun demo(price: int) { " + marker + " }")
            labels = {item["label"] for item in dot_items(editor, "{ " + marker)}
            assert {"price", "checkout", "false", "unsafe", "while", "if", "do", "return", "move", "typeof"} <= labels and not {"import", "struct", "val", "continue", "break"} & labels, (marker, labels)
        for head in ("if (true)", "while (true)", "for (i in 0..<5)"):
            editor.edit(main, "fun demo() { " + head + " {  } }")
            labels = member_labels(editor, head + " { ")
            assert {"val", "if", "return"} <= labels and not {"import", "struct"} & labels, (head, labels)
            assert labels & {"break", "continue"} == (set() if head.startswith("if") else {"break", "continue"}), (head, labels)
        editor.edit(main, "fun demo() { for (i in 0..<5) {} }")
        visible(editor, "for (i i", "in")
        editor.edit(main, "fun demo(price: int) { val x = sizeof(pr) }")
        visible(editor, "sizeof(pr", "price")
    finally:
        editor.close()


def check_async_iteration():
    editor = Editor()
    try:
        source = """import std.concurrency.async
struct Point(val x: int, val y: int)
async fun read(input: async_receiver<Point>): awaitable<int> {
    val found = for await ([x: left] in input) {
        if (left > 0) break left
    }
    return found ?: 0
}
async fun run(tasks: async_receiver<awaitable<int>>): awaitable<int> {
    return await for await (task in tasks) { break task }!!
}
"""
        editor.edit(main, source)
        hover = editor.query("hover", "break lef")
        assert not editor.diagnostics[main, editor.versions[main]], editor.diagnostics
        assert "left: int" in hover["contents"]["value"], hover
        assert "found: int?" in editor.query("hover", "return fou")["contents"]["value"]
        visible(editor, "for aw", "await")
        visible(editor, "for await (task i", "in")
        visible(editor, "for await ([x: left] i", "in")
        visible(editor, "break lef", "left")
        visible(editor, "break tas", "task")
        assert not editor.complete("return fou", "left")
        target = editor.query("definition", "break lef")
        assert target["range"]["start"] == {"line": 3, "character": source.splitlines()[3].index("left")}, target
    finally:
        editor.close()


def check_member_templates():
    source = """namespace sample
import std.type_traits
struct Parcel { val name: int }
fun T.test_field<T>() = this.name
fun T.test_square<T>() = this * this
fun T.test_missing<T>() = this.missing
fun T.test_guard<T>() {
    if constexpr (is_same<T, int>()) return this * 2
    else return this.name
}
fun T.test_choice<T>() where is_same<T, int>() = this * this
fun T.test_choice<T>() where is_same<T, Parcel>() = this.name
fun T.test_partial<T, U>(other: U) = this.name
fun T.test_open<T, U>(other: U) = this * other
fun T.test_reverse<T, U>(other: U) = other * this
fun T.test_grouped<T, U>(other: U) = (this) * (other)
fun T.test_negate<T, U>(other: U) = -(this)
fun T.test_not<T, U>(other: U) = !this
fun T.test_unknown_op<T, U>(other: U) = -other
fun T.test_sum<T, U>(other: U) = other + this
fun T.test_unknown<T, U>(other: U) = other.missing
fun T.test_branch<T, U>(other: U) {
    if constexpr (is_same<U, int>()) return this * other
    else return this
}
fun T.test_either<T, U>(other: U) where is_same<T, int>() || is_same<U, int>() = this
fun T.test_both<T, U>(other: U) where is_same<U, int>() && is_same<T, int>() = this
fun T.test_always_bad<T, U>(other: U) where is_same<T, Parcel>() = this.missing
fun T.test_uses_arg<T>(other: T): int where requires { other.name: int } = 1
fun T.test_unknown_arg<T, U>(other: U): int where requires { other.name: int } = 1
fun test_needs_field<T>(value: T): int where requires { value.name: int } = 1
fun test_free<T>(value: T) = value.name
fun test_inferred(value) = value.name
fun bad<T>(value: T) = value.missing
fun T.test_first<T>() = bad(this)
fun T.test_second<T>() = bad(this)
"""
    editor = Editor()
    try:
        for typ, want, math in [
            ("Parcel", {"field", "guard", "choice", "partial", "uses_arg", "needs_field", "free", "inferred"}, set()),
            ("int", {"square", "guard", "choice", "both", "open", "reverse", "grouped", "negate", "sum"}, {"abs", "is_even"}),
            ("double", {"square", "open", "reverse", "grouped", "negate", "sum"}, {"abs", "sqrt"}),
            ("bool", {"not"}, set()),
            ("string", {"sum"}, set()),
        ]:
            editor.edit(main, source + "fun demo(p: " + typ + ") { p. }\n")
            labels = member_labels(editor, "p.")
            tests = {name.removeprefix("test_") for name in labels if name.startswith("test_")}
            assert tests == want | {"either", "unknown_arg", "unknown", "unknown_op", "branch"}, (typ, tests)
            assert labels & {"abs", "sqrt", "is_even"} == math, (typ, labels)
            assert all("while checking" not in d["message"] for d in editor.diagnostics[main, editor.versions[main]])
    finally:
        editor.close()


def check_entry_point_members():
    # The receiver's module also contains main. The private template probe
    # needs its signature, while the actual project needs its control flow.
    source = """struct Parcel { val name: int }
fun T.read_name<T>() = this.name
fun T.square<T>() = this * this
fun T.missing<T>() = this.missing
fun T.combine<T, U>(other: U) = this * other
fun main(): int {
    val parcel = Parcel(1)
    return 0
}
"""
    editor = Editor()
    try:
        doc = {"textDocument": {"uri": main}}
        for text in (source, source.replace("    return 0\n", "")):
            editor.edit(main, text)
            assert editor.send("textDocument/codeLens", doc, True) == []
            assert not any(d["severity"] == 1 for d in editor.diagnostics[main, editor.versions[main]])
            editor.edit(main, text.replace("Parcel(1)", "Parcel(1)\n    parcel."))
            labels = member_labels(editor, "parcel.", "fun main")
            assert {"name", "read_name"} <= labels and not {"combine", "square", "missing", "abs"} & labels, labels

        # Only a real call should contribute an instance, hint and rewrite.
        call = source.replace("return 0", "return parcel.read_name()")
        editor.edit(main, call)
        site = call.split("parcel.read_name")[0]
        pos = {"line": site.count("\n"), "character": len(site.split("\n")[-1]) + len("parcel.")}
        region = {"start": {"line": 0, "character": 0}, "end": {"line": call.count("\n"), "character": 0}}
        assert editor.send("textDocument/codeLens", doc, True)
        hints = editor.send("textDocument/inlayHint", dict(doc, range=region), True)
        assert any(h["label"] == "<Parcel>" for h in hints), hints
        actions = editor.send("textDocument/codeAction", dict(doc, range={"start": pos, "end": pos}, context={"diagnostics": []}), True)
        assert any(edit["newText"] == "<Parcel>" for a in actions for edit in a.get("edit", {}).get("changes", {}).get(main, [])), actions
    finally:
        editor.close()


def check_literal_members():
    source = """import std.type_traits
struct Parcel { val name: int }
fun T.for_int<T>() where is_same<T, int>() = this
fun T.for_long<T>() where is_same<T, int64>() = this
fun as_byte(value: uint8) = value
fun read_value(value: view int) = value
fun write_value(value: mut int) { value = 1 }
fun use_number(value: int) = value
fun demo() {
    val parcel = Parcel(1)
    parcel.combine
    EXPR
}
"""
    editor = Editor()
    try:
        def at(expr):
            editor.edit(main, source.replace("EXPR", expr))
            return member_labels(editor, "    " + expr)

        integer = at("1.")
        assert {"abs", "is_even", "for_int", "as_byte", "use_number", "read_value"} <= integer, integer
        assert not {"sqrt", "acos", "for_long", "Parcel", "demo", "write_value"} & integer, integer
        assert "import std.math" in str(editor.complete("    1.", "abs")[0]["additionalTextEdits"])
        editor.query("hover", "fun demo")
        editor.edit(main, source.replace("Parcel(1)", "Parcel(2)").replace("EXPR", "1."))
        assert {item["label"] for item in dot_items(editor, "    1.")} == integer
        for expr in ("1.ab", "1.e", "(1).", "0xff.", "1 .", "1 + 1.", "1."):
            assert at(expr) == integer, expr
        assert "as_byte" not in at("256.")
        assert "for_int" in at("2147483647.")
        large = at("2147483648.")
        assert "for_long" in large and "for_int" not in large, large
        assert large == at("(2147483648).")
        for expr in ("1.0.", "1e3.", ".5."):
            labels = at(expr)
            assert {"abs", "acos"} <= labels and not {"is_even", "for_int", "as_byte"} & labels, (expr, labels)
        for expr in ("1", "1.25", "1.e3", "1.E-3", "0..", "0..<", "no_such_call().", "(unknown)."):
            assert not at(expr), expr
        for expr in ("1.", "1.e", "1.e3", "1.", "1.5", "1."):
            editor.edit(main, source.replace("EXPR", expr))
            labels = {item["label"] for item in dot_items(editor, "    " + expr)}
            assert labels == (integer if expr in ("1.", "1.e") else set()), (expr, labels)
    finally:
        editor.close()


def check_receiver_storage():
    source = """struct Parcel {
    var weight: int
    fun change() { this.weight = 0 }
    fun inspect() = this.weight
}
fun read_value(n: view int) = n
fun write_value(n: mut int) { n = 4 }
fun as_byte(n: uint8) = n
fun choose(n: mut int) = 1
fun choose(n: int64) = 2
fun mutate(p: mut Parcel) { p.weight = 1 }
fun look(p: view Parcel) = p.weight
fun factory() = Parcel(1)
fun demo() {
    val fixed = 1
    var counter = 1
    val item = factory()
    var other = factory()
    EXPR
}
"""
    editor = Editor()
    try:
        for expr, want in [("item.", {"weight", "inspect", "look"}), ("other.", {"weight", "change", "inspect", "mutate", "look"}),
                           ("factory().", {"weight", "change", "inspect", "look"}), ("(item).", {"weight", "inspect", "look"}),
                           ("counter.", {"write_value", "read_value", "choose"}), ("fixed.", {"read_value", "as_byte", "choose"}),
                           ("1.", {"as_byte", "choose", "read_value"}), ("counter.", {"write_value", "read_value", "choose"})]:
            editor.edit(main, source.replace("EXPR", expr))
            labels = member_labels(editor, "    " + expr)
            relevant = labels & {"weight", "change", "inspect", "mutate", "look", "read_value", "write_value", "as_byte", "choose"}
            assert relevant == want, (expr, relevant, want)
    finally:
        editor.close()


def check_dependent_receivers():
    source = """import std.type_traits
fun use_ptr<T>(value: T*) = 1
fun use_view<T>(value: view T*) = 1
fun use_indirect<T>(value: T**) = 1
fun use_other<T, U>(value: T*, other: U) = 1
fun use_integer<T>(value: T*) where is_same<T, int>() = 1
fun use_wrong<T>(value: T*) = value.missing
fun use_partial<T, U>(value: T*, other: U) where is_same<T, int>() && is_same<U, bool>() = 1
fun use_possible<T, U>(value: T*, other: U) where is_same<T, int>() || is_same<U, bool>() = 1
fun use_same<T>(callback: (T) -> T) = 1
fun use_any<T, U>(callback: (T) -> U) = 1
fun use_predicate<T>(callback: (T) -> bool) = 1
fun use_flag<T>(callback: (bool) -> T) = 1
fun demo(x: int, p: int*, pp: int**, f: (int) -> int, g: (int) -> bool) {
    EXPR
}
"""
    editor = Editor()
    try:
        pointers = {"use_ptr", "use_view", "use_other", "use_possible"}
        for name, want in [("p", pointers | {"use_integer", "use_partial"}), ("pp", pointers | {"use_indirect"}), ("x", set()),
                           ("f", {"use_same", "use_any"}), ("g", {"use_any", "use_predicate"})]:
            editor.edit(main, source.replace("EXPR", name + "."))
            labels = member_labels(editor, "    " + name + ".")
            assert {label for label in labels if label.startswith("use_")} == want, (name, labels)
        editor.edit(main, source.replace("EXPR", "discard p.use_ptr()\n    discard p.use_partial(true)\n    discard pp.use_possible(true)\n    discard f.use_same()\n    discard g.use_predicate()"))
        editor.query("hover", "fun demo")
        assert not [d for d in editor.diagnostics[main, editor.versions[main]] if d["severity"] == 1]
    finally:
        editor.close()


def check_trailing_block_members():
    editor = Editor()
    try:
        source = "import std.network\nimport std.collections\nfun demo() {\n    val x = network_interface.interfaces()\n        .map { it.statistics() }"
        rooted = source.replace("fun demo()", "fun demo(network_interface: int)").replace("= network_interface.", "= ::network_interface.")
        filtered = "\n        .filter { it.send_speed != null }"
        for chain in (source, source + filtered, rooted, rooted + filtered):
            for suffix in ("\n        .", "", ".", ".fi"):
                editor.edit(main, chain + suffix + "\n}\n")
                if not suffix:
                    editor.query("hover", "val x")
                    continue
                marker = "}" + suffix
                # Unimported extensions can arrive later. The actual receiver
                # and its element type must already be right on the first key.
                early = dot_items(editor, marker)
                editor.query("hover", "fun demo")
                for items in (early, dot_items(editor, marker)):
                    labels = {item["label"] for item in items}
                    assert {"first", "count", "filter"} <= labels and not labels & {"size", "addresses", "gateways", "send_speed"}, labels
                    assert any("network_statistics" in item["detail"] for item in items if item["label"] == "first")
        editor.edit(main, source.replace("it.statistics()", "it.") + "\n}\n")
        assert "addresses" in member_labels(editor, "it.")
        editor.edit(main, "struct Parcel { val cost: int }\nfun wrap(f: (int) -> int): Parcel = Parcel(f(3))\nfun demo() { wrap { n -> n * 2 }. }\n")
        assert "cost" in member_labels(editor, "}.")
    finally:
        editor.close()


def check_factory_members():
    editor = Editor()
    try:
        original = "import std.cryptography\nfun demo() { x25519.create() }\n"
        editor.edit(main, original.replace("create()", "create()."))
        cold = member_labels(editor, "x25519.create().")
        assert "public_key" in cold and not cold & {"abs", "sqrt", "is_even", "as_bytes"}, cold
        editor.edit(main, original)
        editor.query("hover", "fun demo")
        for suffix in (".", ".pu", "."):
            marker = "x25519.create()" + suffix
            editor.edit(main, original.replace("x25519.create()", marker))
            labels = member_labels(editor, marker)
            assert "public_key" in labels and not labels & {"abs", "sqrt", "is_even", "as_bytes"}, labels
            if suffix == ".":
                assert labels == cold, labels
        editor.edit(main, "import std.cryptography\nfun demo(p: string) { p. }\n")
        assert "as_bytes" in member_labels(editor, "p.")
    finally:
        editor.close()


def check_receiver_changes():
    editor = Editor()
    try:
        # An unrelated visible function must not turn the local preview
        # into a premature, incomplete answer after a change of type.
        source = """namespace sample
import std.type_traits
fun T.only_int<T>() where is_same<T, int>() = this
fun identity<T>(value: T) = value
fun demo() {
    val x = INITIAL
    x.
}
"""
        for value, want, avoid in [("123", "only_int", "sqrt"), ("1.25", "sqrt", "only_int"),
                                   ('"abc"', "contains", "abs"), ("false", "identity", "only_int"), ("123", "is_even", "sqrt")]:
            editor.edit(main, source.replace("INITIAL", value))
            labels = member_labels(editor, "x.")
            assert want in labels and avoid not in labels, (value, labels)
        source = """namespace sample
import std.type_traits
struct Box<T> { val value: T }
fun Box<T>.my_number<T>() where is_same<T, int>() = this.value * 2
fun Box<T>.my_invalid<T>() = this.value.missing
fun Box<T>.my_value<T>() = this.value
fun T.my_generic<T>() = this.value
fun demo(box: Box<ELEMENT>) { box. }
"""
        for element in ("int", "double"):
            editor.edit(main, source.replace("ELEMENT", element))
            labels = member_labels(editor, "box.")
            assert {"value", "my_value", "my_generic"} <= labels and not {"my_invalid", "abs"} & labels, labels
            assert ("my_number" in labels) == (element == "int"), labels
    finally:
        editor.close()


def check_indexed_members():
    editor = Editor()
    try:
        editor.edit(library, """namespace pricing
import std.type_traits
fun charge(n: int, count: int): int = n * count
fun lookup(n: string): int = 1
fun lookup(n: int): int = n
fun first_tag<T>(n: T) = n.tag
fun only_int<T>(n: T) where is_same<T, int>() = n
fun waiting<T, U>(n: T, other: U) = other.tag
fun needs_bool(n: bool) = n
fun empty() = 1
private fun implementation(n: int) = n
fun local_only(n: int) = n
""")
        editor.edit(root + "/other.jvav", "namespace other\nfun charge(n: int, count: int) = n + count\n")
        source = "namespace sample\nfun local_only(n: bool) = n\nfun demo(n: int) { discard n. }\n"
        editor.edit(main, source)
        labels = member_labels(editor, "n.")
        assert {"charge", "lookup", "only_int", "waiting"} <= labels, labels
        assert not {"local_only", "first_tag", "needs_bool", "empty", "implementation"} & labels, labels
        candidates = editor.complete("n.", "charge")
        assert sorted(item["labelDetails"]["description"] for item in candidates) == ["other", "pricing"], candidates
        selected = next(item for item in candidates if item["labelDetails"]["description"] == "pricing")
        edit, = selected["additionalTextEdits"]
        assert edit["newText"] == "\nimport pricing" and edit["range"]["start"] == {"line": 0, "character": 16}, edit
        editor.edit(main, source.replace("namespace sample", "namespace sample" + edit["newText"]).replace("n. }", "n.charge(2) }"))
        editor.query("hover", "n.cha")
        assert not [d for d in editor.diagnostics[main, editor.versions[main]] if d.get("severity") == 1]
        visible, = editor.complete("n.cha", "charge")
        assert "additionalTextEdits" not in visible, visible
    finally:
        editor.close()


def check_extension_edits():
    editor = Editor()
    try:
        editor.edit(main, "namespace sample\nstruct Parcel { val name: int }\nfun demo(p: Parcel) { p. }\n")
        for field in ("missing", "name", "missing"):
            editor.edit(library, "namespace extensions\nfun T.read_name<T>() = this." + field + "\n")
            labels = member_labels(editor, "p.")
            assert ("read_name" in labels) == (field == "name"), labels
        for field in ("name", "missing", "name"):
            editor.edit(main, "namespace sample\nstruct Parcel { val name: int }\nfun T.local_read<T>() = this." + field + "\nfun demo(p: Parcel) { p. }\n")
            labels = member_labels(editor, "p.")
            assert ("local_read" in labels) == (field == "name"), labels
    finally:
        editor.close()


if __name__ == "__main__":
    check_typing()
    check_import_prefix()
    check_invalidation()
    check_namespaces()
    check_rooted_static()
    check_library_visibility()
    check_reflected_alias()
    check_enum_arguments()
    check_completion_context()
    check_async_iteration()
    check_member_templates()
    check_entry_point_members()
    check_literal_members()
    check_receiver_storage()
    check_dependent_receivers()
    check_trailing_block_members()
    check_factory_members()
    check_receiver_changes()
    check_indexed_members()
    check_extension_edits()
