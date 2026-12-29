"""Exercise closure scopes and call signatures through an incremental LSP session."""

import json
import subprocess
import sys

URI = "file:///closures/main.jvav"
program = """fun make(seed: int): (int) -> int = { delta -> seed + delta }
fun apply(op: (int) -> int, input: int): int = op(input)
fun demo(seed: int): int {
    val bias = seed + 1
    val adjust = { value: int, extra: int -> value + extra + bias }
    val pick: (int) -> int = { seed -> seed + 1 }
    val thunk: () -> int = { -> bias }
    val wrapped = { v: int -> adjust(v, seed) }
    val nested: (int) -> (int) -> int = { first -> { last -> seed + first + last } }
    val stored_values = { seed, bias }
    val result = apply({ n -> n + bias }, 2)
    return adjust(3, 4) + pick(5) + thunk() + wrapped(6) + nested(7)(8) + stored_values[0] + result
}
"""
requests = []
version = 0


def send(method, params, key=None):
    data = {"jsonrpc": "2.0", "method": method, "params": params}
    if key is not None:
        data["id"] = key
    body = json.dumps(data).encode()
    requests.append(b"Content-Length: %d\r\n\r\n" % len(body) + body)


def change(text):
    global source, version
    source = text
    version += 1
    document = {"uri": URI, "version": version}
    if version == 1:
        send("textDocument/didOpen", {"textDocument": dict(document, languageId="jvav", text=text)})
    else:
        send("textDocument/didChange", {"textDocument": document, "contentChanges": [{"text": text}]})
    return version


def query(key, method, after="", **opts):
    prefix = source[:source.index(after) + len(after)]
    line = prefix.count("\n")
    column = len(prefix.split("\n")[-1].encode("utf-16-le")) // 2
    opts.update(textDocument={"uri": URI}, position={"line": line, "character": column})
    if method == "references":
        opts["context"] = {"includeDeclaration": True}
    if method == "completion" and after.endswith(" "):
        opts["context"] = {"triggerKind": 2, "triggerCharacter": " "}
    send("textDocument/" + method, opts, key)


send("initialize", {"locale": "en"}, "init")
send("initialized", {})
change(program)
query("tokens", "semanticTokens/full")
query("symbols", "documentSymbol")
query("inferred", "hover", "delta -> seed + del")
query("context", "hover", "n -> n")
query("arrow", "hover", "delta ->")
query("inner", "hover", "last ->")
query("typed", "hover", "extra: int ->")
query("local", "hover", "val adjust")
query("shadow", "definition", "seed -> seed")
query("deep", "definition", "last -> seed")
query("outer", "definition", "last -> seed + first")
query("indirect", "definition", "v: int -> adjust")
query("parameter", "references", "last -> seed")
query("captured", "references", "-> bias")
query("callable", "references", "v: int -> adjust")
query("scope", "completion", "last -> ")
query("outside", "completion", "return adj")
query("closure-call", "signatureHelp", "adjust(3,")
query("capture-call", "signatureHelp", "adjust(v,")
query("zero", "signatureHelp", "thunk(")
query("nested-call", "signatureHelp", "nested(7)(")
query("prepare", "prepareRename", "last -> seed")
query("rename", "rename", "last -> seed", newName="start")
query("rename-inner", "rename", "seed -> seed", newName="chosen")
query("rename-binding", "rename", "v: int -> adjust", newName="sum")
query("rename-outer", "rename", "last -> seed + first", newName="head")
query("collision", "rename", "last -> seed + first", newName="last")
change("val identity = { value: int -> value }\nfun read(): int = identity(3)")
query("rename-global", "rename", "= identity", newName="copy")
change("fun read(): int = { item: int -> item + 1 }(3)")
query("immediate", "signatureHelp", "}(")
template = """fun sample<T>(seed: int): int {
    val f = { seed: int -> seed + 1 }
    return f(seed)
}
"""
change(template)
query("template", "definition", "-> seed")
query("template-rename", "rename", "-> seed", newName="next")
change(template + "fun use(): int = sample<int>(4)")
query("instance", "definition", "-> seed")
query("instance-rename", "rename", "-> seed", newName="next")
query("instance-call", "signatureHelp", "return f(")
query("instance-uses", "references", "val f")
change("""fun adder<T>(seed: T): (T) -> T = { v -> seed + v }
fun run(): int {
    val plus = adder(2)
    return plus(40)
}
""")
query("adder", "hover", "val plus = adder")
query("adder-call", "signatureHelp", "val plus = adder(")
query("adder-arrow", "hover", "v ->")
query("adder-parameter", "hover", "seed + v")
query("plus", "hover", "return plus")
query("plus-call", "signatureHelp", "return plus(")
broken = change("fun make(base: int): (int) -> int = { amount -> ")
query("partial", "completion", "amount -> ")
change("fun make(base: int): (int) -> int = { amount -> base + amount }")
query("edited", "definition", "amount -> base")
bindings = """struct Point(val x: int, val y: int)
struct Box(val low: Point, val high: Point)
fun span(box: Box): int {
    val [low: (left, _), high: [x: right]] = box
    val apply = { [y: height]: Point -> height + left }
    return match (box) {
        val (_, [y: top]) if top > 0 -> right - left + top
        val [low] -> apply(low)
    }
}
"""
change(bindings)
query("bound-uses", "references", "(lef")
query("bound-type", "hover", "-> right")
query("bound-field", "definition", "high: [x")
query("bound-param", "definition", "-> height")
query("bound-lambda", "hover", "val appl")
query("bound-call", "signatureHelp", "-> apply(")
query("bound-guard", "definition", "if top")
query("bound-tokens", "semanticTokens/full")
query("bound-local-rename", "rename", "apply(lo", newName="origin")
query("bound-field-rename", "rename", "Box(val lo", newName="minimum")
iteration = """import std.collections
fun total(values: vector<int>, limit: int): usize {
    return values.filter { it > limit }.count { value -> value != 0 }
}
"""
change(iteration)
query("iteration-uses", "references", "count { val")
unused = change(iteration.replace("value != 0", "true"))
query("unused-iteration", "hover", "count { val")
change(iteration.replace("it > limit", "n -> n > limit"))
query("iteration-rename", "rename", "value -> val", newName="n")
change(iteration.replace("it > limit", "outer -> values.any { inner -> inner + outer > limit }"))
query("nested-iteration", "references", "filter { outer")
restored = change(program)
query("again", "references", "last -> seed")
send("shutdown", {}, "end")
send("exit", {})

