"""Run with python3 verify.py /path/to/mamba /path/to/lsp."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


compiler, server = (Path(arg).resolve() for arg in sys.argv[1:])
examples = Path(__file__).with_name("constraints.jvav").read_text()


def compile_source(text, *expected, library=None):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory, "main.jvav")
        source.write_text(text)
        args = [compiler, "--locale", "en", source]
        if library:
            traits = Path(directory, "traits.jvav")
            traits.write_text(library)
            args.append(traits)
        result = subprocess.run(args, cwd=directory, capture_output=True, text=True, timeout=15)
        assert result.returncode == int(bool(expected)), (result.returncode, result.stderr)
        for part in expected:
            assert part in result.stderr, (part, result.stderr)
        return result.stderr


compile_source(examples)
compile_source("""namespace example
import traits
constexpr fun twice<T: Addable<T>>(x: T): T = x + x
constexpr { assert(twice(4) == 8) }
""", library="""namespace traits
concept Addable<T>(a: T) { a + a: T }
""")
compile_source("concept A<T> = B<T>\nconcept B<T> = A<T>\n", "cyclic definition")
compile_source("constexpr { assert(!requires { false }) }", "assertion")
compile_source("val empty = requires { }", "expected an expression")
compile_source("val broken = requires { 1 + }", "expected an expression")
compile_source("concept Invalid<T> = 1\nval bad = Invalid<int>", "compile-time boolean")
compile_source("concept A<T> = true\nval bad = A<int, double>", "A", "2")
compile_source("""concept C<T>(x:T) { x + x: T }
struct Box<T: C<T>> { val x: T }
struct Empty { val v: int }
val item = Box<Empty>(Empty(1))
""", "C<Empty>", "x + x: T")
compile_source(examples + "val bad = max(Parcel(1), Parcel(2))", "Comparable<Parcel>", "a > b: bool",
               "max<T: Comparable<T>>")
compile_source(examples + "val bad = checked<0>(1)", "N > 0", "checked<val N: int>")
compile_source(examples + "val bad = checked<1>(0)", "precondition")
compile_source("""fun f<T>(x:T):int = 0
fun f<T>(x:T):int where requires { x + x } = x.missing
val bad = f(2)
""", "missing", "Selected constrained overload")
compile_source("""concept C<T>(x:T) { x + x }
fun f<T: C<T>>(x:T):int = 1
fun f<T>(x:T):int where requires { x - x } = 2
val bad = f(2)
""", "ambiguous constrained overload", "f<T: C<T>>", "where requires")
compile_source("""constexpr fun sign<val N: int>(): int where N > 0 = 1
constexpr fun sign<val N: int>(): int where N < 0 = -1
constexpr fun sign<val N: int>(): int = 0
constexpr { assert(sign<1>() == 1); assert(sign<-1>() == -1); assert(sign<0>() == 0) }
""")


def send(method, params, **extra):
    message = json.dumps(dict(jsonrpc="2.0", method=method, params=params, **extra)).encode()
    process.stdin.write(b"Content-Length: %d\r\n\r\n" % len(message) + message)
    process.stdin.flush()


def receive():
    headers = {}
    while line := process.stdout.readline().strip():
        key, value = line.split(b":", 1)
        headers[key.lower()] = value
    return json.loads(process.stdout.read(int(headers[b"content-length"])))


def diagnostics():
    while True:
        message = receive()
        if message.get("method") == "textDocument/publishDiagnostics" and message["params"]["uri"] == uri:
            return message["params"]["diagnostics"]


def request(method, marker=None, offset=0, **params):
    if marker:
        pos = examples.index(marker) + offset
        params["position"] = dict(line=examples.count("\n", 0, pos),
                                  character=pos - examples.rfind("\n", 0, pos) - 1)
    send("textDocument/" + method, dict(textDocument=dict(uri=uri), **params), id=3)
    while True:
        response = receive()
        if response.get("id") == 3:
            return response["result"]


def completion_labels(site, offset=0):
    result = request("completion", site, offset)
    items = result["items"] if isinstance(result, dict) else result
    return {item["label"] for item in items}


uri = Path(__file__).resolve().with_name("constraints.jvav").as_uri()
with subprocess.Popen([server], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
    try:
        send("initialize", dict(locale="zh-CN", capabilities={}), id=1)
        assert receive()["id"] == 1
        send("initialized", {})
        send("textDocument/didOpen", dict(textDocument=dict(uri=uri, version=1, languageId="jvav", text=examples)))
        assert not diagnostics()
        site = "Weighted<T>>"
        assert "concept Weighted" in request("hover", site)["contents"]["value"]
        assert request("definition", site)["range"]["start"]["line"] == 4
        refs = request("references", site, context=dict(includeDeclaration=True))
        assert len(refs) == examples.count("Weighted<")
        assert len(request("rename", site, newName="Weighable")["changes"][uri]) == len(refs)
        assert request("definition", "rank(Invoice")["range"]["start"]["line"] == 14
        assert "选中的约束重载" in request("hover", "rank(Invoice")["contents"]["value"]
        labels = completion_labels(site)
        assert {"Weighted", "concept", "where"} <= labels
        filtered = completion_labels(site, 2)
        assert {"Weighted", "where"} <= filtered and "concept" not in filtered
        sig = request("signatureHelp", "Weighted<Parcel>", 10)
        assert "concept Weighted<T>" in sig["signatures"][0]["label"]
        assert any(item["name"] == "Weighted" for item in request("documentSymbol"))
        assert request("semanticTokens/full")["data"]
        hints = request("inlayHint", range=dict(start=dict(line=0, character=0), end=dict(line=100, character=0)))
        assert {"= true", "= false"} <= {h["label"] for h in hints}
        for version, suffix in enumerate(["val bad = max(Parcel(1), Parcel(2))", "val bad = requires {", ""], 2):
            send("textDocument/didChange", dict(textDocument=dict(uri=uri, version=version),
                                                contentChanges=[dict(text=examples + suffix)]))
            errors = diagnostics()
            assert bool(errors) == bool(suffix), errors
            if version == 2:
                assert "Comparable<Parcel>" in errors[0]["message"]
                sites = {n["location"]["range"]["start"]["line"] for n in errors[0]["relatedInformation"]}
                assert {8, 17} <= sites, sites
        send("shutdown", {}, id=2)
        while receive().get("id") != 2:
            pass
        send("exit", {})
        assert process.wait(timeout=5) == 0
    finally:
        if process.poll() is None:
            process.kill()
print("Concept, overload and editor checks passed.")
