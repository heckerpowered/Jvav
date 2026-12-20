"""Exercise proof reports, comparisons, and related diagnostic locations over stdio."""

import json
import subprocess
import sys

URI = "file:///proofs/check.jvav"
requests = []


def send(method, params, key=None):
    message = {"jsonrpc": "2.0", "method": method, "params": params}
    if key:
        message["id"] = key
    body = json.dumps(message).encode()
    requests.append(b"Content-Length: %d\r\n\r\n" % len(body) + body)


def edit(version, text):
    doc = {"uri": URI, "version": version}
    if version == 1:
        send("textDocument/didOpen", {"textDocument": dict(doc, languageId="jvav", text=text)})
    else:
        send("textDocument/didChange", {"textDocument": doc, "contentChanges": [{"text": text}]})


def query(key, method, line, column, version, **extra):
    send(method, {"textDocument": {"uri": URI, "version": version},
                  "position": {"line": line, "character": column}, **extra}, key)


source = """namespace billing
fun is_even(x: int): bool = (x & 1) == 0
fun fee(total: int): int {
    if (total >= 9900) return 0
    return 800
}
fun remaining(total: int, used: int): int
    requires total >= 0 && used >= 0 && used <= total = total - used
fun normalize(v: int): int {
    if (v < 0) return 0
    if (v > 100) return 100
    return v
}
"""
previous = source.replace("(x & 1)", "x % 2")
send("initialize", {"locale": "en"}, "init")
send("initialized", {})
edit(1, source)
query("fee", "textDocument/hover", 2, 5, 1)
query("money", "textDocument/hover", 6, 5, 1)
query("normalize", "jvav/analyzeFunction", 10, 8, 1)
query("same", "jvav/compareFunction", 1, 8, 1, previousText=previous)
query("badSource", "jvav/compareFunction", 1, 8, 1, previousText="namespace billing\nfun is_even(x: int): bool = unknown")
query("other", "jvav/compareFunction", 1, 8, 1, previousText=previous.replace("billing", "another"))
query("noFunction", "jvav/analyzeFunction", 0, 2, 1)
edit(2, source.replace("(x & 1) == 0", "(x & 1) != 0"))
query("stale", "jvav/compareFunction", 1, 8, 1, previousText=previous)
query("changed", "jvav/compareFunction", 1, 22, 2, previousText=previous)
edit(3, """fun average(a: int, b: int): int requires a >= 0 && b >= 0 ensures result >= 0 {
    return (a + b) / 2
}
""")
edit(4, source)
query("restored", "jvav/compareFunction", 1, 8, 4, previousText=previous)
wide = """namespace billing
private fun score(x: int): int = x + 1
fun large(x: uint64): uint64 = x
"""
edit(5, wide)
query("uint64Limits", "textDocument/hover", 2, 13, 5)
query("privateReport", "jvav/analyzeFunction", 1, 14, 5)
query("privateDifference", "jvav/compareFunction", 1, 14, 5, previousText=wide.replace("x + 1", "x"))
query("largeDifference", "jvav/compareFunction", 2, 7, 5,
      previousText=wide.replace("uint64 = x", "uint64 requires x < 18446744073709551615 = x"))
