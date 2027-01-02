"""Check overload selection, signature help and cross-file updates in one LSP session."""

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


def query(key, uri, after, method="hover", **options):
    version, text = documents[uri]
    prefix = text[:text.index(after) + len(after)]
    position = {"line": prefix.count("\n"), "character": len(prefix.split("\n")[-1].encode("utf-16-le")) // 2}
    send("textDocument/" + method, {"textDocument": {"uri": uri, "version": version}, "position": position, **options}, key)


main = "file:///overloads/main.jvav"
origin = "file:///overloads/origin.jvav"
middle = "file:///overloads/middle.jvav"
send("initialize", {"locale": "en"}, "init")
send("initialized", {})
edit(origin, """namespace tools
fun pick(amount: int64) = 42
fun pick(flag: bool) = !flag
""")
edit(main, """namespace app
import tools
fun use() = pick(3)
fun flag() = pick(false)
fun choose(number: int, active: bool) = 1
fun choose(active: bool, number: int64) = 2.0
fun named() = choose(active: false, number: 42)
fun pointer() {
    val f: (bool) -> bool = pick
    return f(true)
}
""")
query("before", main, "fun us")
query("flag", main, "flag() = pi")
query("jump", main, "flag() = pi", "definition")
query("address", main, "bool = pi", "definition")
query("signatures", main, "flag() = pick(", "signatureHelp")
query("named", main, "number: 4", "signatureHelp")
query("complete", main, "flag() = pi", "completion")
query("references", main, "flag() = pi", "references", context={"includeDeclaration": True})
query("parameter", main, "false, num", "definition")
edit(middle, "namespace tools\nfun pick(value: int) = 1.0")
query("added", main, "fun us")
query("definition", main, "use() = pi", "definition")
query("three", main, "use() = pick(", "signatureHelp")
edit(middle, "namespace tools\nfun other() = 1.0")
query("removed", main, "fun us")
query("restored", main, "use() = pi", "definition")
edit(main, 'namespace app\nimport tools\nfun invalid() = pick("a")')
query("bad", main, "invalid() = pick(", "signatureHelp")
query("bad_definition", main, "invalid() = pi", "definition")
edit(main, "namespace app\nimport tools\nfun incomplete() = pick(")
query("typing", main, "incomplete() = pick(", "signatureHelp")
edit(main, """namespace app
fun pick(x: int) = true
fun pick(x) = x
fun use() = pick(1)
fun value() = pick(false)
""")
query("concrete", main, "use() = pi", "definition")
query("generic", main, "value() = pi", "definition")
query("generic_help", main, "value() = pick(", "signatureHelp")
edit(main, """namespace app
fun pick(x: int) = 2
fun pick(x: bool) = true
fun wrapper(x) = pick(x)
fun number() = wrapper(3)
fun flag() = wrapper(true)
""")
query("inside", main, "wrapper(x) = pi")
query("definitions", main, "wrapper(x) = pi", "definition")
query("instances", main, "wrapper(x) = pick(", "signatureHelp")
edit(main, """namespace app
struct box {
    val n: int
    fun read(v: int) = v
    fun read(v: bool) = v
}
fun int.test(v: bool) = 1
fun int.test(v: int) = false
fun instance(b: box) = b.read(true)
fun extension(n: int) = n.test(1)
""")
for key, name in (("method", "b.read"), ("extension", "n.test")):
    query(key, main, name + "(", "signatureHelp")
    query(key + "_definition", main, name, "definition")
edit(main, documents[main][1].replace("b.read(true)", 'b.read("a")').replace("n.test(1)", 'n.test("a")'))
for key, name in (("method", "b.read"), ("extension", "n.test")):
    query(key + "_bad", main, name + "(", "signatureHelp")
    query(key + "_bad_definition", main, name, "definition")
calls = """class parent { fun write(x: int): int = x }
class child : parent() { fun write(x: double): int = 10 }
fun run(w: child, spare: int) {
    discard w.write(42)
    discard w.write(43)
}
"""
one = calls.replace("fun run", "[shutup(.unused_parameter)] fun run").replace("discard w.write(42)", "[shutup(.base_exact_match)] discard w.write(42)")
both = calls.replace("fun run", "[shutup(.base_exact_match, unused_parameter)] fun run")
expected = {}
for source, lines in ((calls, [3, 4]), (one, [4]), (both, []), (calls, [3, 4])):
    edit(main, source)
    version = documents[main][0]
    expected[version] = lines
    query(f"warning-{version}", main, "w.write(43")
send("shutdown", {}, "end")
send("exit", {})

response = subprocess.run([sys.argv[1]], input=b"".join(requests), capture_output=True, timeout=60, check=True)
data = response.stdout
replies = {}
errors = []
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
        issues = params["diagnostics"]
        errors.extend(issue for issue in issues if issue["severity"] == 1)
        if params["uri"] == main and params["version"] in expected:
            lines = expected.pop(params["version"])
            exact = [issue for issue in issues if issue.get("code") == "base-exact-match"]
            assert [issue["range"]["start"]["line"] for issue in exact] == lines, issues
            assert all(issue["severity"] == 2 and len(issue["relatedInformation"]) == 2 for issue in exact)
            assert any(issue.get("code") == "unused-parameter" and issue["range"]["start"]["line"] == 2 for issue in issues) == (len(lines) == 2)
assert not expected, expected


def hover(key):
    return replies[key]["contents"]["value"]


def location(hit):
    return hit["uri"], hit["range"]["start"]["line"]


assert "fun use(): int" in hover("before")
assert "fun pick(flag: bool): bool" in hover("flag")
assert location(replies["jump"]) == location(replies["address"]) == (origin, 2)
assert {location(hit) for hit in replies["references"]} == {(main, 3), (main, 8), (origin, 2)}
assert location(replies["parameter"]) == (main, 4)
choices = replies["signatures"]
assert choices["signatures"][choices["activeSignature"]]["label"] == "fun pick(flag: bool): bool"
assert [item["activeParameter"] for item in replies["named"]["signatures"]] == [0, 1]
items = replies["complete"]
if isinstance(items, dict):
    items = items["items"]
assert len([item for item in items if item["label"] == "pick"]) == 2
assert "$overload" not in json.dumps(replies)
assert "fun use(): double" in hover("added")
assert location(replies["definition"]) == (middle, 1)
assert len(replies["three"]["signatures"]) == 3
assert "fun use(): int" in hover("removed")
assert location(replies["restored"]) == (origin, 1)
for key in ("signatures", "bad", "typing"):
    assert {item["label"] for item in replies[key]["signatures"]} == {"fun pick(amount: int64): int", "fun pick(flag: bool): bool"}
assert location(replies["concrete"]) == (main, 1)
assert location(replies["generic"]) == (main, 2)
assert len(replies["generic_help"]["signatures"]) == 2
assert {location(hit) for hit in replies["definitions"]} == {(main, 1), (main, 2)}
assert {item["label"] for item in replies["instances"]["signatures"]} == {"fun pick(x: int): int", "fun pick(x: bool): bool"}
assert "fun pick(x: int): int" in hover("inside") and "fun pick(x: bool): bool" in hover("inside")
assert replies["bad_definition"] is None
for key, line in (("method", 4), ("extension", 7)):
    assert location(replies[key + "_definition"]) == (main, line)
    assert replies[key + "_bad_definition"] is None
    selected = [item["label"] for item in replies[key]["signatures"]]
    assert len(selected) == 2 and "v: bool" in selected[0 if key == "method" else 1]
    assert {item["label"] for item in replies[key + "_bad"]["signatures"]} == set(selected)
mismatch = next(issue for issue in errors if "no matching overload for 'pick' with arguments (string)" in issue["message"])
assert {location(note["location"]) for note in mismatch["relatedInformation"]} == {(origin, 1), (origin, 2)}
assert all("no matching overload" in issue["message"] or "expected ')'" in issue["message"] for issue in errors), errors
