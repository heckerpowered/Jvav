"""Exercise proof reports, comparisons, and related diagnostic locations over stdio."""

from pathlib import Path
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
query("feeReport", "jvav/analyzeFunction", 2, 5, 1)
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
    = ((a as int64 + b) / 2) as int
"""
edit(11, average)
query("average", "textDocument/hover", 1, 5, 11)
query("minimum", "textDocument/hover", 3, 23, 11)
query("minimumSource", "textDocument/definition", 3, 23, 11)
edit(12, average.replace("((a as int64 + b) / 2) as int", "(a + b) / 2"))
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
    var wide = x as int64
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
fun narrow(x: int64): int requires x >= int32.min_value && x <= int32.max_value = x as int
"""
edit(26, limits)
for key, line, member in (("rangeMin", 0, "min_value"), ("intMin", 1, "min_value"),
                         ("unsignedMax", 2, "max_value"), ("contractMax", 3, "max_value")):
    query(key, "textDocument/hover", line, limits.splitlines()[line].index(member), 26)
for version, key, line in ((27, "intMembers", "fun f(): int = int."), (28, "valueMembers", "fun f(x: int): int = x.")):
    edit(version, line)
    query(key, "textDocument/completion", 0, len(line), version, context={"triggerKind": 2, "triggerCharacter": "."})
text_members = """constexpr fun label(): string = "Jvav"
constexpr val label_ = label()
constexpr val result_ = label_.code_units()
"""
edit(29, text_members)
use = text_members.splitlines()[2]
query("labelValue", "textDocument/definition", 2, use.index("label_"), 29)
query("units", "textDocument/hover", 2, use.index("code_units"), 29)
query("unitsDefinition", "textDocument/definition", 2, use.index("code_units"), 29)
text_uri = "jvav-stdlib:/builtins/string.jvav"
send("jvav/stdlibSource", {"uri": text_uri}, "textDeclarations")
edit(30, text_members.replace("code_units()", "code_un"))
query("unfinishedMember", "textDocument/definition", 2, use.index("code_units"), 30)
branches = """using cents = int[0..1000000]
fun reversed(net: cents): int ensures result >= 0 {
    if (net < 9900) return 800
    return 0
}
fun adjacent(x: int): int {
    if (x >= 0) return 0
    return -1
}
fun combined(x: int, y: int): int {
    if (x < 0) return 0
    if (y < 0) return 0
    return 800
}
fun tiers(x: int): int {
    if (x < 0) return -1
    if (x == 0) return 0
    return 800
}
fun eligible(x: int): bool = x >= 9900
"""
edit(31, branches)
for line, text in enumerate(branches.splitlines()):
    if text.startswith("fun "):
        query(text[4:text.index("(")], "textDocument/hover", line, 5, 31)
discounts = """import std.math
using cents = int[0..1000000]
using coupon = int[0..5000]
fun shipping_fee(net: cents): int {
    if (net >= 9900) return 0
    return 800
}
fun after_discount(total: cents, face: coupon): cents = total - min(total, face)
fun savings(total: cents, face: coupon): cents {
    val net = after_discount(total, face)
    val deduction = total - net
    val extra_fee = shipping_fee(net) - shipping_fee(total)
    return max(0, deduction - extra_fee)
}
fun quote(total: cents, face: coupon): int {
    val saved = savings(total, face)
    if (saved > face) return 42
    return saved
}
"""
edit(32, discounts)
query("savings", "textDocument/hover", 8, 5, 32)
query("savingsCall", "textDocument/hover", 15, 17, 32)
query("saved", "textDocument/hover", 15, 9, 32)
# Changing only the fee rule lets a one-cent coupon save 801 cents at the threshold.
edit(33, discounts.replace("net >= 9900", "net < 9900"))
query("revisedSavings", "textDocument/hover", 15, 17, 33)
range_loop = """fun sum(limit: int): int {
    var total = 0
    for (index in 0..<limit) {
        total += index
    }
    return total
}
"""
edit(34, range_loop)
query("rangeIndex", "textDocument/hover", 3, 18, 34)
query("rangeDefinition", "textDocument/definition", 3, 18, 34)
edit(35, range_loop.replace("0..<limit", "1..limit").replace("total += index", "index += 1"))
edit(36, range_loop.replace("0..<limit", "0.0..<limit"))
counted_loop = range_loop.replace("index in 0..<limit", "var index: int = 0; index < limit; index += 1")
edit(37, counted_loop.replace(";", ":"))
edit(38, counted_loop)

