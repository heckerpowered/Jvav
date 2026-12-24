"""Exercise instruction lookup through the server's JSON-RPC boundary."""

import json
import subprocess
import sys


URI = "file:///instruction-statements.jvav"
requests = []
version = 0


def send(method, params, key=None):
    message = {"jsonrpc": "2.0", "method": method, "params": params}
    if key is not None:
        message["id"] = key
    body = json.dumps(message).encode()
    requests.append(b"Content-Length: %d\r\n\r\n" % len(body) + body)


def change(text):
    global version, source
    version += 1
    source = text
    document = {"uri": URI, "version": version}
    if version == 1:
        send("textDocument/didOpen", {"textDocument": dict(document, languageId="jvav", text=text)})
    else:
        send("textDocument/didChange", {"textDocument": document, "contentChanges": [{"text": text}]})


def query(key, operation, after=None, trigger=None, **options):
    params = {"textDocument": {"uri": URI}}
    params.update(options)
    if after is not None:
        prefix = source[:source.index(after) + len(after)]
        column = len(prefix.split("\n")[-1].encode("utf-16-le")) // 2
        params["position"] = {"line": prefix.count("\n"), "character": column}
    if trigger:
        params["context"] = {"triggerKind": 2, "triggerCharacter": trigger}
    send("textDocument/" + operation, params, key)


def fixes(key, word, kind="quickfix"):
    before = source[:source.index(word)]
    line = before.count("\n")
    start = len(before.split("\n")[-1].encode("utf-16-le")) // 2
    span = {"start": {"line": line, "character": start}, "end": {"line": line, "character": start + len(word)}}
    query(key, "codeAction", range=span, context={"diagnostics": [], "only": [kind]})


send("initialize", {"locale": "en"}, "init")
send("initialized", {})
programs = {
    "aarch64": ("add(x0, x0, x1); ret()", "add", "x0"),
    "x86_64": ("mov(rax, rdi); add(rax, rsi); ret()", "mov", "rax"),
    "jvm": ("iload_0(); iload_1(); iadd(); ireturn()", "iadd", None),
    "msil": ("ldarg_0(); ldarg_1(); add(); ret()", "ldarg_0", None),
}
for target, (body, word, register) in programs.items():
    change(f"import std.intrinsic.{target}\nfun sum(a: int, b: int): int {{\n    {body}\n}}\n")
    query(target + "-hover", "hover", word[:2])
    query(target + "-complete", "completion", word)
    query(target + "-tokens", "semanticTokens/full")
    if register:
        query(target + "-register", "hover", register)
        query(target + "-args", "completion", word + "(", "(")

change("import std.intrinsic.aarch64\nfun branch(): int {\n    b_eq(done)\n    mov(w0, 3)\n    label(done)\n    ret()\n}")
query("branch", "hover", "b_eq")
query("label", "definition", "done")
query("label-suggestions", "completion", "b_eq(", "(")
query("register-conflict", "rename", "b_eq(do", newName="x22")
change("import std.intrinsic.aarch64\nfun select(eq: int): int { cbz(w0, eq); csel(w0, w0, w1, eq); label(eq); ret() }")
overlap = version
query("label-rename", "rename", "label(eq", newName="finished")
change("import std.intrinsic.jvm\nfun jump() { label(again); goto(\n}")
query("unfinished-branch", "completion", "goto(", "(")
change("import std.intrinsic.jvm\nfun empty() { return_() }")
query("keyword", "hover", "return_")
change("import std.intrinsic.x86_64\nfun example() { vmlaunch(); ret() }")
query("vm", "completion", "vml")
change("fun example() { iload_0() }")
query("auto", "completion", "ilo")
change("import std.intrinsic.jvm\nfun example() { iload_0() }")
query("already", "completion", "ilo")
change("import std.intrinsic.aarch64\nfun example() { iload_0() }")
query("switched", "completion", "ilo")
change("""import std.intrinsic.jvm
fun twice(n: int): int = n + n
fun use(x: int): int {
    var temp = x
    iload(temp); iload(x); iadd(); istore(temp)
    iload(temp); invokestatic(twice); ireturn()
}
""")
query("slot", "definition", "iload(te")
query("slot-hover", "hover", "iload(te")
query("arg", "definition", "iload(x")
query("method", "definition", "invokestatic(tw")
query("rename", "rename", "istore(te", newName="value")
query("same-line", "completion", "iload(x); iad")
for target, fragment in (("aarch64", "add(x0, "), ("x86_64", "mov(rax, "), ("jvm", "iinc(temp, "), ("msil", "ldarg(")):
    change(f"import std.intrinsic.{target}\nfun example(n: int) {{\n    var temp = n\n    {fragment}\n}}")
    query(target + "-help", "signatureHelp", fragment)
