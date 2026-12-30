"""Text indexing proofs, partially fixed extension receivers and their standard library callers."""


def verify(run, reject):
    run("""
import std.text
import std.text.encoding
import std.io.filesystem
import std.memory.buffer
fun main(): int {
    val driver = path("C:/driver.sys")
    if (driver.text.size() < 3 || driver.text[1] != ':') return 6
    if (split("ab,cd", ",").join("-") != "ab-cd") return 1
    if (hex_encoding.decode("4142").as_string() != "AB") return 2
    if (base64.decode("QQ==").as_string() != "A") return 3
    if (base64.decode("QUI=").as_string() != "AB") return 4
    if (base64.decode("QUJD").as_string() != "ABC") return 5
    return 0
}
""")
    run("""
class Path { val text: string }
fun invalid(driver: Path): bool = driver.text.size() < 3 || driver.text[1] != ':'
fun next(text: string_view, i: usize): int {
    if (i + 1 >= text.size()) return -1
    return text[i + 1] as int
}
fun trim(text: string_view): usize {
    var end = text.size()
    if (end != 0 && text[end - 1] == 61) end -= 1
    if (end != 0 && text[end - 1] == 61) end -= 1
    return end
}
fun main(): int {
    if (invalid(Path("C:/")) || !invalid(Path(""))) return 1
    if (next("ab", 0) != 98 || next("ab", 1) != -1) return 2
    if (trim("") != 0 || trim("=") != 0 || trim("a==") != 1 || trim("ab") != 2) return 3
    return 0
}
""")
    for access in ("b.text", "a.name"):
        reject(f"""
class Path {{ val text: string; val name: string }}
fun bad(a: Path, b: Path): bool = a.text.size() < 3 || {access}[1] != ':'
""", "cannot prove that the index")
    reject("""
class Path { mut var text: string }
fun bad(a: Path, other: string): bool {
    if (a.text.size() < 3) return false
    a.text = other
    return a.text[1] != ':'
}
""", "cannot prove that the index")
    for update, index in (("", "i + 2"), ("i += 1", "i + 1"), ("text = other", "i + 1")):
        reject(f"""
fun bad(input: string_view, other: string_view, start: usize): int {{
    var text = input
    var i = start
    if (i + 1 >= text.size()) return -1
    {update}
    return text[{index}] as int
}}
""", "cannot prove that the index")
    reject("""
fun bad(text: string_view, start: usize): int {
    var i = start
    if (i + 1 < text.size() && ++i != 0) return text[i + 1] as int
    return 0
}
""", "cannot prove that the index")
    reject("""
fun bad(text: string_view, other: string_view, flag: bool): int {
    var end = text.size()
    if (flag) end = other.size()
    if (end != 0) return text[end - 1] as int
    return 0
}
""", "cannot prove that the index")
    pair = """
struct Pair<X, Y> { val first: X; val second: Y }
fun Pair<string, T>.item<T>(): T = this.second
fun Pair<T, string>.key<T>(): T = this.first
"""
    run(pair + """
concept HasItem<P>(p: P) { p.item(): int }
constexpr { assert(HasItem<Pair<string, int>>); assert(!HasItem<Pair<int, int>>) }
fun main(): int = Pair<string, int>("a", 20).item() + Pair<int, string>(22, "b").key<int>()
""", status=42)
    run(pair + """
fun Pair<int, T>.item<T>(): T = this.first + this.second
fun main(): int = Pair<string, int>("a", 20).item() + Pair<int, int>(10, 12).item()
""", status=42)
    reject(pair + "fun bad(p: Pair<int, int>): int = p.item()", "for the receiver")
    reject(pair + "fun bad(p: Pair<string, int>): int = p.item<uint8>()", "receiver already determines")

    run(r"""
import std.text
import std.text.encoding
import std.collections
import std.memory
import std.io
constexpr {
    assert(find("abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzxyz", "zxy") == 77)
    assert(!"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz".contains("abZ"))
    assert("Hello, 世界".contains("世界"))
    assert(find(u"😃猫", u"猫") == 2 && find(U"😃猫", U"猫") == 1)
}
fun main(): int {
    val needle: string_view = "猫😺"
    for (var i: usize = 0; i < 160; i += 1) {
        val before = "a".repeat(i)
        val text = before + "猫😺" + "猫".repeat(65)
        if (text.index_of(needle) != i || !text.contains(needle) || text.find("猫😸") != text.size()) return 1
        if (!text.ends_with("猫") || !text.starts_with(before)) return 2
        if (find(text, "") != 0 || find(before, text) != before.size()) return 3
        if (text.replace("猫😺", "x") != before + "x" + "猫".repeat(65)) return 4
    }
    if ("aaaaa".replace("aa", "b") != "bba" || "aaa".replace("a", "") != "") return 5
    if ("猫".repeat(0) != "" || "".repeat(10) != "" || "a".replace("b", "x") != "a") return 6
    if (split("--a--猫----", "--").join(":") != ":a:猫::") return 7
    if (vector<string>().join(",") != "") return 8
    val bytes: byte[3] = { 97, 0, 98 }
    val word = decode_utf8(span<view byte>(bytes))
    if (word.repeat(13).find(word.slice(1, 3)) != 1 || word.replace(word.slice(1, 2), "😃") != "a😃b") return 9
    try { discard word.replace("", "x"); return 11 } catch (text_error.empty_separator) {}
    if (format(word, "x") != word + "x") return 12
    return 0
}
""")
    run("""
import std.text
import std.text.utf8

struct Message(var text: string)
var current = Message("")
var other = ""

fun replace_source(): usize {
    current.text = ""
    other = "b".repeat(512)
    current.text = other
    return 1
}

fun main(): int {
    for (var i = 0; i < 256; i += 1) {
        current.text = "é".repeat(256)
        if (current.text.size() != 512 || current.text.empty()) return 1
        // The receiver must remain alive even when index evaluation replaces it.
        if (current.text.is_boundary(replace_source())) return 2
        if (!current.text.is_boundary(1)) return 3
        current.text = "é".repeat(256)
        if (code_point_at(current.text, replace_source()) != null) return 4
        val it = code_points(current.text)
        current.text = ""
        var count = 0
        for (point in it) {
            if (point != 98) return 5
            count += 1
        }
        if (count != 512) return 6
    }
    return 0
}
""")

    run(r"""
import std.text

fun checksum(a: string, b: string, select: bool): int {
    val text = select ? a : b
    var sum = 0
    for (var i: usize = 0; i < text.size(); i += 1) sum += text[i] as int
    return sum
}

var source = ""
fun change(): usize {
    source = "z".repeat(2048)
    return 1
}

fun main(): int {
    for (var i = 0; i < 120; i += 1) {
        source = "ab".repeat(1024)
        val pick = (i & 1) == 0
        if (checksum(source, "xyz".repeat(512), pick) != (pick ? 199680 : 185856)) return 1
        if (source.slice(change(), 2) != "b" || !source.starts_with("z")) return 2
        if (checksum("", source, pick) != (pick ? 0 : 249856)) return 3
    }
    return 0
}
""")

    run(r"""
import std.text
import std.text.ascii
import std.text.encoding
import std.memory

constexpr {
    assert(equals_ignore_case("HeLLo", "hello"))
    assert(!equals_ignore_case("[", "{"))
    assert(!equals_ignore_case("Θ", "θ"))
    assert(find("aaabaaabaaabaaabaaabaaabaaabaaabaaab", "aab") == 1)
}

fun main(): int {
    for (var i: usize = 0; i < 258; i += 1) {
        val a = "a".repeat(i)
        val b = "A".repeat(i)
        if (!equals_ignore_case(a + "ß猫", b + "ß猫")) return 1
        if (equals_ignore_case(a + "@", b + "_")) return 2
        if (equals_ignore_case(a + "b", b)) return 3
        val repeated = "aabc".repeat(i)
        if (repeated.replace("a", "😺") != "😺😺bc".repeat(i)) return 4
        if (repeated.replace("a", "") != "bc".repeat(i)) return 5
        if (repeated.replace("b", "X") != "aaXc".repeat(i)) return 6
        if (repeated.replace("aa", "a") != "abc".repeat(i)) return 7
        if (a.replace("a", "") != "") return 8
    }
    val pad = "a".repeat(65534)
    val tail = "🐈?".repeat(191)
    if ((pad + tail).replace("🐈?", "!") != pad + "!".repeat(191)) return 9
    val bytes: byte[2] = {0, 65}
    val pair = decode_utf8(span<view byte>(bytes))
    if (pair.repeat(130).replace(pair.slice(0, 1), "~") != "~A".repeat(130)) return 10
    return 0
}
""")

    run(r"""
import std.text.ascii

fun expected_digit(c: int): int {
    if (c >= 48 && c <= 57) return c - 48
    if (c >= 65 && c <= 70) return c - 55
    if (c >= 97 && c <= 102) return c - 87
    return -1
}

fun main(): int {
    for (var i = 0; i < 256; i += 1) {
        val c = i as char8
        val d = expected_digit(i)
        if (hex_value(i) != d || c.hex_value() != d) return 1
        if (i.is_hex_digit() != (d >= 0) || c.is_hex_digit() != (d >= 0)) return 2
        if (c.is_ascii() != (i < 128)) return 3
        if (c.is_alpha() != ((i >= 65 && i <= 90) || (i >= 97 && i <= 122))) return 4
    }
    if (hex_value(int.min_value) != -1 || hex_value(int.max_value) != -1) return 5
    if (is_hex_digit(0x141) || is_hex_digit(-159) || is_alpha(0x161) || is_ascii(-1)) return 6
    return 0
}
""")

    run(r"""
import std.text
import std.collections

enum stopped { early }

fun check(count: usize, stop: int): int {
    val left = "猫a".repeat(count)
    val right = "b😺".repeat(count)
    var total = 0
    for (var i = 0; i < 64; i += 1) {
        val text = (i & 1) == 0 ? left : right
        if (text.starts_with("猫") && text.ends_with("a")) total += 1
        if (i == stop) throw stopped.early
        if (!text.ends_with("😺") || !text.starts_with("b")) continue
        total += 2
    }
    return total
}

fun keep(first: bool, values: mut vector<string>) {
    val left = "a".repeat(73)
    val right = "b".repeat(137)
    val text = first ? left : right
    if (text.starts_with("a") || text.ends_with("b")) values.push_back(text)
}

fun main(): int {
    if (check(0, -1) != 0 || check(1, -1) != 96 || check(1200, -1) != 96) return 1
    val values = vector<string>()
    for (var i = 0; i < 64; i += 1) {
        try { discard check(17, i); return 2 } catch (stopped.early) {}
        keep((i & 1) == 0, values)
    }
    for (var i: usize = 0; i < values.size(); i += 1) {
        val expected = (i & 1) == 0 ? "a".repeat(73) : "b".repeat(137)
        if (values[i] != expected) return 3
    }
    return 0
}
""")

    run(r"""
import std.text
import std.memory
import std.memory.buffer

private fun edges(text: string_view): bool = text.starts_with("é\0") && text.ends_with("猫")

constexpr {
    assert("😺abc猫".starts_with("😺abc"))
    assert("😺abc猫".ends_with("abc猫"))
    assert(!"😺abc猫".ends_with("abc"))
}

fun main(): int {
    for (var length: usize = 0; length < 33; length += 1) {
        val p = "a".repeat(length)
        val text = p + "😃" + p
        if (!text.starts_with(p) || !text.ends_with(p)) return 8
        if (!text.starts_with(p + "😃") || !text.ends_with("😃" + p)) return 9
        if (text.starts_with(p + "x") || text.ends_with("x" + p)) return 10
        if (p.starts_with(text) || p.ends_with(text)) return 11
    }
    if (!edges("é\0猫") || edges("") || edges("é\0犬")) return 1
    if (!u"a😃猫".ends_with(u"😃猫") || !U"a😃猫".starts_with(U"a😃")) return 2
    if (u"a😃猫".size() != 4 || U"a😃猫".size() != 3) return 3
    if (!"".starts_with("") || !"".ends_with("") || "".ends_with("x")) return 4
    for (var n: usize = 1; n < 1024; n *= 2) {
        val value = "é\0".repeat(n) + "猫"
        if (!edges(value) || value.size() != n * 3 + 3) return 5
        val data = byte[](value.size())
        val bytes = data.writable
        for (var i: usize = 0; i < bytes.length; i += 1) bytes[i] = (i & 255) as byte
        val saved = data.bytes
        val other = byte[](value.size())
        unsafe { copy_bytes(other.writable.data, saved.data, saved.length) }
        bytes[0] = 77
        if (saved[0] != 77 || other.bytes[0] != 0) return 6
        for (var i: usize = 1; i < other.bytes.length; i += 1) {
            if (other.bytes[i] != (i & 255) as byte) return 7
        }
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.text

fun main(): int {
    val empty = vector<string>()
    if (empty.join("🍐") != "") return 1
    for (var n: usize = 0; n <= 65; n += 1) {
        val left = "a".repeat(n)
        val right = "b".repeat(65 - n)
        val fields = vector<string>()
        fields.push_back(left)
        if (fields.join("🍐") != left) return 2
        fields.push_back("")
        fields.push_back(right)
        if (fields.join("") != left + right) return 3
        val binary = fields.join("\0")
        if (binary.size() != 67 || binary != left + "\0\0" + right) return 4
        if (fields.join("é猫") != left + "é猫é猫" + right) return 5
        val text = left + "猫" + right
        if (text.size() != 68 || !text.starts_with(left) || !text.ends_with(right)) return 6
        if (text.replace("猫", "xy") != left + "xy" + right) return 7
    }
    return 0
}
""")

    run(r"""
import std.text
import std.text.utf8
import std.text.encoding
import std.text.unicode
import std.memory
import std.memory.buffer

fun rejects(data: byte[], wide: bool, big: bool): bool {
    try {
        if (wide) discard decode_utf32(data, big)
        else discard decode_utf16(data, big)
    } catch (encoding_error.invalid_unicode) { return true }
    return false
}

fun main(): int {
    val values: uint32[9] = {0, 0x7f, 0x80, 0x7ff, 0x800, 0xd7ff, 0xe000, 0x10000, 0x10ffff}
    val widths: usize[9] = {1, 1, 2, 2, 3, 3, 3, 4, 4}
    val original = "\0\u007f\u0080\u07ff\u0800\ud7ff\ue000\U00010000\U0010ffff"
    val bytes = byte[](original.size())
    var pos: usize = 0
    for (var i: usize = 0; i < values.length; i += 1) {
        val cp = values[i]
        val width = widths[i]
        val part = bytes.writable.subspan(pos, width)
        for (var n: usize = 0; n < width; n += 1) {
            if (encode_scalar(part.subspan(0, n), cp) != 0) return 1
            for (var j: usize = 0; j < part.length; j += 1) if (part[j] != 0) return 2
        }
        if (encode_scalar(part, cp) != width) return 3
        pos += width
    }
    if (encode_scalar(bytes.writable, 0xd800) != 0 || encode_scalar(bytes.writable, 0x110000) != 0 || decode_utf8(bytes) != original) return 4
    for (var mode = 0; mode < 2; mode += 1) {
        val big = mode != 0
        val u16 = encode_utf16(original, big)
        val u32 = encode_utf32(original, big)
        if (u16.size() != 22 || u32.size() != 36) return 5
        if (decode_utf16(u16, big) != original || decode_utf32(u32, big) != original) return 6
        if (!rejects(hex_encoding.decode(big ? "d801" : "01d8"), false, big)) return 7
        if (!rejects(hex_encoding.decode(big ? "dc01" : "01dc"), false, big)) return 8
        if (!rejects(hex_encoding.decode(big ? "00110000" : "00001100"), true, big)) return 9
        if (!rejects(hex_encoding.decode(big ? "0000dfff" : "ffdf0000"), true, big)) return 10
    }
    val plain = "Z\u0000中文⛄"
    if (normalize(plain, normalization_form.nfkc) != plain) return 11
    if (normalize("z\u0315\u0327") != "z\u0327\u0315") return 12
    if (normalize("\u00c5\u0301") != "\u01fa") return 13
    if (normalize("Å", normalization_form.nfkd) != "A\u030a") return 14
    if (normalize("𝑪", normalization_form.nfkc) != "C") return 15
    for (var n: usize = 0; n <= 400; n += 1) {
        val text = "a".repeat(n) + "🌍汉ß"
        if (code_point_count(text) != n + 3) return 16
        if (code_point_at(text, n)!! != 0x1f30d || code_point_at(text, n + 2) != null) return 17
        if (decode_utf16(encode_utf16(text)) != text || decode_utf32(encode_utf32(text, true), true) != text) return 18
    }
    return 0
}
""")

    run(r"""
import std.text
import std.collections

fun main(): int {
    for (var n: usize = 0; n < 257; n += 1) {
        val left = "x".repeat(n) + "🦊"
        val right = "猫".repeat(n)
        val line = "," + left + ",,," + right + ","
        val parts = line.split(",")
        if (parts.size() != 6 || parts[0] != "" || parts[1] != left) return 1
        if (parts[2] != "" || parts[3] != "" || parts[4] != right || parts[5] != "") return 2
        val binary = (left + "\0" + "\x01-\0\0" + right).split("\0")
        if (binary.size() != 4 || binary[0] != left || binary[1] != "\x01-" || !binary[2].empty() || binary[3] != right) return 7
        val whole = left.split(",")
        if (whole.size() != 1 || whole[0] != left) return 3
        val empty = ",".repeat(n).split(",")
        if (empty.size() != n + 1) return 4
        for (field in empty) if (!field.empty()) return 5
        val mixed = (left + "🇯🇵" + right).split("🇯🇵")
        if (mixed.size() != 2 || mixed[0] != left || mixed[1] != right) return 6
    }
    return 0
}
""")

    run(r"""
enum failure { expected }
fun repeat(word: string, fail: bool): string {
    if (fail) throw failure.expected
    return word + word
}
fun replace(word: mut string, fail: bool) { word = repeat(word, fail) }
fun main(): int {
    var word = repeat("文", false)
    val first = word
    try { replace(word, true); return 1 } catch (failure.expected) {}
    if (word != first || word != "文文") return 2
    replace(word, false)
    if (first != "文文" || word != "文文文文") return 3
    val result = (word = first + "字")
    word = word + first
    if (result != "文文字" || word != "文文字文文") return 4
    var wide = u"😀"
    var rune = U"😀"
    val saved = wide
    wide = u"文"
    rune = U"文字"
    if (saved.size() != 2 || wide.size() != 1 || rune.size() != 2) return 5
    return 0
}
""")

    run(r"""
import std.text
import std.text.ascii
import std.text.encoding
import std.memory

private fun check(s: string_view): bool {
    var start: usize = 0
    var end = s.size()
    while (start < s.size() && is_space(s[start])) start += 1
    while (end > start && is_space(s[end - 1])) end -= 1
    val expected = s.slice(start, end)
    val actual = trim_view(s)
    if (actual != expected || actual.size() != end - start) return false
    if (!actual.empty() && actual.as_bytes().data != expected.as_bytes().data) return false
    return true
}

fun main(): int {
    val pad = " \n\r\t\x0b\x0c"
    for (var n: usize = 0; n < 69; n += 1) {
        val prefix = pad.repeat(12)
        val head = string(prefix.slice(0, n))
        val tail = " ".repeat(68 - n)
        if (!check(head) || !check(tail) || !check(head + tail)) return 1
        if (!check(head + "é橘💫" + tail) || !check(head + " " + tail)) return 2
        if (!check(head + "A \tZ\0" + tail)) return 3
        if (trim_view(head + "x y" + tail) != "x y") return 4
    }
    var buf: byte[64] = {}
    for (var i: usize = 0; i < buf.length; i += 1) buf[i] = pad[i % pad.size()]
    for (var i: usize = 0; i < buf.length; i += 1) {
        for (var c = 0; c < 128; c += 1) {
            if (i >= buf.length) return 7
            buf[i] = c as byte
            val s = decode_utf8(span<view byte>(buf))
            if (!check(s)) return 5
            if (trim_view(s).size() != ((c == 32 || (c >= 9 && c <= 13)) ? 0 : 1) as usize) return 6
        }
        if (i >= buf.length) return 8
        buf[i] = 32
    }
    return 0
}
""")