# Requests against the same document exercise invalidation of both the
# mathematical summary and the action computed from it.
examples = Path(__file__).resolve().parents[3] / "examples" / "discovery"


def action(key, line, column, kind="refactor.rewrite"):
    pos = {"line": line, "character": column}
    send("textDocument/codeAction", {"textDocument": {"uri": URI}, "range": {"start": pos, "end": pos},
                                     "context": {"only": [kind], "diagnostics": []}}, key)


floor_sum = (examples / "floor_sum.jvav").read_text()
edit(101, floor_sum)
query("periodic", "textDocument/hover", 0, 5, 101)
query("periodicReport", "jvav/analyzeFunction", 0, 5, 101)
action("reduceFloor", 9, 8)
edit(102, floor_sum.replace("i < x", "i <= x"))
query("changedPeriod", "textDocument/hover", 0, 5, 102)
action("wrongFloor", 9, 8)
edit(103, (examples / "last_batch.jvav").read_text())
query("obscured", "textDocument/hover", 0, 5, 103)
action("reduceBatch", 5, 8)

state = (examples / "state.jvav").read_text()
edit(104, state)
for i, line in enumerate(state.splitlines()):
    if line.startswith("fun "):
        name = line.split("(")[0].split()[1]
        if name in ("disable", "mark", "flip", "increment"):
            query("state-" + name, "textDocument/hover", i, 5, 104)
        if name in ("batch", "twice"):
            action("remove-" + name, i, 5)

edit(105, """import std.io
fun main(): int {
    println("hello")
    return 0
}
fun unknown_result(s: string): string = unknown_result(s)
fun partial(n: int): int {
    if (n < 0) return 1
    return partial(n)
}
""")
query("mainCosts", "textDocument/hover", 1, 5, 105)
query("mainSummary", "jvav/analyzeFunction", 1, 5, 105)
query("emptyCosts", "textDocument/hover", 5, 5, 105)
query("emptySummary", "jvav/analyzeFunction", 5, 5, 105)
query("someCosts", "textDocument/hover", 6, 5, 105)
query("someSummary", "jvav/analyzeFunction", 6, 5, 105)

edit(106, """fun points(n: int): int64 requires n >= 0 ensures result >= 0 {
    var total: int64 = 0
    for (var i = 0; i < n; i += 1) total += i
    return total
}
fun factor(x: int, y: int, z: int): int = x * y + x * z
fun unsafe_divide(x: int): int = x * x / x
fun documented(x: int): int = x /* keep */ + 0
""")
action("integrate", 2, 15, "quickfix")
action("factor", 5, 8)
action("divisionRewrite", 6, 5)
action("commentsRewrite", 7, 5)

with_delivery = discounts + """fun delivered(net: cents): cents = net + shipping_fee(net)
fun apply_coupon(total: cents, face: coupon): cents = delivered(after_discount(total, face))
"""
edit(107, with_delivery)
for i, line in enumerate(with_delivery.splitlines()):
    if line.startswith(("fun after_discount", "fun delivered", "fun apply_coupon")):
        query(line.split("(")[0].split()[1], "textDocument/hover", i, 5, 107)
edit(108, with_delivery.replace("9900", "12000"))
query("newThreshold", "textDocument/hover", len(with_delivery.splitlines()) - 2, 5, 108)

composition = (examples / "composition.jvav").read_text()
edit(109, composition)
for i, line in enumerate(composition.splitlines()):
    if line.startswith(("fun small(", "fun large(", "fun twice(")):
        action("compose-" + line.split("(")[0].split()[1], i, 5)