for target, op in (("jvm", "iload"), ("jvm", "istore"), ("jvm", "getstatic"), ("msil", "ldarg"), ("msil", "stloc")):
    change(f"import std.intrinsic.{target}\nvar top = 1\nfun example(n: int) {{\n    var temp = n\n    val fixed = n\n    {op}(\n}}")
    query(op + "-slots", "completion", op + "(", "(")
change("import std.intrinsic.aarch64\nfun example(n: int): int { return add(n, n) }")
query("expression", "signatureHelp", "add(n,")
change("import std.intrinsic.aarch64\nforceinline fun example() { ret() }")
forced = version
change("import std.intrinsic.aarch64\nfun example(n: string): string { ret() }")
invalid_signature = version
change("import std.intrinsic.jvm\nfun jump() { goto(missing); return_() }")
bad_label = version
change("import std.intrinsic.jvm\nfun jump() { goto(done); label(done); return_() }")
fixed_label = version
change("import std.intrinsic.jvm\nfun test() { invokedynamic(test); return_() }")
unavailable = version
query("reference", "hover", "invokedyn")
query("restricted", "completion", "invokedyn")
change("import std.intrinsic.aarch64\nfun test() { // add\n    ret()\n}")
query("comment", "completion", "// add")
change("fun example() {\n    vm\n}")
query("empty", "completion", "    ")
query("first-letter", "completion", "    v")
query("short-vm", "completion", "    vm")
change("fun example() { ret() }")
query("choose-target", "completion", "ret")
change("fun example() { vmlaunch() }")
fixes("plain-fix", "vmlaunch")
fixes("no-refactor", "vmlaunch", "refactor")
change("namespace demo;\r\nimport std.io; // 🐝\r\nfun example() { __x86_64_vmlaunch() }")
query("reference-call", "completion", "__x86_64_vml")
fixes("reference-fix", "__x86_64_vmlaunch")
change("import std.intrinsic.x86_64\nfun example() { __x86_64_vmlaunch() }")
fixes("rename-only", "__x86_64_vmlaunch")
change("fun example() { __jvm_invokedynamic() }")
query("unsupported", "completion", "__jvm_invokedyn")
fixes("unsupported-fix", "__jvm_invokedynamic")
change("fun example() { val code = __x86_64_vmlaunch() }")
query("non-statement", "completion", "__x86_64_vml")
change("fun example() { __fence() }")
query("builtin", "completion", "__fenc")
change("fun example() { val order = memory_order.release }")
query("unimported-enum", "completion", "memory_order.", ".")
fixes("enum-fix", "memory_order")
change("fun example(memory_order: int) { val order = memory_order.release }")
query("shadowed-enum", "completion", "memory_order.", ".")
change("fun example() { val feature = cpu_feature.vmx }")
query("platform-enum", "completion", "cpu_feature.", ".")
change("fun example() { val input = file.open() }")
query("static-method", "completion", "file.", ".")
change("fun example() { io.println(1) }")
query("short-namespace", "completion", "io.", ".")
fixes("namespace-fix", "io.println")
change("// jvav:target hosted\nfun example(value: int) { val answer = value.saturating_add(2) }")
query("extension", "completion", "value.", ".")
fixes("extension-fix", "saturating_add")
change("import std.math\nfun example(value: int) { val answer = value.saturating_add(2) }")
query("imported-extension", "completion", "value.", ".")
fixes("imported-fix", "saturating_add")
send("textDocument/didOpen", {"textDocument": {
    "uri": "file:///library.jvav", "languageId": "jvav", "version": 1,
    "text": "namespace tools\nconstexpr val default_size = 3\nfun resize(n: int): int = n\nprivate fun internal_only() {}"
}})
change("fun example() { val result = resize(default_size) }")
query("workspace", "completion", "resize")
fixes("constant-fix", "default_size")

# Type into one expression, backspace, then accept the suggested import.
prefix = "namespace app;\r\nimport std.io; // 🐝\r\nfun start() { "
change(prefix + " }")
for word in ("v", "vm", "vmla", "vment", "__", "__x86_64_vml"):
    change(prefix + word + " }")
    query("typing-" + word, "completion", "{ " + word)
change(prefix + "vm }")
query("backspace", "completion", "{ vm")
change(prefix.replace("fun start", "import std.intrinsic.x86_64;\r\nfun start") + "vmlaunch() }")
query("accepted", "completion", "{ vmla")
query("accepted-hover", "hover", "{ vmlaunch")

change("fun main() { val temp = 3; val t =  }")
change("fun main() { val temp = 3; val t = t }")
query("initializer", "completion", "val t = t")
change("fun main() { val temp = 3; val t = temp. }")
change("fun main() { val temp = 3; val t = temp.sat }")
query("typing-member", "completion", "temp.sat")
change("fun main() { val temp = 3; val t = temp.satad }")
query("typing-extension", "completion", "temp.satad")

