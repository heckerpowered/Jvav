"""Text indexing proofs, partially fixed extension receivers and their standard library callers."""


def verify(run, reject):
    run("""
import std.text
import std.text.encoding
import std.io.filesystem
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
