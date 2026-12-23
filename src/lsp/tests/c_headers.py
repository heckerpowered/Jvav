"""Exercise C/C++ imports and Clang cache invalidation over a live LSP connection."""

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import time


def send(method, params, request=False):
    message = dict(jsonrpc="2.0", method=method, params=params)
    if request:
        message["id"] = method
    body = json.dumps(message).encode()
    server.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
    server.stdin.flush()
    while request:
        header = server.stdout.readline()
        assert header.startswith(b"Content-Length:"), header
        size = int(header.split(b":")[1])
        while server.stdout.readline().strip():
            pass
        reply = json.loads(server.stdout.read(size))
        if reply.get("method") == "textDocument/publishDiagnostics":
            diagnostics[reply["params"]["uri"]] = reply["params"]["diagnostics"]
            published.append(reply["params"].get("version"))
        if reply.get("id") == method:
            assert "error" not in reply, reply
            return reply["result"]


def change(text):
    global version, source
    version += 1
    source = text
    doc = dict(uri=uri, version=version)
    if version == 1:
        send("textDocument/didOpen", dict(textDocument=dict(doc, languageId="jvav", text=text)))
    else:
        send("textDocument/didChange", dict(textDocument=doc, contentChanges=[dict(text=text)]))


def query(method, after):
    prefix = source[:source.index(after) + len(after)]
    column = len(prefix.split("\n")[-1].encode("utf-16-le")) // 2
    position = dict(line=prefix.count("\n"), character=column)
    return send("textDocument/" + method, dict(textDocument=dict(uri=uri), position=position), True)


def completion_items(after):
    result = query("completion", after)
    return result if isinstance(result, list) else result["items"]


def complete(after):
    return {item["label"] for item in completion_items(after)}


def imports(after, name):
    return {item["labelDetails"]["description"]: item["additionalTextEdits"][0]
            for item in completion_items(after) if item["label"] == name and "additionalTextEdits" in item}


def quick_fixes(name):
    start = source.index(name)
    position = dict(line=source[:start].count("\n"), character=len(source[:start].split("\n")[-1]))
    selection = dict(start=position, end=dict(position, character=position["character"] + len(name)))
    params = dict(textDocument=dict(uri=uri), range=selection, context=dict(diagnostics=[], only=["quickfix"]))
    return {a["title"]: a["edit"]["changes"][uri] for a in send("textDocument/codeAction", params, True)}


def definition(after):
    result = query("definition", after)
    return result[0] if isinstance(result, list) else result


def watched(file, kind=2):
    send("workspace/didChangeWatchedFiles", dict(changes=[dict(uri=file.as_uri(), type=kind)]))


def check_calls(count):
    if sys.platform != "win32":
        assert calls.read_text().count("\n") == count


def check_paths():
    (root / "local.h").write_text("int local(void);\n")
    (include / "local.h").write_text("int other(void);\n")
    (include / "nested.h").write_text("")
    folder = root / "中文 folder"
    folder.mkdir()
    (folder / "more.h").write_text("")
    change('import C "./lo')
    assert "local.h" in complete("./lo")
    change('import C "./中文 folder/mo')
    item = next(x for x in query("completion", "/mo") if x["label"] == "more.h")
    assert item["textEdit"]["newText"] == 'more.h"'
    assert item["textEdit"]["range"]["start"]["character"] == len(source) - 2
    change('import C "./local.h"')
    item = next(x for x in query("completion", "./lo") if x["label"] == "local.h")
    assert item["textEdit"]["newText"] == "local.h"
    assert item["textEdit"]["range"]["end"]["character"] == len(source) - 1
    change('import C "')
    items = query("completion", 'C "')
    local = [x for x in items if x["label"] == "local.h"]
    assert len(local) == 1 and Path(local[0]["detail"]) == root / "local.h"
    assert any(x["label"] == "中文 folder/" and x["kind"] == 19 for x in items)
    assert "nested.h" in complete('C "')
    assert "stdio.h" in complete('C "')
    if sys.platform == "darwin":
        change('import C "sys/ti')
        assert "time.h" in complete("sys/ti")
    change('import C "' + folder.as_posix() + '/')
    assert "more.h" in complete(source)
    change('fun demo() { val s = "lo')
    assert "local.h" not in complete('"lo')
    change('// import C "./lo')
    assert "local.h" not in complete("./lo")