change("fun main() {  }")
change("fun main() { RSz }")
query("abbreviation", "completion", "{ RSz")
change("fun main() { resi }")
query("before-library-edit", "completion", "{ resi")
send("textDocument/didChange", {"textDocument": {"uri": "file:///library.jvav", "version": 2},
                                "contentChanges": [{"text": "namespace tools\nfun reset() {}"}]})
query("after-library-edit", "completion", "{ resi")

# A narrower prefix must still search names omitted from a large response.
library = "namespace tools\n" + "".join(f"fun value_map_{i:03d}() {{}}\n" for i in range(160))
send("textDocument/didChange", {"textDocument": {"uri": "file:///library.jvav", "version": 3},
                                "contentChanges": [{"text": library}]})
change("fun main() {  }")
change("fun main() { value_m }")
query("many-imports", "completion", "{ value_m")
change("fun main() { value_map_159 }")
query("last-import", "completion", "{ value_map_159")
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
        if message["id"] == "register-conflict":
            replies[message["id"]] = message["error"]["code"]
            continue
        assert "error" not in message, message
        replies[message["id"]] = message["result"]
    elif message["method"] == "textDocument/publishDiagnostics":
        diagnostics[message["params"].get("version")] = message["params"]["diagnostics"]
        if message["params"].get("version", 0) <= 4:
            assert not message["params"]["diagnostics"], message


def items(key, name):
    result = replies[key]
    entries = result["items"] if isinstance(result, dict) else result
    return [item for item in entries if item["label"] == name]


def semantic_tokens(target, body):
    types = replies["init"]["capabilities"]["semanticTokensProvider"]["legend"]["tokenTypes"]
    data = replies[target + "-tokens"]["data"]
    line = column = 0
    tokens = []
    for i in range(0, len(data), 5):
        lines, offset, size, kind, _ = data[i:i + 5]
        line += lines
        column = offset if lines else column + offset
        if line == 2:
            tokens.append((("    " + body)[column:column + size], types[kind]))
    return tokens


for target, (body, word, register) in programs.items():
    hover = replies[target + "-hover"]["contents"]["value"]
    assert f"instruction({target}) {word}" in hover and "reference only" not in hover, hover
    matches = items(target + "-complete", word)
    assert any(f"instruction({target})" in item["detail"] for item in matches), matches
    tokens = semantic_tokens(target, body)
    assert (word, "function") in tokens, tokens
    if register:
        assert (register, "variable") in tokens, tokens
        assert "register " + register in replies[target + "-register"]["contents"]["value"]
        assert items(target + "-args", register)
assert "b.eq" in replies["branch"]["contents"]["value"]
assert replies["label"]["range"]["start"]["line"] == 4
assert items("label-suggestions", "done") and not items("label-suggestions", "x0")
assert items("unfinished-branch", "again")
assert replies["register-conflict"] == -32803
assert not diagnostics[overlap], diagnostics[overlap]
assert len(replies["label-rename"]["changes"][URI]) == 2
assert "Opcode 0xB1" in replies["keyword"]["contents"]["value"]
assert items("vm", "vmlaunch")
assert "import std.intrinsic.jvm" in items("auto", "iload_0")[0]["additionalTextEdits"][0]["newText"]
assert "additionalTextEdits" not in items("already", "iload_0")[0]
assert not items("switched", "iload_0")
assert replies["slot"]["range"]["start"]["line"] == 3
assert "temp" in replies["slot-hover"]["contents"]["value"]
assert replies["arg"]["range"]["start"]["line"] == 2
assert replies["method"]["range"]["start"]["line"] == 1
assert len(replies["rename"]["changes"][URI]) == 4, replies["rename"]
assert items("same-line", "iadd")
for target in programs:
    info = replies[target + "-help"]
    signature = info["signatures"][info["activeSignature"]]
    assert info["activeParameter"] == (0 if target == "msil" else 1), info
    assert signature["label"].startswith("instruction(" + target + ")"), signature
    assert len(signature["parameters"]) > info["activeParameter"]
