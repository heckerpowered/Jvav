def verify(run, reject):
    run("""
struct Number(val n: int) {
    operator *(a: Number, b: int): Number = Number(a.n * b)
    operator *(a: int, b: Number): Number = b * a
    operator ==(a: Number, b: Number): bool = default
}
operator +(a: Number, n: int): Number = Number(a.n + n)
fun main(): int {
    val a = Number(6)
    if (a * 7 != 7 * a) return 1
    if (a * 7 == a) return 2
    return (a + 36).n
}
""", status=42)
    run("""
import std.utility
struct Number(val n: int) {
    operator <=>(a: Number, b: Number): ordering {
        if (a.n < 0 || b.n < 0) return ordering.unordered
        if (a.n < b.n) return ordering.less
        if (b.n < a.n) return ordering.greater
        return ordering.equal
    }
}
fun main(): int {
    val a = Number(1)
    val b = Number(2)
    val c = Number(-1)
    if (a >= b || a > b || b < a || b <= a) return 1
    if (!(a <= b && a < b && b > a && b >= a && b <= b && a >= a)) return 2
    if (a >= c || a <= c || a > c || a < c) return 3
    if ((a <=> b) != ordering.less) return 4
    return 0
}
""")
    run("""
var visits = 0
struct Part(val n: int)
operator ==(a: Part, b: Part): bool { visits += 1; return a.n == b.n }
struct Point(val x: Part, val y: Part) {
    operator ==(a: Point, b: Point): bool = default
}
fun main(): int {
    if (Point(Part(1), Part(2)) == Point(Part(2), Part(2))) return 1
    if (visits != 1) return 2
    if (Point(Part(1), Part(2)) != Point(Part(1), Part(2))) return 3
    if (visits != 3) return 4
    return 0
}
""")
    run("""
struct Base(val x: int) {
    operator ==(a: Base, b: Base): bool = default
}
struct P(x: int, val y: int) : Base(x) {
    operator ==(a: P, b: P): bool = default
}
fun main(): int {
    if (P(1, 2) == P(2, 2) || P(1, 2) == P(1, 3)) return 1
    if (P(1, 2) != P(1, 2)) return 2
    return 0
}
""")
    run("""
struct Box<T>(val value: T) {
    operator +(a: Box<T>, b: Box<T>): Box<T> = Box<T>(a.value + b.value)
    operator ==(a: Box<T>, b: Box<T>): bool = default
}
fun main(): int {
    val a = Box<int>(7) + Box<int>(3)
    if (a != Box<int>(10)) return 1
    return a.value
}
""", status=10)
    run("""
struct Number(var n: int)
operator +<T>(a: Number, b: T): int where requires { b + 1: int } = a.n + b
operator +=(mut ref a: Number, b: int) { a.n += b * 2 }
operator ++(mut ref a: Number) { a.n += 5 }
fun main(): int {
    var x = Number(3)
    x += 2
    if (x.n != 7) return 1
    val updated = ++x
    if (updated.n != 12 || x.n != 12) return 2
    val previous = x++
    if (previous.n != 12 || x.n != 17) return 3
    return previous + 3
}
""", status=15)
    reject("struct Number(var n: int)\noperator ++(mut ref a: Number): int { a.n += 5; return a.n }", "must return void")
    reject("struct P { val x: int } operator fun +(a: P, b: P): int = 1")
    reject("struct A {} struct B(val item: A) { operator ==(a: B, b: B): bool = default }", "item")
    reject("struct A {} operator <=>(a: A, b: A): int = 1", "ordering")
    reject("struct A {} fun f(a: A, b: A): bool = a < b", "cannot be applied")
    reject("struct P(val n: int) { operator +(a: P, b: int): P = a } fun f() { var p = P(1); p++ }", "cannot be applied")
    run("""
struct Number<T>(val n: T)
operator *<T>(a: Number<T>, b: T): Number<T> = Number<T>(a.n * b)
operator *<T>(a: T, b: Number<T>): Number<T> = b * a
operator *<int>(a: Number<int>, b: int): Number<int> = Number<int>(a.n * b + 1)
fun main(): int {
    val a = Number<int>(6)
    if ((a * 7).n != 43) return 1
    return (7 * a).n
}
""", status=43)
    run("""
struct A(val n: int)
operator *<X>(a: A, b: X): int where requires { b + 1: int } = a.n + b
operator *<Y>(a: A, b: Y): int = 2
fun main(): int {
    if (A(1) * "abc" != 2) return 1
    return A(11) * 31
}
""", status=42)
    run("""
struct Scale<T, val Factor: int>(val value: T) {
    operator *(a: Scale<T, Factor>, b: T): T = a.value * b * Factor
    operator *(a: T, b: Scale<T, Factor>): T = b * a
}
fun main(): int {
    val s = Scale<int, 3>(2)
    return 7 * s
}
""", status=42)
    reject("""
struct A<T>(val n: T) {
    private operator +(a: A<T>, b: int): int = b
}
fun main(): int = A<int>(1) + 42
""", "private")
