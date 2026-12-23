"""Structural hashing, signed zero and generated hashes across module boundaries."""


def verify(run, reject):
    run("""
import std.utility
struct Point(val x: int, val y: int) {
    operator ==(left: Point, right: Point): bool = default
    fun hash_code(): usize = default
}
struct Pair<T>(private val left: T, private val right: T) {
    fun hash_code(): usize = default
}
fun code<T: Hashable>(value: view T): usize = value.hash_code()
fun main(): int {
    val a = Point(1, 5)
    val b = Point(1, 5)
    if (a != b || code(a) != code(b)) return 1
    if (code(a) == code(Point(1, 2))) return 2
    if (code(42) != 42 || code(true) != 1) return 3
    if (code(3.0f) != code(3.0) || code(0.0) != code(-0.0)) return 4
    if (code("xy") != "xy".hash_code()) return 5
    if (code(Pair<Point>(a, b)) != code(Pair<Point>(b, a))) return 6
    return 0
}
""")
    run("""
struct Base(val x: int) {
    virtual fun hash_code(): usize = 2
}
struct Child(n: int, private val z: int) : Base(n) {
    override fun hash_code(): usize = default
}
fun main(): int {
    val a = Child(2, 3)
    val b = Child(1, 3)
    if (a.hash_code() != b.hash_code()) return 1
    if (a.hash_code() == Child(1, 4).hash_code()) return 2
    return 0
}
""")
    run("""
struct Entry(val key: string, val value: int) {
    fun hash_code(): usize = default
}
fun main(): int {
    if (Entry("hello", 1).hash_code() != Entry("hello", 1).hash_code()) return 1
    if (Entry("hello", 1).hash_code() == Entry("world", 1).hash_code()) return 2
    return 0
}
""")
    reject("""
import std.utility
struct Key(val id: int)
fun accept<T: Hashable>(x: T): usize = x.hash_code()
fun main(): int = accept(Key(1)) as int
""", "Hashable")
    reject("""
struct Missing(val id: int)
struct Key(val part: Missing) { fun hash_code(): usize = default }
""", "hash_code")
    reject("class Key(val n: int) { fun hash_code(): usize = default }", "a default hash_code")