response = subprocess.run([sys.argv[1]], input=b"".join(requests), capture_output=True, timeout=60, check=True)
data = response.stdout
replies = {}
diagnostics = {}
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    size = int(header.split(b":")[1])
    message = json.loads(data[:size])
    data = data[size:]
    if "id" in message:
        if message["id"] == "collision":
            replies["collision"] = message.get("error", {}).get("code")
            continue
        assert "error" not in message, message
        replies[message["id"]] = message["result"]
    elif message["method"] == "textDocument/publishDiagnostics":
        params = message["params"]
        diagnostics[params["version"]] = params["diagnostics"]


def items(key):
    result = replies[key]
    return result["items"] if isinstance(result, dict) else result


def positions(locations):
    return [(loc["range"]["start"]["line"], loc["range"]["start"]["character"]) for loc in locations]


def edits(key):
    return replies[key]["changes"][URI]


def tokens(key="tokens", text=program):
    legend = replies["init"]["capabilities"]["semanticTokensProvider"]["legend"]["tokenTypes"]
    data = replies[key]["data"]
    line = column = 0
    lines = text.splitlines()
    result = []
    for i in range(0, len(data), 5):
        rows, offset, width, kind, flags = data[i:i + 5]
        line += rows
        column = offset if rows else column + offset
        result.append((line, lines[line][column:column + width], legend[kind], flags))
    return result


for valid in range(1, restored + 1):
    if valid not in (broken, unused):
        assert diagnostics[valid] == [], diagnostics[valid]
assert diagnostics[broken]
warning, = diagnostics[unused]
assert warning["code"] == "unused-parameter" and warning["range"]["start"] == {"line": 2, "character": iteration.splitlines()[2].index("value ->")}, warning
assert len(replies["iteration-uses"]) == 2
assert len(replies["nested-iteration"]) == 2
assert len(edits("iteration-rename")) == 2
assert [symbol["name"] for symbol in replies["symbols"]] == ["make", "apply", "demo"]
for key, expected in (("inferred", "delta: int"), ("context", "n: int"), ("arrow", "(delta: int) -> int"),
                      ("inner", "seed: int"), ("inner", "first: int"), ("typed", "(value: int, extra: int) -> int"),
                      ("local", "val adjust: (int, int) -> int")):
    assert expected in replies[key]["contents"]["value"], key

