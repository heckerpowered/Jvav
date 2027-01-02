"""A second container must not use an unretained reference after its source expires."""


def verify(run, reject):
    run("""
import std.collections
var drops = 0
class Item(val n: int) {
    ~Item() { drops += n }
}
class Bucket<T>(var item: T) {
    fun pick(): T = item
}
fun custom(source: Bucket<Item>): int {
    val dst = vector<Item>()
    dst.push_back(source.pick())
    dst.push_back(source.pick())
    return dst[0].n + dst[1].n
}
fun chained(source: vector<Item>): int {
    val first = vector<Item>()
    first.push_back(source[1])
    val second = vector<Item>()
    second.push_back(first[0])
    return second[0].n
}
fun fromList(source: list<Item>): int {
    val dst = vector<Item>()
    dst.push_back(source[0])
    dst.push_back(source[0])
    return dst[0].n
}
fun immutable(source: vector<Item>): int {
    val dst: Item[] = {source[0], source[0]}
    return dst[1].n
}
fun fixed(source: vector<Item>): int {
    var dst: Item[2] = {source[0], source[1]}
    dst[1] = source[0]
    return dst[1].n
}
fun filtered(source: vector<Item>, n: int): int {
    val dst = vector<Item>()
    for (var i = 0; i < n; i += 1) {
        if ((i & 1) == 0) dst.push_back(source[(i & 1) as usize])
    }
    return dst[0].n
}
fun escaped(source: vector<Item>): vector<Item> {
    val dst = vector<Item>()
    dst.push_back(source[0])
    return dst
}
fun invalidate(source: vector<Item>, alias: mut vector<Item>): int {
    val dst = vector<Item>()
    dst.push_back(source[1])
    alias.clear()
    if (drops != 0) return 100
    return dst[0].n
}
enum Fail { stop }
fun fail(source: vector<Item>) {
    val dst = vector<Item>()
    dst.push_back(source[0])
    throw Fail.stop
}
fun check(): int {
    var a = vector<Item>()
    a.push_back(Item(7))
    a.push_back(Item(11))
    if (chained(a) != 11) return 6
    if (fixed(a) != 7 || immutable(a) != 7 || filtered(a, 257) != 7 || drops != 0) return 1
    try { fail(a) } catch (Fail.stop) { if (drops != 0) return 2 }
    val b = escaped(a)
    if (invalidate(a, a) != 11 || drops != 11 || b[0].n != 7) return 3
    val box = Bucket<Item>(Item(13))
    val lst = list<Item>()
    lst.push_back(Item(17))
    if (custom(box) != 26 || fromList(lst) != 17 || drops != 11) return 4
    return 0
}
fun main(): int {
    val result = check()
    if (result != 0) return result
    if (drops != 48) return 5
    return 0
}
""")
