"""Primary parameters, stored properties and secondary constructors."""


def verify(run, reject):
    run("""
class X(val n: int)
class Y(val n: int)
class xxx(val x: X, val y: Y)
class Empty()
fun main(): int {
    val point = xxx(y: Y(22), x: X(20))
    if (Empty() == Empty()) return 1
    return point.x.n + point.y.n
}
""", status=42)
    run("""
var log = 0
fun mark(x: int): int { log = log * 10 + x; return x }
class Point(
    val x: int,
    var y: int = mark(x + 1),
    private val scale: int = 2,
) {
    val initial: int = mark(y + 1)
    fun value(): int = (x + y) * scale
    val last: int = mark(initial + 1)
    Point(flag: bool) : this(x: 1)
}
fun main(): int {
    val first = Point(true)
    if (log != 234 || first.initial != 3 || first.last != 4) return 1
    first.y = 3
    if (first.value() != 8) return 2
    log = 0
    val second = Point(scale: mark(3), y: mark(2), x: mark(1))
    if (log != 32134) return 3
    return second.value()
}
""", status=9)
    run(["""
namespace model
class Box<T>(val value: T)
struct Pair<T>(val first: T, val second: T = first)
""", """
import model
fun main(): int {
    val pair = Pair<int>(first: 8)
    return Box<int>(value: pair.second).value
}
"""], status=8)
    run("""
interface Reading { fun read(): int }
var count = 0
class Sample(input: int = 7) : Reading {
    private val doubled: int = input * 2
    override fun read(): int = doubled
    ~Sample() { count += 1 }
}
fun sample(r: Reading): int = r.read()
fun main(): int {
    val result = sample(Sample())
    if (count != 1) return 1
    return result
}
""", status=14)
    run("""
class Counter(private var value: int = 1) {
    fun increment() { value += 1 }
    fun read(): int = value
}
fun main(): int {
    val c = Counter(value: 4)
    c.increment()
    return c.read()
}
""", status=5)
    run("""
var releases = 0
class Leaf(val n: int) { ~Leaf() { releases += n } }
class Box<T>(val x: T, val y: T = x) {
    val z: T = y
    fun last(): T = z
}
enum Fail { failed }
fun fail(): int { throw Fail.failed }
class Problem(val x: Leaf = Leaf(4)) {
    val y: Leaf = Leaf(8)
    val n: int = fail()
    ~Problem() { releases += 100 }
}
fun read(): int {
    val b = Box<Leaf>(Leaf(1))
    if (releases != 0 || b.x != b.y || b.y != b.last()) return 1
    val c = try? Problem()
    if (c.has_value || releases != 12) return 2
    return 0
}
fun main(): int {
    val e = read()
    if (e != 0) return e
    return releases
}
""", status=13)
    reject("class A(val x: int)\nfun bad(a: A) { a.x = 1 }")
    reject("class A(private val x: int)\nfun bad(a: A) = a.x", "private")
    reject("class A(input: int)\nfun bad(a: A) = a.input", "has no member")
    reject("class A(val x: int) { val y: int }", "requires an initializer")
    reject("class A(val x: int) { val y: int = x }\nfun bad() = A(x: 1, y: 2)", "no parameter named")
    reject("class A(val x: int, var x: int)")
    reject("class A(val x: int)\nfun bad() = A()")
    run("""
struct Pair<T>(val x: T, val y: T) {
    Pair(v: T) : this(y: v, x: v)
    Pair(value: T, unused: bool) : this(value.missing(), value)
    fun sum(): T = x + y
    fun sum(extra: T): T = x + y + extra
}
fun main(): int {
    val one = Pair<int>(x: 1, y: 2)
    val two = Pair<int>(v: 4)
    if (one.sum() != 3 || two.sum(extra: 2) != 10) return 1
    return two.sum() + one.sum(31)
}
""", status=42)
    run("""
class Range<T>(val lo: T, val hi: T) {
    Range(v: T) : this(v, v)
    Range(low: T, high: T, flipped: bool) : this(flipped ? high : low, flipped ? low : high)
}
fun main(): int {
    val a = Range<int>(v: 2)
    val b = Range<int>(flipped: true, low: 9, high: 10)
    if (a.lo != a.hi || b.hi != 9) return 1
    return a.lo + b.lo
}
""", status=12)
    run("""
struct Indexed<T, val N: int>(val item: T, val rank: int = N) {
    fun get(): int = rank
}
fun main(): int = Indexed<int, 42>(item: 4).get()
""", status=42)
    reject("""
class C<T> {
    C(x: T) : this(true)
    C(b: bool) : this(1)
}
fun main(): int { val bad = C<int>(0); return 0 }
""", "cyclic")
    reject("""
struct Pair<T>(val a: T, val b: T) { Pair(x: T) : this(x, x) }
fun main(): int { val bad = Pair<int>(false); return 0 }
""", "no matching overload")
    run("""
fun parse(x: bool): bool = x
fun parse(x: int): int = x + 2
class A { val x = parse(40) }
fun main(): int = A().x
""", status=42)
    run("""
class Box<T>(val n: T)
struct A(val n: int) { val item = Box<int>(n) }
fun main(): int = A(42).item.n
""", status=42)
    run("""
class Item(val n: int)
struct A(i: Item?) { val x = i?.n ?: 42 }
fun main(): int = A(null).x
""", status=42)
    run("""
fun read(): int = 42
class C { val x = try? read() }
fun main(): int = C().x ?: 3
""", status=42)
    run("""
struct D(val x: float) { val t = x < 3 }
fun main(): int = D(2.0f).t ? 42 : 0
""", status=42)
    run("""
struct A(val x: int)
operator +(a: A, n: int): int = a.x + n
class B(a: A) { val y = a + 2 }
fun main(): int = B(A(40)).y
""", status=42)
    run("""
struct X(val x: int) { private val y = x + x; val z = y * 3 }
fun main():int = X(7).z
""", status=42)
    run("""
fun build(): A = A()
struct A { val n = B().v }
struct B { val v = identity(42) }
fun identity(n: int): int = n
fun main():int = build().n
""", status=42)
    run("""
fun id<T>(n: T): T = n
struct X<T>(val x: T) { val value = id(x) }
fun main():int = X<int>(42).value
""", status=42)
    run("""
var calls = 0
fun next(): int { calls += 1; return calls }
class X { val a = next(); val b = a + next() }
fun main():int { val x = X(); return x.a + x.b + calls }
""", status=6)
    reject("""
struct X(val x: int) { private val y = x + x; val z = y * 3 }
fun main():int = X(7).y
""", "private")
    run("""
var d = 0
var c = 0
struct R(val n: int) {
  R(view other: R) { n = other.n; c += 1 }
  ~R() { d += 1 }
}
class Box(val resource: R, val total: int = resource.n)
struct Pair { val resource: R; val total = resource.n }
fun read(resource: R, total: int = resource.n): int = total
fun check(): int {
    val one = Box(R(10))
    val two = Pair(R(12))
    val third = read(R(20))
    if (one.total + two.total + third != 42) return 1
    if (c != 0 || d != 1) return 2
    return 0
}
fun main(): int {
    val result = check()
    if (result != 0) return result
    if (d != 3 || c != 0) return 3
    return 0
}
""")
    run("""
var d = 0
var c = 0
struct R(val n: int) {
  R(view other: R) { n = other.n; c += 1 }
  ~R() { d += 1 }
}
fun choose(x: R, y: R = x): int = y.n
fun main(): int {
    if (choose(R(42)) != 42) return 1
    if (c != 1 || d != 2) return 2
    return 0
}
""")
    run("""
class X { val x = do { val n = 21; n * 2 } }
fun main(): int = X().x
""", status=42)
    run("""
class X(val flag:bool) { val x = if (flag) {val p = 40; p + 2} else {val p = 30; p + 10} }
fun main():int = X(true).x
""", status=42)
    run("""
class Box(val x: int) { val answer = do {val n: int = x; val n = n + 1; n * 2} }
fun main(): int = Box(20).answer
""", status=42)
    run("""
struct Box<T>(val x: T) {val n = do {val value = x; value + value}}
fun main(): int = Box<int>(21).n
""", status=42)
    run("""
struct Choice {
    val x: int
    val y: int
    Choice(b: bool) {
        val a = b ? (x = 1) : (x = 2)
        val c = if (b) { y = 30; 3 } else { y = 40; 4 }
    }
}
fun main(): int {
    val c = Choice(false)
    return c.x + c.y
}
""", status=42)
    for condition in ("b && ((x = 1) == 1)", "b || ((x = 1) == 1)", "do { if (b) x = 1; 42 }", "noexcept(x = 42)", "b ? (x = 42) : return"):
        reject("""
struct Conditional {
    val x: int
    Conditional(b: bool) { val result = """ + condition + """ }
}
""", "every normal exit")
    arguments = """
enum Fault { stop }
fun sum(first: int, second: int): int { return first + second }
fun maybe(b: bool): int { if (b) throw Fault.stop; return 0 }
struct Pair {
    val x: int
    Pair(b: bool) {
        %s
    }
}
fun main(): int { return Pair(true).x }
"""
    run(arguments % "val z = sum(x = 42, x)", status=42)
    reject(arguments % "val z = sum(x, x = 42)", "before initialization")
    run(arguments % "try { val z = sum(second: x = 42, first: maybe(b)) } catch (Fault.stop) { return }", status=42)
    reject(arguments % "try { val z = sum(maybe(b), x = 42) } catch (Fault.stop) { return }", "every normal exit")
    run(arguments % "val z = try? sum(x = 42, maybe(b))", status=42)
    reject(arguments % "val z = try? sum(maybe(b), x = 42)", "every normal exit")
    reject("""
struct X {
    val n: int
    X(x: int?) {
        while(true) {
            val a = x ?: break
            n = a
            break
        }
    }
}
""", "requires an initializer on every normal exit")
    run("""
struct X {
    val n: int
    X(x: int?) {
        while(true) {
            n = 42
            val a = x ?: break
            break
        }
    }
}
fun main(): int = X(null).n
""", status=42)
    reject("""
struct X {
    val n: int
    X(x: int?) {
        while(true) {
            val a = x ?: break
            n = a
            break
        }
        n = 42
    }
}
""", "already initialized")
    run("""
struct S(mut var n: int) { view fun inc() { n++ } }
fun test(view p: S) { p.inc() }
fun main(): int { val s=S(41); test(s); return s.n }
""", status=42)
    run("""
class C(private mut var n: int = 41) {
    view fun change(): int { n++; return n }
}
fun main(): int { val c = C(); return c.change() }
""", status=42)
    run("""
struct S { val a:int; val act: (int) -> int }
fun main(): int { val s = S(a: 1) { x -> x + 1 }; return s.act(41) }
""", status=42)
