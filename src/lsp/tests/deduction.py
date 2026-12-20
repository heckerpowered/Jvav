"""Exercise abbreviated template navigation and cross-file result inference over stdio."""

import json
import subprocess
import sys


requests = []
documents = {}


def send(method, params, key=None):
    message = {"jsonrpc": "2.0", "method": method, "params": params}
    if key is not None:
        message["id"] = key
    body = json.dumps(message).encode()
    requests.append(b"Content-Length: %d\r\n\r\n" % len(body) + body)


def edit(uri, text):
    version = documents.get(uri, (0, ""))[0] + 1
    documents[uri] = version, text
    doc = {"uri": uri, "version": version}
    if version == 1:
        send("textDocument/didOpen", {"textDocument": dict(doc, languageId="jvav", text=text)})
    else:
        send("textDocument/didChange", {"textDocument": doc, "contentChanges": [{"text": text}]})


def query(key, uri, after, method="hover"):
    version, text = documents[uri]
    prefix = text[:text.index(after) + len(after)]
    position = {"line": prefix.count("\n"), "character": len(prefix.split("\n")[-1])}
    send("textDocument/" + method, {"textDocument": {"uri": uri, "version": version}, "position": position}, key)


main = "file:///deduction/main.jvav"
origin = "file:///deduction/origin.jvav"
middle = "file:///deduction/middle.jvav"
send("initialize", {"locale": "en"}, "init")
send("initialized", {})
edit(main, """namespace demo
fun first(a, b) = a
fun foo(a, b, c) { return 1 }
fun count() = first(b: false, a: 42)
fun flag() = first(true, 0)
fun use() = foo(1, "ab", false)
fun sink() {}
fun ping() = sink()
fun common(c: bool, a: int, b: uint32) {
    if (c) return a
    return b
}
""")
query("integer", main, "count() = fir")
query("boolean", main, "flag() = fir")
query("primary", main, "fun fir")
query("different", main, "fun first(a")
query("single", main, "fun foo(a")
query("definition", main, "count() = fir", "definition")
query("named", main, "count() = first(b: false, a: ", "signatureHelp")
query("other", main, "flag() = first(true, ", "signatureHelp")
query("void", main, "fun pi")
query("common", main, "fun com")
edit(origin, "namespace base\nfun value() = 1")
edit(middle, "namespace link\nimport base\nfun forward() = value()")
edit(main, "namespace demo\nimport link\nfun user() = forward()")
query("before", main, "fun us")
edit(origin, "namespace base\nfun value() = false")
query("after", main, "fun us")
edit(origin, "namespace base\nfun value() = 42")
query("restored", main, "fun us")
send("shutdown", {}, "end")
send("exit", {})

response = subprocess.run([sys.argv[1]], input=b"".join(requests), capture_output=True, timeout=60, check=True)
data = response.stdout
replies = {}
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    size = int(header.split(b":")[1])
    message = json.loads(data[:size])
    data = data[size:]
    if "id" in message:
        assert "error" not in message, message
        replies[message["id"]] = message["result"]
    elif message["method"] == "textDocument/publishDiagnostics":
        assert not any(issue["severity"] == 1 for issue in message["params"]["diagnostics"]), message


def hover(key):
    return replies[key]["contents"]["value"]


for key, expected in (("integer", "fun first(a: int, b: bool): int"), ("boolean", "fun first(a: bool, b: int): bool")):
    assert expected in hover(key) and "Inferred template arguments" not in hover(key), hover(key)
    assert expected in hover("primary"), hover("primary")
assert "a: int" in hover("single")
assert "int" in hover("different") and "bool" in hover("different")
assert replies["definition"]["uri"] == main
assert replies["definition"]["range"]["start"] == {"line": 1, "character": 4}
assert replies["named"]["activeParameter"] == 0
assert replies["other"]["activeParameter"] == 1
assert "a: int, b: bool): int" in replies["named"]["signatures"][0]["label"]
assert "a: bool, b: int): bool" in replies["other"]["signatures"][0]["label"]
assert "ping(): void" in hover("void")
assert "Output space:     0" in hover("void")
assert "): bitint(33)" in hover("common")
for key, expected in (("before", "int"), ("after", "bool"), ("restored", "int")):
    assert f"user(): {expected}" in hover(key), hover(key)