recurrences = (examples / "recurrences.jvav").read_text()
edit(110, recurrences)
query("sequence", "textDocument/hover", 0, 5, 110)
edit(111, recurrences.replace("left += right", "left += right + 1"))
query("changedSequence", "textDocument/hover", 0, 5, 111)

edit(112, """import std.memory.allocator
fun scratch(n: usize) {
    val pool = allocator<int>()
    val ptr = pool.allocate(n)
    pool.deallocate(ptr, n)
}
fun forward(n: usize) = scratch(n)
""")
query("forwardAllocation", "textDocument/hover", 6, 5, 112)
query("allocationCosts", "jvav/analyzeFunction", 6, 5, 112)

edit(113, """import std.math
fun wrapped(x: int, y: int) = gcd(x, y)
""")
query("genericGcd", "textDocument/hover", 1, 31, 113)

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
assert "fun min<int, int>(left: int, right: int): int" in replies["minimum"]["contents"]["value"], replies["minimum"]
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
    return replies[key]["contents"]["value"].split("```jvav\n", 1)[1].split("\n```", 1)[0]


def hover_text(key):
    return replies[key]["contents"]["value"]


def rewrite(key):
    assert len(replies[key]) == 1, replies[key]
    return replies[key][0]["edit"]["changes"][URI][0]


for version in range(101, 107):
    assert not diagnostics[version], diagnostics[version]
for line in ("result = gcd(a, b)", "ℤ/aℤ", "ord([b]) = a / gcd(a, b)", "⟨[b]⟩", "a - 1 steps"):
    assert line in hover_text("periodic") and line in replies["periodicReport"]["mathematics"], line
assert replies["periodicReport"]["complexity"] == {
    "time": "Θ(a)", "auxiliarySpace": "Θ(1)", "outputSpace": "Θ(1)",
    "stackDepth": "Θ(1)", "peakHeap": "0", "totalAllocation": "0"
}
assert "a % b" in rewrite("reduceFloor")["newText"]
assert "result = gcd" not in hover_text("changedPeriod") and not replies["wrongFloor"]
assert "result = gcd(amber, blue)" in hover_text("obscured")
assert "Θ(amber + blue)" in hover_text("obscured") and "amber % blue" in rewrite("reduceBatch")["newText"]
# The full report has a larger budget for the body of println than hover.
assert "ensures result == 0" in hover_code("mainCosts") and hover_text("mainCosts").count("unknown") < 6
if "complexity" in replies["mainSummary"]:
    assert replies["mainSummary"]["complexity"]["outputSpace"] == "Θ(1)"
