"""Check success-scoped argument declarations and scan's default input."""


def verify(run, reject):
    run(r"""
fun answer(output: mut int): bool { output = 42; return true }
fun copy<T>(value: T, output: mut T): bool { output = value; return true }
fun reference(mut ref x: int): bool { x = 10; return true }
fun fail(output: mut int): bool { output = 9; return false }
fun main(): int {
    if (answer(var i)) { i += 1; if (i != 43) return 1 } else return 2
    if (copy(19, val value)) { if (value != 19) return 3 } else return 4
    if (reference(val v: int)) { if (v != 10) return 5 } else return 6
    if (copy(value: "saved", output: val text)) { if (text != "saved") return 7 } else return 8
    var old = 3
    if (fail(var old)) return 9
    else old += 1
    return old - 4
}
""")
    run(r"""
import std.collections
fun main(): int {
    val table = hash_map<int, int>()
    table[2] = 19
    if (table.try_get(2, val result)) { if (result != 19) return 1 } else return 2
    if (table.try_get(3, var missing)) return 3
    var old = 1
    if (table.try_get(4, old) || old != 1) return 4
    val tree = map<int, string>()
    tree[1] = "abc"
    if (tree.try_get(1, var word)) { if (word != "abc") return 5 } else return 6
    val flat = flat_map<int, int>()
    flat[1] = 9
    if (flat.try_get(1, val number)) { if (number != 9) return 7 } else return 8
    return 0
}
""")
    run(r"""
import std.io
import std.io.buffer
import std.format.integer
fun main(): int {
    val input = memory_buffer(128)
    input.write("2a 16 true 1 2 3 end 7 bad")
    if (input.try_scan(hex(val a: int), var b: uint16, val c: bool)) {
        if (a != 42 || b != 16 || !c) return 1
    } else return 2
    var sum = 0
    while (try_scan(input, var n: int)) {
        if (n == 2) continue
        sum += n
    }
    if (sum != 4) return 3
    var existing = 0
    if (input.try_scan(existing, val next: int)) return 4
    if (existing != 7) return 5
    return 0
}
""")
    run(r"""
import std.io
import std.system
import std.format.integer
import std.memory
struct empty { fun read_some(dst: span<byte>): io_result = io_result(0, 0) }
fun main(): int {
    if (try_scan(var a: int, val b: int)) {
        if (a + b != 42) return 1
    } else return 2
    if (try_scan(hex(val c: uint64))) {
        if (c != 255) return 3
    } else return 4
    var v = 0
    val device = empty()
    if (scan_checked(device, v) != -2 || scan_checked(empty(), v) != -2) return 5
    if (!try_scan(v) || v != 9) return 6
    if (!try_scan(stdin(), v) || v != 10) return 7
    if (!stdin().try_scan(v) || v != 11) return 8
    if (!try_scan(hex(ref v)) || v != 15) return 9
    if (scan_checked(v) != -3 || v != 15) return 10
    if (scan_checked(v) != -2) return 11
    return 0
}
""", stdin="20 22 ff 9 10 11 f invalid\n")
    run(r"""
import std.io
import std.format.integer
fun fill(output: mut int) { output = 42 }
fun main(): int {
    fill(val answer)
    if (!try_scan(hex(val id: int), var count: int)) return 1
    count += 1
    if (id != answer || count != 4) return 2
    if (!try_scan(var next: int)) return 3
    else if (next != 8) return 4
    return 0
}
""", stdin="2a 3 8")
    head = """
fun read(x: mut int): bool { x = 42; return true }
fun invert(x: bool): bool = !x
fun main(): int {
"""
    reject(head + "if (read(val x)) x = 2; return 0 }", "read-only")
    reject(head + "if (read(var x)) return x; else return x }", "undeclared identifier 'x'")
    reject(head + "if (read(var x)) return x; return x }", "undeclared identifier 'x'")
    reject(head + "while (read(val x)) break; return x }", "undeclared identifier 'x'")
    reject(head + "if (invert(val b)) return 1; return 0 }", "writable parameter")
    reject(head + "if (invert(read(val x))) return x; return 0 }", "successful call")
    reject(head + "if (true || read(val x)) return x; return 0 }", "successful call")
    reject(head + "if (!read(val x)) {} return x }", "successful call")
    reject(head + "read(var x); return x }", "successful call")
    reject(head + "discard read(var x); return 0 }", "successful call")
    reject(head + "if (!read(val x)) return x; return 0 }", "undeclared identifier 'x'")
    reject("import std.io\nfun main(): int { if (try_scan(var n)) return n; return 0 }", "cannot infer the output type")
    reject("import std.io\nfun main(): int { if (try_scan(var n: int, val n: int)) return n; return 0 }", "binding name")

    run(r"""
import std.io
import std.io.buffer

enum failure { expected }

fun produce(text: string, result: mut string, ok: bool): bool {
    result = text
    return ok
}

fun produce_pair(text: string, a: mut string, b: mut string) {
    a = text
    b = text
}

fun fail(result: mut string) {
    result = format("partial", 29)
    throw failure.expected
}

fun copy_text<T>(text: T, dst: mut T): bool {
    dst = text
    return true
}

fun take(text: string): string {
    if (produce(text, val value: string, true)) return value
    return ""
}

fun main(): int {
    val input = memory_buffer(128)
    var saved = ""
    for (var i = 0; i < 96; i += 1) {
        val expected = format("word", i)
        input.clear()
        input.write(expected)
        input.write(" more")
        input.scan(val first: string, var second: string)
        if (first != expected || second != "more") return 1
        second = "changed"
        if (first != expected || second != "changed") return 2
        produce_pair(first, val left, val right)
        if (left != first || right != expected) return 3
        if (produce(expected, val ignored: string, false)) return 4
        try { fail(val ignored: string); return 5 } catch (failure.expected) {}
        if (take(expected) != expected) return 6
        if (i != 0 && saved != format("word", i - 1)) return 7
        saved = right
    }
    if (saved != "word95") return 8
    if (!copy_text(saved, val copy)) return 9
    saved = ""
    if (copy != "word95") return 10
    return 0
}
""")