division = "fun divide(a: int, b: int): int = a / b"
edit(6, division)
query("division", "textDocument/hover", 0, 5, 6)
query("divisor", "textDocument/hover", 0, division.rindex("b"), 6)
query("dividend", "textDocument/hover", 0, division.rindex("a"), 6)
query("divisionReport", "jvav/analyzeFunction", 0, 5, 6)
edit(7, "private " + division)
query("privateDivision", "textDocument/hover", 0, 13, 7)
edit(8, division.replace(" = ", " requires true = "))
query("all", "textDocument/hover", 0, 5, 8)
edit(9, division.replace(" = a / b", " requires true {\n    if (b == 0) return 0\n    return a / b\n}"))
query("guarded", "textDocument/hover", 0, 5, 9)
edit(10, division.replace(" = ", " requires b != 0 = "))
query("declared", "textDocument/hover", 0, 5, 10)
average = """import std.math
fun average(a: int, b: int): int
    requires a >= 0 && b >= 0
    ensures result >= min(a, b) && result <= max(a, b)
    = (int)(((int64)a + b) / 2)
"""
edit(11, average)
query("average", "textDocument/hover", 1, 5, 11)
query("minimum", "textDocument/hover", 3, 23, 11)
query("minimumSource", "textDocument/definition", 3, 23, 11)
edit(12, average.replace("(int)(((int64)a + b) / 2)", "(a + b) / 2"))
edit(13, "fun square(x: int): int = x * x + 2 * x + 1")
query("square", "jvav/compareFunction", 0, 6, 13, previousText="fun square(x: int): int = (x + 1) * (x + 1)")
shipping = """fun shipping_fee(total: int): int {
    if (total >= 9900) return 0
    return 800
}
fun test(total: int): int {
    val fee = shipping_fee(total)
    if (fee == 0) {
        if (fee < 9900) { val free = fee }
    } else {
        val paid = fee
    }
    return fee
}
fun bounded(n: int): int {
    var price = n
    if (price >= 0 && price <= 100) {
        val previous = price
        price = 42
        return price
    }
    return price
}
fun adjusted(total: int): int {
    var fee = shipping_fee(total)
    if (fee == 0) fee = -1
    return fee
}
"""
edit(14, shipping)
for key, line, column in (("initial", 5, 8), ("condition", 6, 8), ("free", 7, 12), ("paid", 9, 19),
                          ("joined", 11, 11), ("unknown", 14, 8), ("shortCircuit", 15, 22),
                          ("bounded", 16, 23), ("assigned", 18, 15), ("adjusted", 25, 11)):
    query(key, "textDocument/hover", line, column, 14)
edit(15, shipping.replace("return 800", "return 500"))
query("changedFee", "textDocument/hover", 9, 19, 15)
edit(16, """fun tier(n: int): int {
    if (n == 0) return n
    if (n == 1) return 100
    if (n == 2) return 200
    if (n == 3) return 300
    return 800
}
fun total(n: int): int {
    val fee = tier(n)
    return fee
}
""")
query("parameter", "textDocument/hover", 1, 23, 16)
query("manyFees", "textDocument/hover", 8, 8, 16)
distance = """fun distance_squared(x: int, y: int): int64 {
    val dx: int64 = x
    val dy: int64 = y
    return dx * dx + dy * dy
}
"""
edit(17, distance)
query("distance", "textDocument/hover", 0, 6, 17)
query("dxDeclaration", "textDocument/hover", 1, 8, 17)
query("dxRead", "textDocument/hover", 3, 11, 17)
query("int64Limits", "textDocument/hover", 1, 12, 17)
edit(18, distance.replace(" {", " requires x >= 0 && y >= 0 {"))
query("boundedDistance", "textDocument/hover", 0, 6, 18)
query("nonnegativeDx", "textDocument/hover", 3, 11, 18)
dead = shipping.replace("if (fee < 9900) { val free = fee }", "if (fee > 9900) {\n            fee\n            val free = fee\n        }")
edit(19, dead)
query("deadTest", "textDocument/hover", 7, 12, 19)
query("deadRead", "textDocument/hover", 8, 12, 19)
query("laterDeadRead", "textDocument/hover", 9, 23, 19)
query("liveElse", "textDocument/hover", 12, 19, 19)
edit(20, dead.replace("fee > 9900", "fee < 9900"))
query("liveAgain", "textDocument/hover", 8, 12, 20)
edit(21, dead.replace("fee > 9900", "total > 12000"))
query("unknownTest", "textDocument/hover", 8, 12, 21)
edit(22, shipping.split("fun test(")[0] + """fun check(total: int): int {
    var fee = shipping_fee(total)
    if (fee == 400) fee = -1
    if (fee == 0) return 0
    if (fee != 800) { fee }
    return fee
}
""")
query("afterDeadWrite", "textDocument/hover", 7, 8, 22)
query("afterEarlyReturn", "textDocument/hover", 8, 23, 22)
edit(23, """fun fixed(): int {
    val fee = 0
    if (fee > 9900) return fee
    return fee
}
""")
query("foldedTest", "textDocument/hover", 2, 8, 23)
query("foldedRead", "textDocument/hover", 2, 27, 23)
edit(24, """fun fixed_loop() {
    val fee = 0
    while (fee > 9900) { fee }
}
""")
query("foldedLoop", "textDocument/hover", 2, 25, 24)
widening = """fun widen(x: int): int64 = x
fun declared(x: int): int64 ensures result <= 2147483647 = x
fun ranges(x: int, other: int64, b: uint8) {
    var wide = (int64)x
    if (wide != 0) wide
    if (wide < 10) wide
    wide = other
    if (wide >= -2147483648 && wide <= 2147483647) wide
    val code: int = b
    if (code > 10) code
    val copy = widen(x)
    val minimum: int64 = -2147483648
    minimum
}
fun lower_limit(): int64 = -2147483648
fun custom(x: bitint(17)): int64 {
    val wide: int64 = x
    return wide
}
"""
edit(25, widening)
query("widen", "textDocument/hover", 0, 5, 25)
query("explicitBound", "textDocument/hover", 1, 5, 25)
for key, line, name in (("cast", 3, "wide"), ("nonzero", 4, "wide"), ("upper", 5, "wide"),
                        ("checked", 7, "wide"), ("byte", 8, "code"), ("byteLower", 9, "code"),
                        ("wideCopy", 10, "copy"), ("minDecl", 11, "minimum"), ("minRead", 12, "minimum"),
                        ("lowerLimit", 14, "lower_limit"), ("customWidth", 17, "wide")):
    query(key, "textDocument/hover", line, widening.splitlines()[line].rindex(name), 25)