def check():
    prefix = "/* 中文🙂 */ int "
    declaration = prefix + "blend(int x);\n#define SCALE 7\ntypedef struct { int count; } Point;\nint borrow_buffer(int n, int *buffer);\n"
    nested = include / "nested.h"
    nested.write_text(declaration, encoding="utf-8")
    (root / "local.h").write_text('#include "nested.h"\n')
    original = 'import C "./local.h"\nfun main(): int { return blend(SCALE) }\n'
    change(original)
    hover = query("hover", "ble")
    assert hover and "int blend(int)" in str(hover), (hover, diagnostics)
    assert not diagnostics[uri], diagnostics
    assert definition("./loc")["uri"] == (root / "local.h").as_uri()
    target = definition("ble")
    assert target["uri"] == nested.as_uri(), target
    assert target["range"]["start"] == dict(line=0, character=len(prefix.encode("utf-16-le")) // 2), target
    assert definition("SCA")["range"]["start"] == dict(line=1, character=8)
    check_calls(2)
    change(original.replace("blend(SCALE)", "ble"))
    assert "blend" in complete("ble")
    change(original.replace("blend(SCALE)", "C.ble"))
    assert "blend" in complete("C.ble")
    for unsafe in (False, True, False):
        statement = "unsafe { return 1. }" if unsafe else "return 1."
        change(original.replace("return blend(SCALE)", statement))
        integer = complete("return 1.")
        assert {"abs", "is_even"} <= integer and not {"Point", "SCALE", "main"} & integer, integer
        # C accepts the implicit conversion to double. The Jvav extension
        # still requires a floating-point receiver.
        assert set(imports("return 1.", "acos")) == {'C "math.h"', 'cpp <cmath>'}
        query("hover", "fun mai")
        integer = complete("return 1.")
        assert "blend" in integer and ("borrow_buffer" in integer) == unsafe, integer
        for name in ("bor", "C.bor"):
            change(original.replace("return blend(SCALE)", statement.replace("1.", name + "(1, null)")))
            query("hover", "fun mai")
            assert ("borrow_buffer" in complete("return " + name)) == unsafe, (name, unsafe)
    change(original.replace("return blend(SCALE)", "val item: C."))
    types = complete("item: C.")
    assert "Point" in types and not {"blend", "SCALE"} & types, types
    change(original.replace("return blend(SCALE)", "val p = Point(1)\n return p.count"))
    assert definition("Poi")["uri"] == nested.as_uri()
    assert definition(".cou")["uri"] == nested.as_uri()
    assert "count" in complete("p.")
    watched(root / "other.h")
    change(original)
    assert definition("ble") == target
    check_calls(2)
    nested.write_text("\n" + declaration, encoding="utf-8")
    watched(nested)
    moved = definition("ble")
    assert moved and moved["range"]["start"]["line"] == 1, (moved, diagnostics)
    check_calls(4)
    nested.write_text(declaration.replace("blend", "blend_new"), encoding="utf-8")
    watched(nested)
    # Completion can precede the new Clang diagnostics. A semantic request
    # waits for confirmed declarations at this document version.
    assert not query("hover", "ble")
    names = complete("ble")
    assert "blend_new" in names and "blend" not in names, (diagnostics, names)
    assert diagnostics[uri], diagnostics
    change(original.replace("blend", "blend_new"))
    assert definition("blend_n")["uri"] == nested.as_uri()
    assert not diagnostics[uri], diagnostics
    change(original.replace("./local.h", "./missing.h"))
    query("hover", "ble")
    assert "missing.h" in str(diagnostics[uri]), diagnostics
    missing = root / "missing.h"
    missing.write_text(declaration, encoding="utf-8")
    watched(missing, 1)
    assert definition("ble")["uri"] == missing.as_uri()
    assert not diagnostics[uri], diagnostics

    tags = root / "tags.h"
    tags.write_text("struct counter { int ticks; };\n"
                    "typedef struct counter *counter_ptr;\n"
                    "typedef struct counter counter_data;\n"
                    "int counter(counter_ptr out);\n"
                    "struct sample { int count; };\n"
                    "int sample(struct sample *out);\n"
                    "enum { amount = 42 };\n"
                    "struct amount { int total; };\n")
    change('import C "./tags.h"\nfun read(): int {\n'
           '    var a = counter_data(0)\n    var b = struct_sample(0)\n'
           '    val c = struct_amount(amount)\n'
           '    unsafe { return counter(&a) + sample(&b) + a.ticks + c.total }\n}\n')
    for marker, row in [("= counter_d", 2), ("return coun", 3), (".tick", 0), ("= struct_s", 4),
                        ("+ sam", 5), ("(amou", 6), ("= struct_a", 7)]:
        target = definition(marker)
        assert target and target["uri"] == tags.as_uri() and target["range"]["start"]["line"] == row, target
    assert "int counter(counter_ptr)" in str(query("hover", "return coun"))
    assert not diagnostics[uri], diagnostics

    if sys.platform == "darwin":
        mach = ('import C "mach/mach_time.h"\nimport C "stdio.h"\nfun main(): int {\n'
                '    var info = mach_timebase_info_data_t(0, 0)\n'
                '    if (mach_timebase_info(&info) != 0) return 1\n'
                '    discard printf(c"%u %u", info.numer, info.denom)\n    return 0\n}\n')
        change(mach)
        names = complete("= mach_timebase")
        assert {"mach_timebase_info", "mach_timebase_info_data_t"} <= names, names
        record = definition("= mach_timebase_info_d")
        function = definition("if (mach_timebase")
        assert record["uri"].endswith("/mach_time.h") and record["uri"] == function["uri"], (record, function)
        assert record["range"]["start"]["line"] != function["range"]["start"]["line"], (record, function)
        assert "mach_timebase_info(mach_timebase_info_t)" in str(query("hover", "if (mach_timebase"))
        assert not diagnostics[uri], diagnostics
        before = calls.read_text()
        change(mach.replace("%u %u", "%d %u"))
        query("hover", "prin")
        assert any("do not match" in item["message"] for item in diagnostics[uri]), diagnostics
        change(mach.replace("&info", "null"))
        query("hover", "if (mach_timebase")
        assert any("unsafe" in item["message"] for item in diagnostics[uri]), diagnostics
        change(mach)
        query("hover", "prin")
        assert not diagnostics[uri] and calls.read_text() == before, diagnostics

        change('import C "time.h"\nfun now(): int {\n    var t = timespec(0, 0)\n'
               '    return clock_gettime(CLOCK_MONOTONIC, &t)\n}\n')
        assert "CLOCK_MONOTONIC" in complete("CLOCK_MONO")
        assert "clock_gettime" in str(query("hover", "clock_getti"))
        assert not diagnostics[uri], diagnostics

        change('import C "unistd.h"\nimport C "stdio.h"\nfun main(): int { return getpid() }\n')
        assert definition("unis")["uri"].endswith("/unistd.h")
        target = definition("getp")
        assert target and target["uri"].endswith(".h"), (target, diagnostics)
        assert "getpid" in str(query("hover", "getp"))
        assert not diagnostics[uri], diagnostics
        change(source.replace("getpid()", "pri"))
        assert "printf" in complete("pri")
        change('import C "stdio.h"\nfun main(): int { unsafe { return printf(c"abc") } }\n')
        assert "..." in str(query("hover", "prin"))
        assert definition("prin")["uri"].endswith(".h")
        assert not diagnostics[uri], diagnostics
    change(original.split("\n", 1)[1])
    assert set(imports("ble", "blend")) == {'C "./missing.h"'}
    assert not query("hover", "ble")


def check_auto_imports():
    before = calls.read_text()
    location = root / "local.h"
    location.write_text("int local_compute(int value);\n#define LOCAL_COUNT 7\nstruct LocalPoint { int x; };\nstruct local_item { int value; };\n"
                        "/* int not_visible(int y); */\nstatic int hidden_function(int z);\n"
                        "int no_receiver(void); int flag_only(_Bool flag); int with_pointer(int *out);\n"
                        "int small_arg(unsigned char n); int needs_buffer(int n, int *out);\n")
    vendor = include / "api"
    vendor.mkdir()
    custom = vendor / "metrics.hpp"
    custom.write_text("#include <string>\nnamespace billing { inline int net_charge(int x) { return x; } }\n"
                      "namespace billing { int charge(int); int charge(double); }\n"
                      "namespace shipping { int charge(int); }\n"
                      "int rate(bool x); int rate(int x); int never_empty();\n"
                      "int name_size(const std::string& x); template<class T> int generic_cost(T item);\n"
                      "struct Metrics { int private_method(); };\n")
    (root / "extra.c").write_text("int from_c(int x) { return x; }\n")
    (root / "extra.cpp").write_text("int from_cpp(int x) { return x; }\n")
    watched(location)
    change("namespace sample; // keep\r\nfun demo() { discard (c) }\r\n")
    for word in ["c", "co", "cou", "cout", "cou", "cout"]:
        change(f"namespace sample; // keep\r\nfun demo() {{ discard ({word}) }}\r\n")
        if len(word) >= 2:
            edit = imports("(" + word, "cout")["cpp <iostream>"]
            assert edit["newText"] == "\r\nimport cpp <iostream>;" and edit["range"]["start"]["line"] == 0, edit
    assert quick_fixes("cout")["Import cpp <iostream>"] == [edit]
    change("fun demo() { discard cpp.cout }")
    assert "Import cpp <iostream>" in quick_fixes("cpp.cout")
    change("fun demo() { discard charge }")
    assert "cpp <api/metrics.hpp>" not in imports("discard charge", "charge")
    for word, name, directive in [
        ("cpp.cou", "cout", "cpp <iostream>"), ("cpp.gc", "gcd", "cpp <numeric>"),
        ("vec", "vector", "cpp <vector>"), ("opt", "optional", "cpp <optional>"),
        ("pri", "printf", 'C "stdio.h"'), ("C.pri", "printf", 'C "stdio.h"'),
        ("local_com", "local_compute", 'C "./local.h"'), ("LOCAL_C", "LOCAL_COUNT", 'C "./local.h"'),
        ("LocalPo", "LocalPoint", 'C "./local.h"'), ("Metri", "Metrics", "cpp <api/metrics.hpp>"),
        ("cpp.billing.net_ch", "net_charge", "cpp <api/metrics.hpp>"),
        ("cpp.shipping.cha", "charge", "cpp <api/metrics.hpp>"),
        ("from_c", "from_c", 'C "./extra.c"'), ("from_cpp", "from_cpp", 'cpp "./extra.cpp"'),
    ]:
        change(f"fun demo() {{ discard {word} }}")
        choices = imports("discard " + word, name)
        assert directive in choices and choices[directive]["newText"] == "import " + directive + "\n", (word, choices)
    change("fun demo() { val cout = 1; discard cout }")
    assert not imports("discard cou", "cout")
    change("fun demo() { val item: C.loc }")
    assert 'C "./local.h"' in imports("item: C.loc", "local_item")
    assert not imports("item: C.loc", "local_compute")
    change("fun demo() { val item: cpp.cou }")
    assert not imports("item: cpp.cou", "cout")
    for word in ["private_method", "not_visible", "hidden_function", "random.cout"]:
        change(f"fun demo() {{ discard {word} }}")
        assert not imports("discard " + word, word.split(".")[-1])
    change('fun demo() { val x = "cout" }')
    assert not imports('"cou', "cout")
    change("fun demo() { discard local_compute }")
    assert 'Import C "./local.h"' in quick_fixes("local_compute")
    for expr in ("1.", "1.lo", "1.", "unsafe 1.", "unsafe 1 + 1."):
        change(f"namespace sample; // keep\r\nfun demo() {{ discard {expr} }}\r\n")
        items = completion_items("discard " + expr)
        names = {item["label"] for item in items}
        assert not names & {"no_receiver", "with_pointer", "flag_only", "hidden_function", "LocalPoint", "charge",
                            "never_empty", "private_method", "name_size", "LOCAL_COUNT", "cout", "vector", "strlen"}, names
        assert ("needs_buffer" in names) == (expr == "unsafe 1.")
        assert {"small_arg", "rate", "generic_cost", "putchar", "format_int"} <= names, names
        for name, directive in [("local_compute", 'C "./local.h"'), ("net_charge", "cpp <api/metrics.hpp>"),
                                ("from_c", 'C "./extra.c"'), ("from_cpp", 'cpp "./extra.cpp"'),
                                ("gcd", "cpp <numeric>"), ("max", "cpp <algorithm>"), ("abs", 'C "stdlib.h"')]:
            item, = [entry for entry in items if entry["label"] == name and entry.get("labelDetails", {}).get("description") == directive]
            edit, = item["additionalTextEdits"]
            assert item["kind"] == 2 and edit["newText"] == "\r\nimport " + directive + ";", item
            if name in {"net_charge", "from_cpp"}:
                assert ("unsafe" in item["labelDetails"].get("detail", "")) == (expr != "unsafe 1."), item
    change("fun demo() { discard 256. }")
    assert "small_arg" not in complete("256.")
    change('fun demo() { discard c"hello". }')
    assert 'C "string.h"' in imports('"hello".', "strlen")
    change("fun demo() { discard true. }")
    assert "flag_only" in complete("true.") and "local_compute" not in complete("true.")
    change("fun local_compute(x: bool) = x\nfun demo() { discard 1. }")
    assert "local_compute" not in complete("1.")
    change("fun demo() { discard 1. }")
    assert 'C "./local.h"' in imports("1.", "local_compute")
    query("hover", "fun demo")
    location.write_text("int local_other(int x);\n")
    watched(location)
    assert "local_other" in complete("1.") and "local_compute" not in complete("1.")
    change("fun demo() { discard local_compute }")
    assert not imports("discard local_", "local_compute")
    assert 'C "./local.h"' in imports("discard local_", "local_other")
    assert calls.read_text() == before


def check_dot_import_calls():
    location = root / "dot.h"
    location.write_text("int dot_compute(int n);\n")
    watched(location, 1)
    for expression, name, directive in [
        ("1.dot_compute()", "dot_compute", 'C "./dot.h"'),
        ("1.from_c()", "from_c", 'C "./extra.c"'),
        ('c"hello".strlen()', "strlen", 'C "string.h"'),
        ("1.acos()", "acos", 'C "math.h"'),
        ("2.gcd(4)", "gcd", "cpp <numeric>"),
        ("unsafe 1.net_charge()", "net_charge", "cpp <api/metrics.hpp>"),
        ("unsafe 1.from_cpp()", "from_cpp", 'cpp "./extra.cpp"'),
    ]:
        text = "fun demo() { discard " + expression + " }"
        change(text)
        marker = expression.split(name)[0] + name
        edit = imports(marker, name)[directive]
        assert edit["range"]["start"] == edit["range"]["end"] == dict(line=0, character=0)
        change(edit["newText"] + text)
        query("hover", marker)
        assert not diagnostics[uri], (expression, diagnostics[uri])
        assert not imports(marker, name), (expression, imports(marker, name))
    change('import cpp "./extra.cpp"\nfun demo(): int = unsafe 1.from_cpp() + 2.from_cpp()')
    query("hover", "fun demo")
    errors = [d for d in diagnostics[uri] if "unsafe" in d["message"]]
    assert len(errors) == 1 and errors[0]["range"]["start"]["character"] >= source.splitlines()[1].index("2.from_cpp"), diagnostics[uri]
    for header, needs_unsafe in [('"./extra.cpp"', True), ("<api/metrics.hpp>", True), ("<algorithm>", False)]:
        change(f'import cpp {header}\nfun demo() {{ discard 1. }}')
        for preview in (True, False):
            if not preview:
                query("hover", "fun demo")
            gcd, = [item for item in completion_items("1.") if item["label"] == "gcd" and item.get("labelDetails", {}).get("description") == "cpp <numeric>"]
            assert ("unsafe" in gcd["labelDetails"].get("detail", "")) == needs_unsafe, (header, preview, gcd)


def check_async():
    # Make response ordering deterministic without relying on a fast compiler.
    hold.touch()
    original = "fun shipping_fee(): int = 42\nfun demo(): int = shipping_fee()\n"
    members = """struct Parcel { val code: int }
fun T.read_code<T>() = this.code
fun T.bad_code<T>() = this.missing
fun pack(): Parcel = Parcel(1)
fun inspect(parcel: Parcel): int = parcel.code + pack().code
fun inspect_module() { std.io.println("ready") }
fun inspect_number() = 1.abs()
"""
    try:
        change('import C "./local.h"\n' + original + members)
        loading = version
        deadline = time.monotonic() + 10
        while not waiting.exists() and time.monotonic() < deadline:
            time.sleep(0.01)
        assert waiting.exists()
        assert "shipping_fee" in complete("= shipping_")
        assert "io" in complete("std.")
        integer = complete("= 1.")
        assert {"abs", "is_even", "gcd", "putchar"} <= integer and not {"Parcel", "shipping_fee"} & integer, integer
        assert "std.math" not in imports("= 1.", "acos")
        for marker in ("parcel.", "pack()."):
            names = complete(marker)
            assert {"read_code", "code"} <= names and not {"abs", "bad_code"} & names, names
        change('import C "./local.h"\n' + original.replace("shipping_fee()", "shipping_new()"))
        assert "shipping_new" in complete("= shipping_")
        change(original)
        assert query("hover", "= shipping_")
        assert not timed_out.exists(), "Completion waited for an unrelated Clang child"
    finally:
        hold.unlink(missing_ok=True)
    change('import C "./local.h"\n' + original)
    assert query("hover", "= shipping_")
    assert loading not in published and loading + 1 not in published, published


def check_cpp():
    change("import cpp <ve")
    vector = next(x for x in query("completion", "<ve") if x["label"] == "vector")
    assert vector["textEdit"]["newText"] == "vector>"
    change("import cpp <vector>")
    vector = next(x for x in query("completion", "<ve") if x["label"] == "vector")
    assert vector["textEdit"]["newText"] == "vector"
    program = r'''
import cpp <vector>
import cpp <iostream>
fun main(): int {
    try {
        val xs = vector<int>()
        xs.push_back(42)
        discard (cout << xs[0] << '\n')
        return 0
    } catch { return 1 }
}
'''
    change(program)
    names = complete("xs.")
    assert {"push_back", "resize", "at", "size", "capacity"} <= names, names
    assert not any(name.startswith("_cpp_") for name in names), names
    assert not diagnostics[uri], diagnostics
    assert definition("cpp <vec")["uri"].endswith("/vector")
    for marker in ["= vec", "xs.pu", "cou"]:
        target = definition(marker)
        assert target["uri"].startswith("file:") and target["range"]["start"]["line"] > 0, target
        hover = str(query("hover", marker))
        assert "std::" in hover and "_cpp_" not in hover, hover
    assert "value: int" in str(query("hover", "xs.pu"))
    before = calls.read_text()
    change(program.replace("vector<int>", "vector<double>").replace("42", "1.5"))
    assert "value: double" in str(query("hover", "xs.pu"))
    assert not diagnostics[uri], diagnostics
    change(program.replace("xs.push_back(42)", "xs.p"))
    assert "push_back" in complete("xs.p")
    change(program)
    assert "std::vector" in str(query("hover", "xs.pu"))
    assert calls.read_text() == before

    generic = """
import cpp <numeric>
import cpp <optional>
fun demo(): int {
    val value = optional<int>(gcd(84, 42))
    return value.value()
}
"""
    change(generic)
    assert {"value", "value_or", "has_value", "reset"} <= complete("value."), diagnostics
    assert not diagnostics[uri], diagnostics
    for marker, spelling in [("= opt", "std::optional"), ("(gc", "std::gcd"), ("value.val", "std::optional")]:
        target = definition(marker)
        assert target and target["uri"].startswith("file:") and target["range"]["start"]["line"] > 0, target
        assert spelling in str(query("hover", marker)), query("hover", marker)
    before = calls.read_text()
    change(generic.replace("demo()", "demo(n: int)").replace("84", "n"))
    query("hover", "(gc")
    assert any("unsafe" in item["message"] for item in diagnostics[uri]), diagnostics
    change(generic.replace("84", "126"))
    assert "std::gcd" in str(query("hover", "(gc"))
    assert not diagnostics[uri] and calls.read_text() == before, diagnostics
    change(generic.replace("gcd(84, 42)", "cpp.gc"))
    assert "gcd" in complete("cpp.gc")
    change(generic.replace("gcd(84, 42)", "gcd(42)"))
    query("hover", "(gc")
    assert any("std::gcd" in item["message"] and item["range"]["start"]["line"] == 4
               for item in diagnostics[uri]), diagnostics
    change(generic)
    assert "value_or" in complete("value.") and not diagnostics[uri], diagnostics

    custom = include / "numbers.def"
    custom.write_text("inline int new_answer() { return 42; }\n")
    change("import cpp <num")
    assert "numbers.def" in complete("<num")
    change("import cpp <numbers.def>\nfun read(): int { unsafe { return new_answer() } }")
    assert definition("return new_")["uri"] == custom.as_uri()
    custom.write_text("\n" + custom.read_text())
    watched(custom)
    assert definition("return new_")["range"]["start"]["line"] == 1

    namespaced = root / "both.hpp"
    namespaced.write_text("namespace one { inline int sum(int a, int b) { return a+b; } }\n"
                          "namespace two { inline int sum(int a, int b) { return a+b+1; } }\n")
    change('import cpp "./both.hpp"\nfun read(): int { unsafe { return cpp.two.sum(1, 2) } }')
    assert "sum" in complete("cpp.two.")
    assert definition("cpp.two.s")["range"]["start"]["line"] == 1
    hover = str(query("hover", "cpp.two.s"))
    assert "two::sum" in hover and "_cpp_path_" not in hover, hover
    assert not diagnostics[uri], diagnostics

    nested = include / "counter.hpp"
    nested.write_text("struct Counter { int value() const { return 42; } };\n")
    header = root / "metrics.hpp"
    header.write_text('#include "counter.hpp"\n')
    change('import cpp "./me')
    assert "metrics.hpp" in complete("./me")
    change('import cpp "./metrics.hpp"\nfun read(): int { unsafe { val c = Counter(); return c.value() } }')
    assert "value" in complete("c.")
    assert not diagnostics[uri], diagnostics
    assert definition("./met")["uri"] == header.as_uri()
    assert definition("c.val")["uri"] == nested.as_uri()
    nested.write_text("\n" + nested.read_text())
    watched(nested)
    assert definition("c.val")["range"]["start"]["line"] == 1
    nested.write_text(nested.read_text().replace("value", "read_value"))
    watched(nested)
    names = complete("c.")
    assert "read_value" in names and "value" not in names, names
    change(source.replace("c.value()", "c.read_value()"))
    assert definition("c.read_v")["uri"] == nested.as_uri()
    assert not diagnostics[uri], diagnostics
    change(source.split("\n", 1)[1])
    assert "read_value" not in complete("c.")


with tempfile.TemporaryDirectory(prefix="jvav headers ") as temp:
    root = Path(temp).resolve()
    include = root / "include path"
    include.mkdir()
    uri = (root / "main.jvav").as_uri()
    calls = root / "calls"
    clang = os.environ.get("MAMBA_CLANG") or ("/usr/bin/clang" if sys.platform == "darwin" else shutil.which("clang"))
    calls.touch()
    wrapper = clang
    clangxx = os.environ.get("MAMBA_CLANGXX") or ("/usr/bin/clang++" if sys.platform == "darwin" else shutil.which("clang++"))
    cpp_wrapper = clangxx
    if sys.platform != "win32":
        wrapper = root / "clang"
        hold, waiting, timed_out = (root / name for name in ("hold", "waiting", "timed_out"))
        wrapper.write_text(f'''#!/bin/sh
echo run >> {shlex.quote(str(calls))}
if test -e {shlex.quote(str(hold))}; then
    touch {shlex.quote(str(waiting))}
    n=0
    while test -e {shlex.quote(str(hold))}; do
        if test "$n" -ge 300; then
            touch {shlex.quote(str(timed_out))}
            break
        fi
        n=$((n+1))
        sleep 0.02
    done
fi
exec {shlex.quote(clang)} "$@"
''')
        wrapper.chmod(0o700)
        if clangxx:
            cpp_wrapper = root / "clang++"
            cpp_wrapper.write_text(f'#!/bin/sh\necho cpp >> {shlex.quote(str(calls))}\nexec {shlex.quote(clangxx)} "$@"\n')
            cpp_wrapper.chmod(0o700)
    for enabled in [True, False]:
        diagnostics = {}
        published = []
        version = 0
        server = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  env=dict(os.environ, MAMBA_CLANG=str(wrapper), MAMBA_CLANGXX=str(cpp_wrapper or "")))
        try:
            options = dict(cIncludePaths=[str(include)], cHeaders=enabled)
            send("initialize", dict(locale="en", initializationOptions=options), True)
            send("initialized", {})
            if enabled:
                check()
                check_auto_imports()
                check_paths()
                if sys.platform != "win32":
                    check_async()
                if clangxx:
                    check_dot_import_calls()
                    check_cpp()
            else:
                before = calls.read_text()
                change("fun demo() { discard 1. }")
                assert not any(item.get("labelDetails", {}).get("description", "").startswith(("cpp ", "C ")) for item in completion_items("1."))
                change("fun demo() { discard cout }")
                assert not imports("cou", "cout") and not quick_fixes("cout")
                change('import C "./local.h"\nfun main(): int { return ble }\n')
                assert "blend_new" not in complete("ble")
                change('import C "./lo')
                assert "local.h" not in complete("./lo")
                change("import cpp <ve")
                assert "vector" not in complete("<ve")
                change('import cpp <vector>\nfun demo() { val xs = vector<int>() }')
                query("hover", "= vec")
                assert calls.read_text() == before
            send("shutdown", {}, True)
            send("exit", {})
            assert server.wait(timeout=5) == 0
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
