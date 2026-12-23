"""Field order, defaults, constructor dispatch, and lexical access."""


def verify(run, reject):
    run("""
var log = 0
fun mark(n: int): int {
    log = log * 10 + n
    return n
}
struct Point {
    val x: int
    val y: int = mark(x + 1)
    fun total(): int = x + y + z
    val z: int = mark(y + 1)
}
class Pair { val x: int, val y: int }
fun main(): int {
    val p = Point(z: mark(3), x: mark(1))
    if (log != 312 || p.total() != 6) return 1
    log = 0
    val q = Point(4)
    if (q.total() != 15 || log != 56) return 2
    log = 0
    val r = Point(z: mark(1), y: mark(2), x: mark(3))
    if (r.x != 3 || r.z != 1 || log != 123) return 3
    log = 0
    val s = Pair(y: mark(2), x: mark(1))
    if (s.x != 1 || s.y != 2 || log != 21) return 4
    return 0
}
""")
    run(["""
import support
fun main(): int {
    val a = Meter(scale: 3, value: 7)
    val b = Meter()
    val c = Meter(true)
    return a.read() + b.read() + c.read()
}
""", """
namespace support
class Meter {
    private val amount: int
    protected val step: int = 2
    Meter(value: int = 4, scale: int = value + 1) { amount = value * scale }
    Meter(flag: bool) : this(flag ? 1 : 0, scale: 1)
    private fun raw(): int = amount
    public fun read(): int = raw()
}
"""], status=42)
    run("""
struct Pair<T> { val first: T, val second: T = first }
class Count {
    private val n: int = 5
    public fun get(): int = n
}
fun main(): int {
    val p = Pair<int>(first: 7)
    return p.first + p.second + Count().get()
}
""", status=19)
    run("""
class Key {
    val n: int
    private Key(n: int) { this.n = n }
    public static fun make(): Key = Key(8)
}
fun main(): int = Key.make().n
""", status=8)
    point = "struct Point { val x: int, val y: int = 4 }\n"
    reject(point + "fun bad() = Point(y: 1)", "missing argument")
    reject(point + "fun bad() = Point(1, x: 1)", "already has an argument")
    reject(point + "fun bad() = Point(z: 1)", "no parameter named")
    reject(point + "fun bad() = Point(x: 1, 2)", "positional")
    reject("class Bad { val n: int = true }", "expected int")
    reject("struct Bad { val n: int, Bad() { n = true } }", "expected int")
    secret = """class Secret {
    private var n: int = 7
    protected fun read(): int = n
    private static fun get(): int = 0
}
"""
    reject(secret + "fun leak(s: Secret) = s.n", "private")
    reject(secret + "fun change(s: Secret) { s.n = 8 }", "private")
    reject(secret + "fun leak(s: Secret) = s.read()", "protected")
    reject(secret + "fun leak() = Secret.get()", "private")
    reject(secret + "fun Secret.leak() = this.n", "private")
    reject(secret + "fun bad() = Secret(1)", "private")
    reject(secret + "fun bad() = Secret(n: 2)", "private")
    reject(["namespace lib\n" + secret, "import lib\nfun f(s: Secret) = s.n"], "private")
    reject("class Key { private Key() {} }\nfun bad() = Key()", "private")
    reject("struct Item { private val n: int }\nfun leak(): usize = offsetof(Item, n)", "private")
    run("""
struct Coordinates { val x: int, val y: int }
constexpr fun make(): Coordinates {
    var n = 0
    return Coordinates(y: (n += 1), x: (n += 1))
}
fun main(): int {
    constexpr val point = make()
    return point.x * 10 + point.y
}
""", status=21)
    run("""
struct Rectangle(val width: int, val height: int) {
    val area = width * height
    val perimeter: int
    init { perimeter = (width + height) * 2 }
    Rectangle(side: int) : this(width: side, height: side)
}
var calls = 0
fun record(n: int): int { calls = calls * 10 + n; return n }
class Item(val n: int = 1) {
    val a = record(n)
    init { record(2) }
    val b = record(3)
    init { record(4) }
    Item(start: bool) : this(1) { record(5) }
}
struct Defaults {
    val a = 2
    val b = a * 2
}
fun main(): int {
    val value = Rectangle(side: 3)
    if (value.area != 9 || value.perimeter != 12) return 1
    val value = Item(true)
    if (calls != 12345 || value.b != 3) return 2
    val value = Defaults(a: 4)
    if (value.b != 8) return 3
    return 0
}
""")
    reject("class Incomplete { val n: int; Incomplete() {} }", "requires an initializer")
    reject("class Twice(val n: int) { init { this.n = 2 } }", "already initialized")
    reject("class Early() { val x = y; val y = 4 }", "before initialization")
    reject("class Cycle { Cycle(n: int) : this(true); Cycle(b: bool) : this(1) }", "cyclic")
    reject("class Child(val n: int) { Child() {} }", "must delegate")
    run("""
struct Row {
    var cells: int[2] = {1, 2}
    val sum = cells[0] + cells[1]
}
class Table(val x: int = 10) { val cells: int[2] = {x, 32} }
struct Custom {
    val cells: int[2]
    Custom(x: int) { cells = {x, 32} }
}
fun main(): int {
    val row = Row(cells: {10, 32})
    val table = Table()
    val custom = Custom(10)
    if (Row().sum != 3 || row.sum != 42) return 1
    if (table.cells[0] + table.cells[1] != 42) return 2
    return custom.cells[0] + custom.cells[1]
}
""", status=42)
    reject("""
struct Row { var cells: int[2] = {1, 2, 3} }
""", "exactly")
    reject("""
fun copy(cells: int[2]) {}
""", "fixed arrays")
    reject("""
class R {var items:int[2];R(){items={1,2};items={2,3}}}
""", "already initialized")
    reject("""
class R(val cells:int[2])
fun main():int{var x:int[2]={1,2};val r=R(x);return 42}
""", "fixed arrays")
    reject("""
class R(val values:int*[2])
fun leak():R { var x=1;return R({&x,&x}) }
""", "outlive")
    run("""
class X<T>(val cells:T[2])
fun main():int {val box=X<int>(cells:{10,32});return box.cells[0]+box.cells[1]}
""", status=42)
