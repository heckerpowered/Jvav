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