assert "Complexity" not in hover_text("emptyCosts") and "complexity" not in replies["emptySummary"]
assert not any("Complexity" in line for line in replies["emptySummary"]["observations"])
assert "Complexity" in hover_text("someCosts") and hover_text("someCosts").count("unknown") == 5
assert replies["someSummary"]["complexity"]["outputSpace"] == "Θ(1)"
assert "State idempotence proved" in hover_text("state-disable")
assert "Commutes with reset_score" in hover_text("state-disable")
assert "State idempotence proved" not in hover_text("state-flip")
assert "Inverse of decrement" in hover_text("state-increment")
assert "State idempotence proved" in hover_text("state-mark") and "Safe retry is not established" in hover_text("state-mark")
assert not replies["remove-twice"]
removed = rewrite("remove-batch")
assert removed["newText"] == "" and "disable(user)" in state.splitlines()[removed["range"]["start"]["line"]]
assert "(n as int64)" in rewrite("integrate")["newText"] and " / 2" in rewrite("integrate")["newText"] and replies["integrate"][0]["kind"] == "quickfix"
assert rewrite("factor")["newText"] in ("x * (y + z)", "(y + z) * x")
assert not replies["divisionRewrite"] and not replies["commentsRewrite"]
assert "result = max(0, total - face)" in hover_text("after_discount") and "u + v <= 5000" in hover_text("after_discount")
assert "delivered(9899) = 10699" in hover_text("delivered") and "shipping_fee returned 800" in hover_text("delivered")
assert "apply_coupon(9900, 0) = 9900" in hover_text("apply_coupon") and "apply_coupon(9900, 1) = 10699" in hover_text("apply_coupon")
assert "delivered(11999) = 12799" in hover_text("newThreshold") and "delivered(9899)" not in hover_text("newThreshold")
assert not diagnostics[109], diagnostics[109]
assert rewrite("compose-small")["newText"] == "take(total, a + b)"
assert not replies["compose-large"]
assert rewrite("compose-twice")["newText"] == "trim(x)"
assert "Fibonacci(n) mod 2^64" in hover_text("sequence")
assert "Fibonacci" not in hover_text("changedSequence")
assert not diagnostics[112] and "noalloc" not in hover_code("forwardAllocation")
assert replies["allocationCosts"]["complexity"]["outputSpace"] == "0"
assert replies["allocationCosts"]["complexity"]["totalAllocation"] == "O(n)"
assert "gcd<int, int>" in hover_text("genericGcd") and "result = gcd(left, right)" in hover_text("genericGcd"), replies["genericGcd"]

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
assert not diagnostics[29], diagnostics[29]
assert replies["labelValue"]["uri"] == URI and replies["labelValue"]["range"]["start"]["line"] == 1
assert hover_code("units") == "fun code_units(): string_view"
assert "Operand" not in replies["units"]["contents"]["value"]
definition = replies["unitsDefinition"]
assert definition["uri"] == text_uri, definition
start, end = definition["range"]["start"], definition["range"]["end"]
declaration = replies["textDeclarations"].splitlines()[start["line"]]
assert start["line"] == end["line"] and declaration[start["character"]:end["character"]] == "code_units"
assert declaration == "fun string.code_units(): string_view"
assert replies["unfinishedMember"] is None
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
fee = hover_code("fee")
assert fee.splitlines()[1:] == ["    ensures result == (total >= 9900 ? 0 : 800)"], fee
assert "fun billing." not in fee and "inferred" not in fee, fee
assert replies["feeReport"]["ensures"] == ["result == 0 || result == 800", "(result == 0) == (total >= 9900)"], replies["feeReport"]
assert not diagnostics[31], diagnostics[31]
assert hover_code("reversed").splitlines()[1:] == ["    ensures result >= 0", "    ensures result == (net < 9900 ? 800 : 0)"], replies["reversed"]
assert hover_code("adjacent").splitlines()[1:] == ["    ensures result == (x >= 0 ? 0 : -1)"], replies["adjacent"]
assert hover_code("combined").splitlines()[1:] == ["    ensures result == 0 || result == 800"], replies["combined"]
assert "result == -1 || result == 0 || result == 800" in hover_code("tiers") and "?" not in hover_code("tiers"), replies["tiers"]
assert "result == (x >= 9900)" in hover_code("eligible") and "?" not in hover_code("eligible"), replies["eligible"]
savings = hover_code("savings")
assert savings == hover_code("savingsCall"), replies["savingsCall"]
assert savings.count("ensures result <= face") == 1 and "ensures result <= total" in savings, savings
assert hover_code("saved") == "val saved: cents\n    saved <= 5000", replies["saved"]
assert [d["message"] for d in diagnostics[32]] == ["condition is always false", "unreachable code"], diagnostics[32]
revised = hover_code("revisedSavings")
assert "result <= face" not in revised and "ensures result <= total" in revised, revised
assert not diagnostics[33], diagnostics[33]
assert not diagnostics[34], diagnostics[34]
assert "val index: int" in replies["rangeIndex"]["contents"]["value"], replies["rangeIndex"]
assert replies["rangeDefinition"]["range"]["start"] == {"line": 2, "character": 9}, replies["rangeDefinition"]
assert any("read-only variable 'index'" in item["message"] for item in diagnostics[35]), diagnostics[35]
assert any("common integer type" in item["message"] for item in diagnostics[36]), diagnostics[36]
assert [item["message"] for item in diagnostics[37]] == ["expected ';' after the for initializer", "expected ';' after the for condition"], diagnostics[37]
assert not diagnostics[38], diagnostics[38]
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
