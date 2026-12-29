"""Check native callback types, field calls and layout queries through JSON-RPC."""

import json
import subprocess
import sys

TYPES = "file:///callbacks/types.jvav"
MAIN = "file:///callbacks/main.jvav"
declarations = """namespace native
union word {
    var full: uint32
    var half: uint16
}
pack(1) struct header {
    var prefix: uint8
    var value: word
}
alignas(16) struct driver_object {
    var tag: uint8
    var data: header
    var unload: unload_fn
    var op: (int, count: int) -> int
}
using unload_fn = extern "system" (driver_object*) -> void
using binary_op = (first: int, second: int) -> int
using operation = binary_op
"""
source = """import native
fun unload(_driver: driver_object*) { }
fun plus(a: int, b: int): int { return a + b }
fun factory(_note: string): binary_op { return plus }
fun run(driver: driver_object*, op: binary_op, finish: () -> void): int {
    unsafe {
        driver.unload = unload
        driver.unload(driver)
        driver.op = plus
        val local: operation = op
        val a = op(1, 2)
        val b = local(3, 4)
        val c = driver.op(5, 6)
        val d = factory("🌱")(7, 8)
        finish()
        return a + b + c + d
    }
}
fun offset(): usize { return offsetof(driver_object, data.value.half) }
"""
requests = []
documents = {}


def send(method, params, key=None):
    message = {"jsonrpc": "2.0", "method": method, "params": params}
    if key is not None:
        message["id"] = key
    body = json.dumps(message).encode()
    requests.append(b"Content-Length: %d\r\n\r\n" % len(body) + body)


def change(text, uri=MAIN):
    version = documents.get(uri, (0, ""))[0] + 1
    documents[uri] = version, text
    document = {"uri": uri, "version": version}
    if version == 1:
        send("textDocument/didOpen", {"textDocument": dict(document, languageId="jvav", text=text)})
    else:
        send("textDocument/didChange", {"textDocument": document, "contentChanges": [{"text": text}]})
    return version


def query(key, method, after="", uri=MAIN):
    text = documents[uri][1]
    prefix = text[:text.index(after) + len(after)]
    column = len(prefix.split("\n")[-1].encode("utf-16-le")) // 2
    params = {"textDocument": {"uri": uri}, "position": {"line": prefix.count("\n"), "character": column}}
    if method == "references":
        params["context"] = {"includeDeclaration": True}
    if method == "completion" and after[-1] in "(,.":
        params["context"] = {"triggerKind": 2, "triggerCharacter": after[-1]}
    send("textDocument/" + method, params, key)


send("initialize", {"locale": "en"}, "init")
send("initialized", {})
change(declarations, TYPES)
change(source)
query("record", "hover", "struct driver_object", TYPES)
query("type", "definition", 'system" (driver_ob', TYPES)
query("alias", "definition", "var unload: unload_fn", TYPES)
query("named", "hover", "first", TYPES)
query("inline", "hover", "var op", TYPES)
query("packed", "signatureHelp", "pack(", TYPES)
query("aligned", "signatureHelp", "alignas(", TYPES)
query("types", "completion", "var op: (int,", TYPES)
query("type-tokens", "semanticTokens/full", uri=TYPES)
query("tokens", "semanticTokens/full")
query("field", "hover", "driver.unload")
query("write", "definition", "driver.unload")
query("call", "definition", "driver.unload = unload\n        driver.unload")
query("address", "definition", "driver.unload = unload")
query("references", "references", "driver.unload")
query("local", "definition", "b = local")
query("argument", "definition", "a = op")
query("fields", "completion", "driver.")
query("locals", "completion", "val b = loc")
query("query", "hover", "offsetof")
query("path", "definition", "data.value")
query("nested", "completion", "data.value.")
for key, fragment in (("layout", "offsetof(driver_object,"), ("field-call", "driver.unload("), ("parameter", "op(1,"),
                      ("variable", "local(3,"), ("direct", "driver.op(5,"), ("factory", 'factory("🌱")(7,'), ("empty", "finish(")):
    query(key, "signatureHelp", fragment)

