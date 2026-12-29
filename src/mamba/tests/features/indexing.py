"""User-defined projections, updates, calls and evaluation order."""


def verify(run, reject):
    run("""
struct Matrix(var n: int) {
    operator [](row: int, col: int): int = n + row + col
    operator []=(row: int, col: int, value: int) { n = value - row - col }
    operator ()(amount: int): int = n * amount
}
fun main(): int {
    var a = Matrix(4)
    if (a[1, 2] != 7) return 1
    a[2, 3] = 8
    if (a.n != 3 || a(4) != 12) return 2
    return Matrix(6)(7)
}
""", status=42)
    run("""
var log = 0
class Bits(var n: bool) {
    operator [](i: int): bool { log = log * 10 + 3; return n }
    operator []=(i: int, value: bool) { log = log * 10 + 5; n = value }
}
var bits = Bits(false)
fun source(): Bits { log = log * 10 + 1; return bits }
fun next(): int { log = log * 10 + 2; return 0 }
fun flip(): bool { log = log * 10 + 4; return true }
fun main(): int {
    source()[next()] ^= flip()
    if (!bits.n || log != 41235) return 1
    log = 0
    source()[next()] = flip()
    if (log != 4125) return 2
    return 0
}
""")
    run("""
struct Point(var x: int)
struct Points(var item: Point) {
    operator [](index: int): mut ref Point { return ref this.item }
}
fun main(): int {
    var points = Points(Point(1))
    points[0].x = 42
    mut ref p = points[0]
    p.x += 1
    if (points.item.x != 43) return 1
    points[1] = Point(5)
    return points.item.x
}
""", status=5)
    run("""
struct Slot(var n: int)
operator [](ref s: Slot, i: int): int = s.n
operator []=(mut ref s: Slot, i: int, value: int) { s.n = value }
fun main(): int {
    var a = Slot(4)
    a[0] += 2
    val before = a[0]++
    val after = ++a[0]
    if (before != 6 || after != 8) return 1
    return a[0]
}
""", status=8)
    run("""
struct WriteOnly(var word: int) {
    operator []=(bit: int, value: bool) {
        if (value) word |= 1 << bit
        else word &= ~(1 << bit)
    }
}
fun main(): int {
    var a = WriteOnly(0)
    a[2] = true
    a[4] = true
    a[2] = false
    return a.word
}
""", status=16)
    run("""
struct A(var n: int) {
    operator [](i: int): mut ref int { return ref this.n }
    operator []=(i: int, value: int) { n = 2 * value }
}
fun main(): int {
    var a = A(1)
    a[0] = 3
    if (a.n != 6) return 1
    a[0] += 1
    return a.n
}
""", status=14)
    reject("struct P(var x: int) { operator [](i: int): int = x } fun f() { var p = P(1); p[0] = 3 }")
    reject("""
struct P(var x: int)
struct C(var p: P) {
    operator [](i: int): P = p
    operator []=(i: int, value: P) { p = value }
}
fun fail() { var c = C(P(1)); c[0].x = 9 }
""")
    run("""
struct A<T>(var n: T) {
    operator [](i: int): T = n
    operator [](i: bool): int = i ? 42 : 0
    operator []=(i: int, x: T) { n = x }
}
fun main(): int {
    var a = A<string>("abc")
    a[0] = "def"
    return a[a[1] == "def"]
}
""", status=42)

    run(r"""
import std.collections

fun exercise(a: vector<int>, seed: int, step: int, count: int): int64 {
    var total: int64 = 0
    for (var i = 0; i < count; i += 1) {
        val n = (seed + i * step) & 255
        total += a[n as usize] as int64
    }
    return total
}

fun main(): int {
    val a = vector<int>()
    if (exercise(a, 255, 1, a.size() as int) != 0) return 1
    for (var i = 0; i < 256; i += 1) {
        a.push_back(7 * i - 10)
        if (exercise(a, i, 256, 33) != ((7 * i - 10) * 33) as int64) return 2
    }
    // Every odd stride permutes all 256 positions before repeating.
    for (var step = 1; step < 32; step += 2) {
        if (exercise(a, -37, step, 512) != (7 * 255 - 20) * 256) return 3
    }
    for (var i = 0; i < 120; i += 1) discard a.pop_back()
    if (exercise(a, 7, 128, 400) != (7 * (7 + 135) - 20) * 200) return 4
    return 0
}
""")
