"""Local, iteration, closure and match bindings share one recursive pattern."""


def verify(run, reject):
    records = """
struct Point(val x: int, val y: int)
struct Box(val low: Point, val high: Point)
var calls = 0
fun make(): Box {
    calls += 1
    return Box(Point(1, 2), Point(3, 4))
}
"""
    run(records + """
fun main(): int {
    val [high: (right, top), low: [y: bottom]] = make()
    if (calls != 1 || right != 3 || top != 4 || bottom != 2) return 1
    val box = make()
    var ((a, _), [x, y: b]) = box
    a += 1
    if (box.low.x != 1 || a != 2 || x != 3 || b != 4) return 2
    val (x, _) = Point(x + 1, 9)
    val (x, _) = Point(x + 1, 8)
    if (x != 5 || calls != 2) return 3
    return 0
}
""")
    run(records + """
fun main(): int {
    val result = match (make()) {
        val [low: (x, y)] if x > y -> 1
        val ((a, _), [y]) if a == 1 -> a + y
        val [high] -> high.x
    }
    if (result != 5 || calls != 1) return 1
    match (make()) {
        val [low: [x], high: (_, y)] -> { if (x + y != 5) return 2 }
    }
    if (calls != 2) return 3
    return 0
}
""")
    run("""
import std.collections
struct Point(val x: int, val y: int)
fun main(): int {
    val points = vector<Point>()
    points.push_back(Point(1, 2))
    points.push_back(Point(3, 4))
    var n = 0
    for ((a, b) in points) {
        if (a == 1) continue
        n += a + b
    }
    for ([y: value] in points) n += value
    val sums = points.map { (a, b) -> a + b }
    val heights = points.map { [y] -> y }
    val selected = points.filter { (x, _) -> x > 2 }
    if (sums[0] != 3 || heights[1] != 4 || selected.size() != 1) return 1
    return n
}
""", status=13)
    run(records + """
fun apply<F: (Box) -> int>(box: Box, f: F): int = f(box)
fun main(): int {
    val offset = 5
    val f = { [low: (x, _)]: Box, n: int -> x + n + offset }
    val g = { (x, y): Point -> x - y }
    val a = apply(make()) { (_, [y]) -> y }
    val items = { (offset + 1), (offset + 2) }
    return f(make(), a) + g(Point(6, 3)) + items[0]
}
""", status=19)
    run("""
var drops = 0
class Item(val n: int) { ~Item() { drops += 1 } }
struct Pair(val first: Item, val second: Item)
fun read(): int {
    val (item, _) = Pair(Item(1), Item(2))
    if (drops != 1 || item.n != 1) return 1
    val pair = Pair(Item(3), Item(4))
    val [second] = pair
    if (drops != 1 || second != pair.second) return 2
    return 0
}
fun main(): int {
    val status = read()
    if (status != 0) return status
    if (drops != 4) return 3
    return 0
}
""")
    run("""
struct Pair<T>(val a: T, val b: T)
fun second<T>(pair: Pair<T>): T {
    val (_, value) = pair
    return value
}
fun main(): int {
    val (a, _) = Pair<int>(1, 2)
    val [b] = Pair<bool>(false, true)
    if (!b) return 1
    return a + second(Pair<int>(2, 3))
}
""", status=4)
    reject(records + "fun bad() { val (a, b, c) = make() }", "positional binding requires 2 fields")
    reject(records + "fun bad() { val (a, [x: a]) = make() }", "binding name may appear only once")
    reject(records + "fun bad() { val [low: x, low: y] = make() }", "field may appear only once")
    reject(records + "fun bad() { val [low: [missing]] = make() }", "missing")
    reject(records + "fun bad() { val [low: [x: (a, b)]] = make() }", "structure value")
    reject(records + "fun bad() { match (make()) { val { low } -> return } }", "square brackets")
    reject(records + "fun bad() { val (_, _) = make(); discard _ }", "_")
    reject("struct S(private val x: int)\nfun bad(s: S) { val (a) = s }", "private")
    reject("struct S(private val x: int)\nfun bad(s: S) { val [x] = s }", "private")
    run("""
import std.collections
fun main(): int {
    val items = map<int, int>()
    discard items.put(1, 3)
    discard items.put(2, 5)
    var n = 0
    for ((key, value) in items) n += key * value
    for ([second: value] in items) n += value
    return n
}
""", status=21)