wrong = change(source.replace("driver.unload(driver)", "driver.unload()"))
query("wrong", "signatureHelp", "driver.unload(")
change("import native\nfun offset(): usize { return offsetof(driver_object, data.) }")
query("partial-path", "completion", "data.")
change('import native\nusing test = extern "system" (')
query("partial-type", "completion", 'system" (')
change("import native\nfun run(driver: driver_object*) { unsafe { driver.unload(")
query("partial-call", "signatureHelp", "driver.unload(")
change("fun pack(x: int): int { return x }\nfun use(): int { return pack(2) }")
query("ordinary", "signatureHelp", "return pack(")
change("fun run() { val op = 4\n    op(3) }")
query("non-callable", "signatureHelp", "op(")
restored = change(source)
query("restored", "signatureHelp", "driver.unload(")
send("shutdown", {}, "end")
send("exit", {})

response = subprocess.run([sys.argv[1]], input=b"".join(requests), capture_output=True, check=True, timeout=60)
replies = {}
diagnostics = {}
data = response.stdout
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    size = int(header.split(b":")[1])
    message = json.loads(data[:size])
    data = data[size:]
    if "id" in message:
        assert "error" not in message, message
        replies[message["id"]] = message["result"]
    elif message["method"] == "textDocument/publishDiagnostics":
        params = message["params"]
        diagnostics[params["uri"], params["version"]] = params["diagnostics"]


def items(key):
    result = replies[key]
    return {item["label"]: item for item in (result["items"] if isinstance(result, dict) else result)}


def active_label(key):
    signature = replies[key]["signatures"][0]
    start, end = signature["parameters"][signature["activeParameter"]]["label"]
    return signature["label"].encode("utf-16-le")[2 * start:2 * end].decode("utf-16-le")


def tokens(key, text):
    legend = replies["init"]["capabilities"]["semanticTokensProvider"]["legend"]["tokenTypes"]
    data = replies[key]["data"]
    lines = text.splitlines()
    line = column = 0
    result = set()
    for i in range(0, len(data), 5):
        rows, offset, size, kind, _ = data[i:i + 5]
        line += rows
        column = offset if rows else column + offset
        token = lines[line].encode("utf-16-le")[2 * column:2 * (column + size)].decode("utf-16-le")
        result.add((token, legend[kind]))
    return result


for key in ((TYPES, 1), (MAIN, 1), (MAIN, restored)):
    assert diagnostics[key] == [], diagnostics[key]
assert any("wrong number" in error["message"] for error in diagnostics[MAIN, wrong])
assert "Alignment 16 bytes" in replies["record"]["contents"]["value"]
assert 'extern "system" (native.driver_object*) -> void' in replies["field"]["contents"]["value"]
assert "first: int" in replies["named"]["contents"]["value"]
assert "count: int" in replies["inline"]["contents"]["value"]
assert replies["packed"]["signatures"][0]["label"] == "pack(bytes)"
assert replies["aligned"]["signatures"][0]["label"] == "alignas(bytes)"
assert replies["write"] == replies["call"] and replies["write"]["uri"] == TYPES
assert len(replies["references"]) == 3
for key, text, name in (("type", declarations, "struct driver_object"), ("alias", declarations, "using unload_fn"),
                        ("address", source, "fun unload"), ("path", declarations, "var value"),
                        ("argument", source, "op: binary_op"), ("local", source, "val local")):
    assert replies[key]["range"]["start"]["line"] == text[:text.index(name)].count("\n"), key
assert {"int", "binary_op", "driver_object"} <= items("types").keys()
assert "driver_object" in items("partial-type")
assert "extern" in items("fields")["unload"]["detail"]
assert "(int, int) -> int" in items("locals")["local"]["labelDetails"]["detail"]
assert set(items("partial-path")) == {"prefix", "value"}
assert set(items("nested")) == {"full", "half"}
assert all(item["labelDetails"]["description"] == "byte offset 2" for item in items("nested").values())
assert "// 2" in replies["query"]["contents"]["value"]
assert replies["layout"]["activeParameter"] == 1
assert active_label("field-call") == "native.driver_object*"
assert active_label("parameter") == active_label("variable") == "second: int"
assert active_label("direct") == "count: int"
assert active_label("factory") == "int"
assert replies["empty"]["signatures"][0]["parameters"] == []
assert replies["wrong"] == replies["partial-call"] == replies["restored"] == replies["field-call"]
assert replies["ordinary"]["signatures"][0]["label"].startswith("fun pack(")
assert replies["non-callable"] is None
assert {("binary_op", "type"), ("first", "parameter"), ("alignas", "keyword"), ("pack", "keyword"), ("union", "keyword")} <= tokens("type-tokens", declarations)
assert {("op", "function"), ("local", "function"), ("unload", "property"), ("offsetof", "function"), ("half", "property")} <= tokens("tokens", source)