limits = """using Count = int64[int.min_value..int.max_value]
fun low(): int = int.min_value
fun high(): uint64 = uint64.max_value
fun narrow(x: int64): int requires x >= int32.min_value && x <= int32.max_value = (int)x
"""
edit(26, limits)
for key, line, member in (("rangeMin", 0, "min_value"), ("intMin", 1, "min_value"),
                         ("unsignedMax", 2, "max_value"), ("contractMax", 3, "max_value")):
    query(key, "textDocument/hover", line, limits.splitlines()[line].index(member), 26)
for version, key, line in ((27, "intMembers", "fun f(): int = int."), (28, "valueMembers", "fun f(x: int): int = x.")):
    edit(version, line)
    query(key, "textDocument/completion", 0, len(line), version, context={"triggerKind": 2, "triggerCharacter": "."})
send("shutdown", {}, "end")
send("exit", {})

response = subprocess.run([sys.argv[1]], input=b"".join(requests), capture_output=True, check=True, timeout=90)
replies, diagnostics = {}, {}
data = response.stdout
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    size = int(header.split(b":")[1])
    message = json.loads(data[:size])
    data = data[size:]
    if "id" in message:
        if message["id"] == "stale":
            assert message["error"]["code"] == -32801, message
            replies["stale"] = True
        else:
            assert "error" not in message, message
            replies[message["id"]] = message["result"]
    elif message["method"] == "textDocument/publishDiagnostics":
        params = message["params"]
        diagnostics[params["version"]] = params["diagnostics"]

features = replies["init"]["capabilities"]["experimental"]
assert not diagnostics[11] and not diagnostics[13], diagnostics
assert "ensures result >= min(a, b)" in replies["average"]["contents"]["value"], replies["average"]
assert "fun min(" in replies["minimum"]["contents"]["value"], replies["minimum"]
assert "math/integer.jvav" in str(replies["minimumSource"]), replies["minimumSource"]
assert any("violates ensures result >= min(a, b)" in item["message"] for item in diagnostics[12][0]["relatedInformation"])
assert replies["square"]["status"] == "equivalent", replies["square"]
assert not diagnostics[16] and not diagnostics[21], diagnostics
for version in (14, 15, 20):
    assert [d["message"] for d in diagnostics[version]] == ["condition is always true"], diagnostics[version]
    assert diagnostics[version][0]["severity"] == 2
