"""Scan UTF-8 and decimal fields from standard input and byte streams."""


def verify(run, reject):
    run(r"""
import std.io
import std.io.buffer
import std.memory
import std.format.integer

fun main(): int {
    val input = memory_buffer(256)
    input.write("-80000000:+101:-77:ffFFffFFffFFffFF ")
    input.scan(hex(val h: int), ':', bin(val b: int), ':', oct(val o: int), ':', hex(val w: uint64))
    if (h != int.min_value || b != 5 || o != -63 || w != uint64.max_value) return 1

    var big: uint64 = 7
    input.write("10000000000000000:ff 788:71 102:11 ")
    if (input.scan_checked(hex(ref big), ':') != -4 || big != 7) return 2
    if (!input.try_scan(hex(ref big)) || big != 255) return 3
    if (input.scan_checked(oct(ref big), ':') != -3 || big != 255) return 4
    if (!input.try_scan(oct(ref big)) || big != 57) return 5
    if (input.scan_checked(bin(ref big), ':') != -3 || big != 57) return 6
    if (!input.try_scan(bin(ref big)) || big != 3) return 7

    // Include punctuation between the digit ranges and every high byte.
    for (var code = 0; code < 256; code += 1) {
        input.clear()
        val field: byte[4] = {49, code as byte, 32, 55}
        input.write(span<view byte>(field))
        var digit = -1
        if (code >= 48 && code <= 57) digit = code - 48
        if (code >= 65 && code <= 70) digit = code - 55
        if (code >= 97 && code <= 102) digit = code - 87
        var value = 42
        val status = input.scan_checked(hex(ref value))
        if (digit >= 0) {
            if (status != 0 || value != 16 + digit) return 8
        } else if (code == 32 || (code >= 9 && code <= 13)) {
            if (status != 0 || value != 1) return 9
        } else if (status != -3 || value != 42) return 10
        if (!input.try_scan(value) || value != 7 || input.cursor != input.size) return 11
    }

    input.clear()
    input.write(" \t- 12:+ AB:100000000:9")
    var number = 37
    if (input.scan_checked(hex(ref number), ':') != -3 || number != 37 || input.cursor != 4) return 12
    input.scan(hex(ref number), ':')
    if (number != 18 || input.cursor != 7) return 13
    if (input.scan_checked(hex(ref number), ':') != -3 || number != 18 || input.cursor != 9) return 14
    input.scan(hex(ref number), ':')
    if (number != 171 || input.cursor != 12) return 15
    if (input.scan_checked(hex(ref number), ':') != -4 || number != 171 || input.cursor != 22) return 16
    if (!input.try_scan(number) || number != 9 || input.cursor != input.size) return 17
    return 0
}
""")

    run(r"""
import std.io
import std.concurrency.async
import std.format.integer
async fun main(): awaitable<int> {
    scan(val input: string)
    scan(hex(val address: uint64), var count: int)
    count += 1
    if (input != "猫" || address != 42 || count != 4) return 1
    try { scan(val missing: string); return 2 } catch (scan_error.end_of_input) {}
    return 0
}
""", stdin="猫 2a 3")

    run(r"""
import std.io
import std.io.buffer
import std.memory
class broken {
    fun read_some(dst: span<byte>): io_result = io_result(0, -1)
}
fun main(): int {
    val input = memory_buffer(128)
    input.write("42 bad 1e999 3.5 -2.75 end")
    var first = 0
    var failed = 7
    var last = 9
    try { input.scan(first, failed, last); return 1 } catch (scan_error.invalid_input) {}
    if (first != 42 || failed != 7 || last != 9) return 2
    try { scan(input, val huge: double); return 3 } catch (scan_error.overflow) {}
    input.scan(val score: float, val limit: double)
    if (score != 3.5F || limit != -2.75) return 4
    if (!input.try_scan(val word: string)) return 5
    if (word != "end" || input.try_scan(last) || last != 9) return 6
    try { scan(broken(), last); return 7 } catch (scan_error.read_failed) {}
    return last - 9
}
""")

    head = "import std.io\nfun main(): int { "
    reject(head + "scan(val n: int); n = 3; return n }", "read-only")
    reject(head + "try { scan(val n: int) } catch { return n } return 0 }", "undeclared identifier 'n'")
    reject(head + "try_scan(val n: int); return n }", "successful call")
    reject("import std.io\nimport std.format.integer\nfun main(): int { try_scan(hex(val n: int)); return n }", "successful call")
    reject(head + "if (try_scan(val n: int)) return n; return n }", "undeclared identifier 'n'")

    run(r"""
import std.io
import std.concurrency.async
async fun main(): awaitable<int> {
    if (!try_scan(val input: string, val score: float, var limit: double)) return 1
    if (input != "猫😺" || score != -3.25F || limit != 100.0) return 2
    if (try_scan(val last: string)) {
        if (last != "tail") return 3
    } else return 4
    var text = "kept"
    if (scan_checked(text) != -2 || text != "kept") return 5
    return 0
}
""", stdin=" \t猫😺 -3.25 +1e2\r\ntail")

    run(r"""
import std.io
import std.io.buffer
import std.memory
fun main(): int {
    val input = memory_buffer(1024)
    for (i in 0..<100) input.write("猫")
    val raw: byte[9] = {0, 65, 32, 0xc0, 0x80, 98, 32, 111, 107}
    input.write(span<view byte>(raw))
    var text = ""
    if (!input.try_scan(text) || text.size() != 302 || text[300] != 0 || text[301] != 'A') return 1
    if (input.scan_checked(text) != -3 || text.size() != 302) return 2
    if (!input.try_scan(text) || text != "ok") return 3
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory
fun main(): int {
    val input = memory_buffer(2048)
    input.write(".5 3. -0 -1e-999 1.401298464324817e-45 5e-324 3.4028234663852886e38 1.7976931348623157e308 ")
    input.write("1.000000059604644775390625 9007199254740993 1.000000059604644775390625")
    for (i in 0..<800) input.write("0")
    input.write("1")
    if (!input.try_scan(val a: double, val b: float, val c: float, val d: double)) return 1
    if (a != 0.5 || b != 3.0F || bit_cast<uint32>(c) != 0x80000000 || bit_cast<uint64>(d) != 0x8000000000000000) return 2
    var f: float = 0.0F
    var g = 0.0
    if (!input.try_scan(f, g) || bit_cast<uint32>(f) != 1 || bit_cast<uint64>(g) != 1) return 3
    if (!input.try_scan(f, g) || bit_cast<uint32>(f) != 0x7f7fffff || bit_cast<uint64>(g) != 0x7fefffffffffffff) return 4
    if (!input.try_scan(f, g) || f != 1.0F || g != 9007199254740992.0) return 5
    if (!input.try_scan(f) || bit_cast<uint32>(f) != 0x3f800001) return 6
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
fun main(): int {
    val input = memory_buffer(256)
    input.write("word 1e+ . + e2 1.2.3 1.3z 1e-1e2 NaN inf 1e999x -3.5e38 1e309 +007.50E-1")
    var first = "old"
    var f = 7.0F
    var d = 9.0
    if (scan_checked(input, first, d, f) != -3 || first != "word" || d != 9.0 || f != 7.0F) return 1
    for (i in 0..<9) if (input.scan_checked(f) != -3 || f != 7.0F) return 2
    if (input.scan_checked(f) != -4 || f != 7.0F) return 3
    if (input.scan_checked(d) != -4 || d != 9.0) return 4
    if (!input.try_scan(d) || d != 0.75) return 5
    if (input.scan_checked(f) != -2 || input.scan_checked(d) != -2) return 6
    return 0
}
""")

    run(r"""
import std.io
import std.memory
class interrupted {
    mut var sent = false
    fun read_some(dst: span<byte>): io_result {
        if (this.sent || dst.length == 0) return io_result(0, -1)
        this.sent = true
        dst[0] = 53
        return io_result(1, 0)
    }
}
fun main(): int {
    var text = "kept"
    var f = 2.0F
    var d = 3.0
    if (scan_checked(interrupted(), text) != -1 || text != "kept") return 1
    if (scan_checked(interrupted(), f) != -1 || f != 2.0F) return 2
    if (scan_checked(interrupted(), d) != -1 || d != 3.0) return 3
    return 0
}
""")

    run(r"""
import std.io
fun main(): int {
    scan(val short: string, val exact: string, val over: string, val large: string, val next: string)
    if (short.size() != 127 || exact.size() != 128 || over.size() != 129) return 1
    if (short.slice(124, 127) != "猫" || exact.slice(125, 128) != "猫" || over.slice(126, 129) != "猫") return 2
    if (large.size() != 9000 || large.slice(8997, 9000) != "猫" || next != "end") return 3
    return 0
}
""", stdin=" ".join(["a" * n + "猫" for n in (124, 125, 126, 8997)] + ["end"]))

    run(r"""
import std.io
import std.io.buffer
import std.memory
fun main(): int {
    val input = memory_buffer(64)
    input.write("  alpha beta\r\n\r\nz\rx\r\nlast\r")
    var storage: byte[5] = {}
    val dst = span<byte>(storage)
    val long = input.scan_token(dst.subspan(0, 3))
    if (long.bytes != 3 || long.error != -5 || dst[2] != 'p') return 1
    val exact = input.read_line(dst.subspan(0, 4))
    if (exact.bytes != 4 || exact.error != 0 || dst[0] != 'b' || dst[3] != 'a') return 2
    val blank = input.read_line(dst.subspan(0, 0))
    if (blank.bytes != 0 || blank.error != 0) return 3
    if (input.read_line(dst).bytes != 3 || dst[1] != '\r' || dst[2] != 'x') return 4
    if (input.read_line(dst).bytes != 5 || dst[4] != '\r' || input.read_line(dst).error != -2) return 5
    val together = memory_buffer(16)
    together.write("  abc de")
    if (together.scan_token(together.bytes).bytes != 3 || together.bytes[2] != 'c') return 6
    if (together.scan_token(dst).bytes != 2 || dst[0] != 'd') return 7
    return 0
}
""")

    run(r"""
import std.memory
import std.text.decimal
fun feed(input: mut decimal_input, text: string_view) {
    for (var i: usize = 0; i < text.size(); i += 1) input.append(text[i] as int)
}
fun main(): int {
    var n = decimal_input()
    feed(n, "123.125")
    for (var i = 0; i < 18; i += 1) n.append(48)
    if (n.to_float()!! != 123.125F || n.to_double()!! != 123.125) return 1
    feed(n, "e+2")
    if (n.to_double()!! != 12312.5) return 2
    var tie = decimal_input()
    feed(tie, "1.000000059604644775390625")
    for (var i = 0; i < 800; i += 1) tie.append(48)
    if (bit_cast<uint32>(tie.to_float()!!) != 0x3f800000) return 3
    tie.append(49)
    if (bit_cast<uint32>(tie.to_float()!!) != 0x3f800001) return 4
    var whole = decimal_input()
    feed(whole, "10000000")
    if (whole.to_double()!! != 10000000.0) return 5
    feed(whole, "1.2500")
    if (whole.to_double()!! != 100000001.25) return 6
    var negative = decimal_input()
    feed(negative, "-0.00000000000000000")
    if (bit_cast<uint64>(negative.to_double()!!) != 0x8000000000000000 as uint64) return 7
    feed(negative, "e-")
    if (negative.valid() || negative.to_double() != null) return 8
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.format.integer
import std.memory

class failing_digits {
    mut var remaining = 24
    fun read_some(dst: span<byte>): io_result {
        if (remaining == 0 || dst.empty()) return io_result(0, -1)
        dst[0] = 57
        remaining -= 1
        return io_result(1, 0)
    }
}

fun main(): int {
    val input = memory_buffer(512)
    input.write("+2147483647:-2147483648:4294967295:18446744073709551615:-9223372036854775808 ")
    var first = 0
    var last = 0
    var u: uint32 = 0
    var wide: uint64 = 0
    var low: int64 = 0
    if (!input.try_scan(first, ':', last, ':', u, ':', wide, ':', low)) return 1
    if (first != int.max_value || last != int.min_value || u != uint32.max_value || wide != uint64.max_value || low != int64.min_value) return 2
    input.write("2147483648:9 -2147483649 4294967296 18446744073709551616 -9223372036854775809 ")
    if (input.scan_checked(first, ':') != -4 || first != int.max_value) return 3
    if (!input.try_scan(first) || first != 9) return 4
    if (input.scan_checked(last) != -4 || last != int.min_value) return 5
    if (input.scan_checked(u) != -4 || u != uint32.max_value) return 6
    if (input.scan_checked(wide) != -4 || wide != uint64.max_value) return 7
    if (input.scan_checked(low) != -4 || low != int64.min_value) return 8
    input.write("999999999999999999999x:1 z8:2 -4294967296 3 100:ff")
    if (input.scan_checked(first, ':') != -3 || first != 9 || !input.try_scan(first) || first != 1) return 9
    if (input.scan_checked(first, ':') != -3 || first != 1 || !input.try_scan(first) || first != 2) return 10
    if (input.scan_checked(u) != -3 || u != uint32.max_value || !input.try_scan(u) || u != 3) return 11
    var small: uint8 = 17
    if (input.scan_checked(hex(ref small), ':') != -4 || small != 17) return 12
    if (!input.try_scan(hex(ref small)) || small != 255 || input.cursor != input.size) return 13
    if (scan_checked(failing_digits(), first) != -1 || first != 2) return 14
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory

fun main(): int {
    val input = memory_buffer(128)
    var buf: byte[32] = {}
    val dest = span<byte>(buf)
    for (var n: usize = 1; n <= 24; n += 1) {
        input.clear()
        for (var i: usize = 0; i < n; i += 1) input.write("a")
        input.write(":猫\t")
        input.scan(val word: string, ':', val second: string)
        if (word.size() != n || second != "猫" || input.cursor != input.size) return 1
        input.clear()
        for (var i: usize = 0; i < n; i += 1) input.write("x")
        input.write("\r\nok\n")
        val line = input.read_line(dest.subspan(0, n - 1))
        if (line.error != -5 || line.bytes != n - 1 || input.cursor != n + 2) return 2
        if (input.read_line(dest).bytes != 2 || dest[1] != 'k') return 3
        input.clear()
        for (var i: usize = 0; i < n; i += 1) input.write("b")
        val invalid: byte[5] = {0, 1, 0xff, 9, 89}
        input.write(span<view byte>(invalid))
        var kept = "retained"
        if (input.scan_checked(kept) != -3 || kept != "retained" || input.cursor != n + 4) return 4
        if (!input.try_scan(kept) || kept != "Y" || input.scan_checked(kept) != -2) return 5
        input.rewind()
        val raw = input.scan_token(dest)
        if (raw.error != 0 || raw.bytes != n + 3 || dest[n + 2] != 255 || input.cursor != n + 4) return 6
    }
    input.cursor = input.size + 1
    var untouched = "same"
    if (input.scan_checked(untouched) != -1 || untouched != "same" || input.cursor != input.size + 1) return 7
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory
import std.text
import std.text.encoding

fun main(): int {
    val input = memory_buffer(128)
    val bad: byte[1] = {0x80}
    val tail: byte[1] = {0xc2}
    for (var n: usize = 0; n < 36; n += 1) {
        input.clear()
        val first = "a".repeat(n + 1)
        val next = "b".repeat(n)
        // A wide read for the first field can also see the malformed
        // second field. Only the second read should report that error.
        input.write(first)
        input.write(" ")
        input.write(next)
        input.write(span<view byte>(bad))
        input.write(" rest")
        input.scan(val text: string)
        if (text != first || input.cursor != first.size() + 1) return 1
        var saved = "before"
        if (input.scan_checked(saved) != -3 || saved != "before") return 2
        if (!input.try_scan(saved) || saved != "rest") return 3
        input.clear()
        input.write(first)
        input.write(span<view byte>(tail))
        if (input.scan_checked(saved) != -3 || saved != "rest") return 4
        if (input.cursor != input.size || decode_utf8(encode_utf8(first)) != first) return 5
    }
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory

fun main(): int {
    val input = memory_buffer(160)
    val broken: byte[9] = {0xe1, 0x80, 0x80, 0xed, 0xa0, 0x80, 65, 66, 32}
    val short: byte[9] = {0xe0, 0x9f, 0x80, 0xe2, 0x81, 0x80, 65, 66, 32}
    for (var n: usize = 0; n < 50; n += 1) {
        input.clear()
        for (var i: usize = 0; i < n; i += 1) input.write("x")
        input.write("山河湖海😀 ")
        input.write(span<view byte>(broken))
        input.write(span<view byte>(short))
        input.write("山海:尾")
        input.scan(val word: string)
        if (word.size() != n + 16) return 1
        var kept = "intact"
        if (input.try_scan(kept) || kept != "intact") return 2
        try {
            input.scan(kept)
            return 3
        } catch (scan_error.invalid_input) {}
        if (kept != "intact") return 4
        input.scan(val left: string, ':', val right: string)
        if (left != "山海" || right != "尾" || input.cursor != input.size) return 5
    }
    val sample: string_view = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz+.:!0123456789abcdefghijklmnopqrst"
    for (var n: usize = 1; n <= sample.size(); n += 1) {
        input.clear()
        input.write("   ")
        input.write(sample.as_bytes().subspan(0, n))
        input.write(" next")
        val first = input.scan_token(input.bytes)
        if (first.error != 0 || first.bytes != n || input.cursor != n + 4) return 6
        for (var i: usize = 0; i < n; i += 1) {
            if (i >= sample.size() || input.bytes[i] != sample[i]) return 7
        }
        input.scan(val last: string)
        if (last != "next") return 8
        input.clear()
        input.write("ab")
        input.write(sample.as_bytes().subspan(0, n))
        input.write("\r\nrest")
        input.cursor = 2
        val part = input.read_line(input.bytes.subspan(0, n - 1))
        if (part.error != -5 || part.bytes != n - 1 || input.cursor != n + 4) return 9
        for (var i: usize = 0; i < part.bytes; i += 1) {
            if (i >= sample.size() || input.bytes[i] != sample[i]) return 10
        }
        input.scan(val rest: string)
        if (rest != "rest") return 11
    }
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory

fun main(): int {
    val input = memory_buffer(384)
    input.write("1.000000059604644775390625 1.000000059604644775390626 123456789012345678901e-20 -.0e+2 .125 1.e2 3e-4000 1e+ 9:7 1e999 31.25")
    input.scan(val even: float, val above: float, val long_value: double, val zero: float, val fraction: double, val positive: float, val tiny: double)
    if (bit_cast<uint32>(even) != 0x3f800000 || bit_cast<uint32>(above) != 0x3f800001) return 1
    if (long_value != 1.2345678901234567 || bit_cast<uint32>(zero) != 0x80000000 as uint32) return 2
    if (fraction != 0.125 || positive != 100.0F || tiny != 0.0) return 3
    var preserved = 123.0
    if (input.scan_checked(preserved) != -3 || preserved != 123.0) return 4
    input.scan(val left: double, ':', val right: double)
    if (left != 9.0 || right != 7.0) return 5
    if (input.scan_checked(preserved) != -4 || preserved != 123.0) return 6
    input.scan(val last: float)
    if (last != 31.25F || input.cursor != input.size) return 7
    return 0
}
""")

    run("""
import std.io
import std.memory
fun main(): int {
    scan(val a: float, val b: double, val c: double)
    if (bit_cast<uint32>(a) != 0x80000000 as uint32 || b != -0.125 || c != 1234567890123456.0) return 1
    scan(val rounded: float, val tiny: double)
    if (bit_cast<uint32>(rounded) != 0x3f800000 || bit_cast<uint64>(tiny) != 1) return 2
    var v = 91.0
    if (scan_checked(v) != -3 || v != 91.0) return 3
    if (scan_checked(v) != -4 || v != 91.0) return 4
    scan(val left: double, ':', val right: float)
    if (left != 12.5 || right != 15.0F || scan_checked(v) != -2) return 5
    return 0
}
""", stdin="-0 -1.25e-1 1234567890123456 1.000000059604644775390625 5e-324 1234567890123456x 9e400 12.5:15")

    run(r"""
import std.io
import std.io.buffer
import std.memory

fun main(): int {
    val input = memory_buffer(192)
    val invalid: byte[24] = {
        0xc2, 0x80, 0xc1, 0xbf, 0xc0, 0xa0, 0xc2, 0xbf,
        0xf0, 0x8f, 0xbf, 0xbf, 0xf4, 0x90, 0x80, 0x80,
        0xe0, 0x9f, 0x80, 0x61, 0xed, 0xa0, 0x80, 0x62
    }
    var saved = "kept"
    for (var i: usize = 0; i < invalid.length; i += 4) {
        input.clear()
        input.write("猫猫éé🔨")
        input.write(span<view byte>(invalid).subspan(i, 4))
        input.write(" ok")
        if (input.scan_checked(saved) != -3 || saved != "kept" || input.cursor != 19) return 1
        input.scan(val tail: string)
        if (tail != "ok" || input.cursor != input.size) return 2
    }
    val limits: byte[14] = {0xe0, 0xa0, 0x80, 0xed, 0x9f, 0xbf, 0xf0, 0x90, 0x80, 0x80, 0xf4, 0x8f, 0xbf, 0xbf}
    input.clear()
    input.write("éé日")
    input.write(span<view byte>(limits))
    input.write(":灯灯→猫猫")
    input.scan(val first: string, ':', val left: string, "→", val right: string)
    if (first.size() != 21 || left != "灯灯" || right != "猫猫" || input.cursor != input.size) return 3
    input.clear()
    input.write("replacement replacement replacement")
    if (first.size() != 21 || left != "灯灯" || right != "猫猫") return 4
    for (var i: usize = 0; i < limits.length; i += 1) {
        if (i + 7 >= first.size() || first[i + 7] != limits[i]) return 5
    }
    return 0
}
""")