for key, line, fragment in (("shadow", 5, "seed ->"), ("deep", 2, "seed: int"), ("outer", 8, "first ->"), ("indirect", 4, "adjust")):
    assert positions([replies[key]]) == [(line, program.splitlines()[line].index(fragment))], key
assert [row for row, _ in positions(replies["parameter"])] == [2, 3, 7, 8, 9]
assert [row for row, _ in positions(replies["captured"])] == [3, 4, 6, 9, 10]
assert [row for row, _ in positions(replies["callable"])] == [4, 7, 11]
assert replies["again"] == replies["parameter"]
assert replies["edited"]["range"]["start"]["character"] == len("fun make(")
assert replies["prepare"]["placeholder"] == "seed"
assert positions(edits("rename")) == positions(replies["parameter"])
assert positions(edits("rename-binding")) == positions(replies["callable"])
assert [row for row, _ in positions(edits("rename-inner"))] == [5, 5]
assert [row for row, _ in positions(edits("rename-outer"))] == [8, 8]
assert replies["collision"] == -32803
assert [row for row, _ in positions(edits("rename-global"))] == [0, 1]
assert replies["immediate"]["signatures"][0]["label"].endswith("(item: int) -> int")
assert replies["template"] == replies["instance"]
assert positions([replies["template"]]) == [(1, len("    val f = { "))]
assert positions(edits("template-rename")) == positions(edits("instance-rename"))
assert [row for row, _ in positions(edits("instance-rename"))] == [1, 1]
assert replies["instance-call"]["signatures"][0]["label"] == "f: (seed: int) -> int"
assert [row for row, _ in positions(replies["instance-uses"])] == [1, 2]
concrete = "adder<int>(seed: int): (int) -> int"
assert concrete in replies["adder"]["contents"]["value"]
assert concrete in replies["adder-call"]["signatures"][0]["label"]
assert "(v: int) -> int" in replies["adder-arrow"]["contents"]["value"]
assert "v: int" in replies["adder-parameter"]["contents"]["value"]
assert "val plus: (int) -> int" in replies["plus"]["contents"]["value"]
assert replies["plus-call"]["signatures"][0]["label"] == "plus: (int) -> int"

for key in ("scope", "outside", "partial"):
    assert all(entry["label"] and "$lambda" not in entry["label"] for entry in items(key))
scope = {it["label"]: it["detail"] for it in items("scope") if "detail" in it}
assert {"first", "last", "seed", "bias", "adjust", "wrapped"} <= scope.keys()
assert not {"extra", "value", "nested", "stored_values"} & scope.keys()
assert scope["first"] == "first: int" and scope["last"] == "last: int"
assert not {"first", "last", "extra", "value"} & {it["label"] for it in items("outside")}
assert {"amount", "base"} <= {it["label"] for it in items("partial")}
assert replies["capture-call"] == replies["closure-call"]
assert replies["closure-call"]["signatures"][0]["label"] == "adjust: (value: int, extra: int) -> int"
assert replies["closure-call"]["activeParameter"] == 1
assert replies["zero"]["signatures"][0]["parameters"] == []
assert replies["nested-call"]["signatures"][0]["label"] == "nested(7): (int) -> int"

semantic = tokens()
assert (0, "->", "operator", 0) in semantic and (0, "delta", "parameter", 1) in semantic
assert (8, "seed", "parameter", 0) in semantic and (7, "adjust", "function", 0) in semantic
assert not any(row == 9 and kind in ("operator", "parameter") and spelling != "seed" for row, spelling, kind, _ in semantic)

assert [row for row, _ in positions(replies["bound-uses"])] == [3, 4, 6]
assert "right: int" in replies["bound-type"]["contents"]["value"]
assert "val apply: (Point) -> int" in replies["bound-lambda"]["contents"]["value"]
assert "[y: height]: Point" in replies["bound-call"]["signatures"][0]["label"]
for key, row, word in (("bound-field", 0, "x:"), ("bound-param", 4, "height"), ("bound-guard", 6, "top")):
    assert positions([replies[key]]) == [(row, bindings.splitlines()[row].index(word))], replies[key]
bound_tokens = tokens("bound-tokens", bindings)
for name in ("left", "right", "height", "top", "low"):
    assert any(word == name and kind == "variable" and flags & 1 for _, word, kind, flags in bound_tokens), bound_tokens
assert not any(word == "_" and kind == "variable" for _, word, kind, _ in bound_tokens)
assert {item["newText"] for item in edits("bound-local-rename")} == {"low: origin", "origin"}
assert {item["newText"] for item in edits("bound-field-rename")} == {"minimum: low", "minimum"}