for version in (19, 22, 23, 24):
    expected = ["condition is always false", "unreachable code"] * (2 if version == 22 else 1)
    assert [d["message"] for d in diagnostics[version]] == expected, diagnostics[version]
    assert all(d["severity"] == 2 for d in diagnostics[version])
assert [d["range"]["start"] for d in diagnostics[19]] == [{"line": 7, "character": 12}, {"line": 8, "character": 12}]


def hover_code(key):
    return replies[key]["contents"]["value"].split("\n```", 1)[0].split("\n", 1)[1]


for key in ("initial", "condition", "joined"):
    assert hover_code(key) == "val fee: int\n    fee == 0 || fee == 800", replies[key]
assert hover_code("free") == "val fee: int = 0", replies["free"]
for key in ("deadTest", "deadRead", "laterDeadRead", "liveAgain", "unknownTest", "foldedTest", "foldedRead", "foldedLoop"):
    assert hover_code(key) == "val fee: int = 0", replies[key]
    assert ("This code is unreachable" in replies[key]["contents"]["value"]) == (key in ("deadRead", "laterDeadRead", "foldedRead", "foldedLoop")), replies[key]
assert hover_code("afterDeadWrite") == "var fee: int\n    fee == 0 || fee == 800", replies["afterDeadWrite"]
assert hover_code("afterEarlyReturn") == "var fee: int = 800", replies["afterEarlyReturn"]
assert "This code is unreachable" in replies["afterEarlyReturn"]["contents"]["value"]
assert hover_code("liveElse") == "val fee: int = 800", replies["liveElse"]
assert hover_code("paid") == "val fee: int = 800", replies["paid"]
assert hover_code("unknown") == "var price: int", replies["unknown"]
assert hover_code("shortCircuit") == "var price: int\n    price >= 0", replies["shortCircuit"]
assert hover_code("bounded") == "var price: int\n    price >= 0 && price <= 100", replies["bounded"]
assert hover_code("assigned") == "var price: int = 42", replies["assigned"]
assert hover_code("adjusted") == "var fee: int\n    fee == -1 || fee == 800", replies["adjusted"]
assert hover_code("changedFee") == "val fee: int = 500", replies["changedFee"]
assert hover_code("parameter") == "n: int\n    n == 0", replies["parameter"]
assert hover_code("manyFees") == "val fee: int\n    fee >= 0 && fee <= 800", replies["manyFees"]
assert "ensures result ≡ x * x + y * y (mod 2^64)" in hover_code("distance"), replies["distance"]
assert "result >= 0" not in hover_code("distance")
assert "ensures result == x * x + y * y" in hover_code("boundedDistance"), replies["boundedDistance"]
assert "ensures result >= 0" in hover_code("boundedDistance")
assert hover_code("dxDeclaration") == hover_code("dxRead") == "val dx: int64\n    dx >= int32.min_value && dx <= int32.max_value", replies["dxRead"]
assert "`-9223372036854775808` through `9223372036854775807`" in replies["int64Limits"]["contents"]["value"]
assert "`0` through `18446744073709551615`" in replies["uint64Limits"]["contents"]["value"]
assert hover_code("nonnegativeDx") == "val dx: int64\n    dx >= 0 && dx <= int32.max_value", replies["nonnegativeDx"]
assert not diagnostics[25], diagnostics[25]
assert hover_code("widen").splitlines()[1:] == ["    ensures result == x"], replies["widen"]
assert "ensures result <= 2147483647" in hover_code("explicitBound"), replies["explicitBound"]
wide_range = "var wide: int64\n    wide >= int32.min_value && wide <= int32.max_value"
assert hover_code("cast") == hover_code("checked") == wide_range, replies["cast"]
assert hover_code("nonzero") == wide_range + " && wide != 0", replies["nonzero"]
assert hover_code("upper") == "var wide: int64\n    wide >= int32.min_value && wide <= 9", replies["upper"]
assert hover_code("byte") == "val code: int\n    code >= uint8.min_value && code <= uint8.max_value", replies["byte"]
assert hover_code("byteLower") == "val code: int\n    code >= 11 && code <= uint8.max_value", replies["byteLower"]
assert hover_code("wideCopy") == "val copy: int64\n    copy >= int32.min_value && copy <= int32.max_value", replies["wideCopy"]
assert hover_code("minDecl") == hover_code("minRead") == "val minimum: int64 = -2147483648", replies["minDecl"]
assert "ensures result == -2147483648" in hover_code("lowerLimit"), replies["lowerLimit"]
assert hover_code("customWidth") == "val wide: int64\n    wide >= -65536 && wide <= 65535", replies["customWidth"]
assert not diagnostics[26], diagnostics[26]
assert hover_code("rangeMin") == hover_code("intMin") == "constexpr val int.min_value: int = -2147483648"
assert hover_code("unsignedMax") == "constexpr val uint64.max_value: uint64 = 18446744073709551615"
assert hover_code("contractMax").endswith(" = 2147483647")
members = {item["label"]: item for item in replies["intMembers"]}
assert members["min_value"]["detail"] == hover_code("intMin") and members["max_value"]["kind"] == 21
assert all(item["label"] not in ("min_value", "max_value") for item in replies["valueMembers"])
assert features["compareFunction"] and features["analyzeFunction"]
assert replies["stale"] and replies["noFunction"] is None
assert replies["same"]["status"] == replies["restored"]["status"] == "equivalent", replies["same"]
assert replies["badSource"]["status"] == replies["other"]["status"] == "unknown"
assert replies["same"]["function"] == "is_even"
assert replies["privateReport"]["function"] == replies["privateDifference"]["function"] == "score"
assert "$private" not in str(replies["privateReport"])
assert replies["privateDifference"]["status"] == "different"
assert replies["largeDifference"]["counterexample"] == {
    "inputs": [{"name": "x", "value": "18446744073709551615"}], "before": "rejected", "after": "accepted"
}, replies["largeDifference"]
difference = replies["changed"]
assert difference["status"] == "different", difference
assert difference["counterexample"] == {
    "inputs": [{"name": "x", "value": "0"}], "before": "true", "after": "false"
}, difference
assert "Idempotent" in " ".join(replies["normalize"]["properties"]), replies["normalize"]
fee = replies["fee"]["contents"]["value"]
assert "\n    ensures result == 0 || result == 800" in fee, fee
assert "\n    ensures (result == 0) == (total >= 9900)" in fee, fee
assert "fun billing." not in fee and "inferred" not in fee and "ensures result <= 800" not in fee, fee
money = replies["money"]["contents"]["value"]
assert "result + used == total" in money and "result <= total" in money and "result >= 0" in money, money
assert "-2147483647" not in money, money
assert not diagnostics[1] and not diagnostics[4], diagnostics
assert len(diagnostics[3]) == 1 and diagnostics[3][0]["severity"] == 1, diagnostics
notes = diagnostics[3][0]["relatedInformation"]
assert any("counterexample" in note["message"] for note in notes), notes
assert any("wraps" in note["message"] and note["location"]["range"]["start"] == {"line": 1, "character": 12}
           for note in notes), notes
assert any("result = -1073741824" in note["message"] and note["location"]["range"]["start"] ==
           {"line": 0, "character": 67} for note in notes), notes
assert all(not diagnostics[v] for v in (6, 7, 9, 10)), diagnostics
for key in ("division", "privateDivision", "divisor"):
    hover = replies[key]["contents"]["value"]
    signature, advice = hover.split("\n```", 1)
    assert "requires" not in signature and "Consider declaring `requires b != 0`" in advice, hover
assert "requires" not in replies["divisionReport"]["signature"]
assert "requires" not in replies["dividend"]["contents"]["value"]
assert len(diagnostics[8]) == 1 and "counterexample was found" in diagnostics[8][0]["message"], diagnostics[8]
assert any("b = 0" in note["message"] for note in diagnostics[8][0]["relatedInformation"])
for key, clause in (("all", "requires true"), ("guarded", "requires true"), ("declared", "requires b != 0")):
    hover = replies[key]["contents"]["value"]
    assert clause in hover and "Consider declaring" not in hover, hover
print("Function analysis, hover, version comparison and counterexamples passed.")