assert replies["jvm-help"]["signatures"][0]["label"].endswith("iinc(local, delta)")
assert replies["expression"] is None
assert items("iload-slots", "fixed") and not items("iload-slots", "top")
assert items("istore-slots", "temp") and not items("istore-slots", "fixed")
assert items("getstatic-slots", "top") and not items("getstatic-slots", "temp")
assert items("ldarg-slots", "n") and not items("ldarg-slots", "temp")
assert items("stloc-slots", "temp") and not items("stloc-slots", "n") and not items("stloc-slots", "fixed")
assert "forceinline" in diagnostics[forced][0]["message"]
assert "scalar signature" in diagnostics[invalid_signature][0]["message"]
assert "label" in diagnostics[bad_label][0]["message"]
assert not diagnostics[fixed_label]
assert "bootstrap" in diagnostics[unavailable][0]["message"]
assert "bootstrap" in replies["reference"]["contents"]["value"]
assert not items("restricted", "invokedynamic")
assert not items("comment", "add")
assert replies["empty"]["isIncomplete"] and replies["first-letter"]["isIncomplete"]
assert items("short-vm", "vmlaunch")[0]["additionalTextEdits"][0]["newText"] == "import std.intrinsic.x86_64\n"
assert {item["labelDetails"]["description"] for item in items("choose-target", "ret")} >= {
    "std.intrinsic.x86_64", "std.intrinsic.aarch64", "std.intrinsic.msil"
}
assert replies["plain-fix"][0]["title"] == "Import std.intrinsic.x86_64"
assert not replies["no-refactor"]
converted = items("reference-call", "vmlaunch")[0]
assert converted["filterText"] == "__x86_64_vmlaunch" and not items("reference-call", "__x86_64_vmlaunch")
assert converted["textEdit"] == {
    "newText": "vmlaunch", "range": {"start": {"line": 2, "character": 16}, "end": {"line": 2, "character": 33}}
}
directive = converted["additionalTextEdits"][0]
assert directive["newText"] == "\r\nimport std.intrinsic.x86_64;"
assert directive["range"]["start"] == directive["range"]["end"] == {"line": 1, "character": 20}
assert replies["reference-fix"][0]["edit"]["changes"][URI] == [converted["textEdit"], directive]
assert [edit["newText"] for edit in replies["rename-only"][0]["edit"]["changes"][URI]] == ["vmlaunch"]
assert items("unsupported", "__jvm_invokedynamic") and not items("unsupported", "invokedynamic")
assert not replies["unsupported-fix"] and not items("non-statement", "vmlaunch")
assert "additionalTextEdits" not in items("builtin", "__fence")[0]
assert items("unimported-enum", "release")[0]["additionalTextEdits"][0]["newText"] == "import std.concurrency.atomic\n"
assert replies["enum-fix"][0]["title"] == "Import std.concurrency.atomic" and not items("shadowed-enum", "release")
assert items("platform-enum", "vmx")[0]["labelDetails"]["description"] == "std.intrinsic.x86_64"
assert items("static-method", "open")[0]["additionalTextEdits"][0]["newText"] == "import std.io.file\n"
assert items("short-namespace", "println")[0]["additionalTextEdits"][0]["newText"] == "import std.io\n"
assert replies["namespace-fix"][0]["title"] == "Import std.io"
assert items("extension", "saturating_add")[0]["additionalTextEdits"][0]["range"]["start"]["line"] == 1
# The int64 extension doesn't match int, but the free function accepts a
# widening conversion of its first argument.
fits, = items("extension", "fits_int")
assert fits["additionalTextEdits"][0]["newText"] == "import std.math\n"
assert replies["extension-fix"][0]["title"] == "Import std.math"
assert "additionalTextEdits" not in items("imported-extension", "saturating_add")[0] and not replies["imported-fix"]
assert items("workspace", "resize")[0]["additionalTextEdits"][0]["newText"] == "import tools\n"
assert not items("workspace", "internal_only") and replies["constant-fix"][0]["title"] == "Import tools"
assert replies["typing-v"]["isIncomplete"] and replies["typing-vm"] == replies["backspace"]
assert items("typing-vmla", "vmlaunch")[0]["additionalTextEdits"] == [directive]
assert not items("typing-vmla", "println")
assert items("typing-vment", "vmlaunch")[0]["filterText"] == "vmenter"
assert replies["typing-__"]["isIncomplete"]
replacement = items("typing-__x86_64_vml", "vmlaunch")[0]
assert replacement["additionalTextEdits"] == [directive]
assert replacement["textEdit"]["range"] == {"start": {"line": 2, "character": 14}, "end": {"line": 2, "character": 26}}
assert "additionalTextEdits" not in items("accepted", "vmlaunch")[0]
assert "vmlaunch" in replies["accepted-hover"]["contents"]["value"]
assert items("initializer", "temp") and not items("initializer", "t")
for key in ("typing-member", "typing-extension"):
    assert items(key, "saturating_add")[0]["additionalTextEdits"][0]["newText"] == "import std.math\n"
for key in ("abbreviation", "before-library-edit"):
    assert items(key, "resize")[0]["additionalTextEdits"][0]["newText"] == "import tools\n"
assert not items("after-library-edit", "resize")
assert replies["many-imports"]["isIncomplete"]
assert items("many-imports", "value_map_000") and not items("many-imports", "value_map_159")
assert items("last-import", "value_map_159")[0]["additionalTextEdits"][0]["newText"] == "import tools\n"
print("Instruction hovers, register suggestions, local labels and imports passed")
