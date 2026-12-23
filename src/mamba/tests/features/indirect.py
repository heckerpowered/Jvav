"""Reference-returning dereference operators and separately stored values."""


def verify(run, reject):
    run("""
struct Data(var n: int) {
    fun size(): int = n
    fun inc() { n += 1 }
}
struct Box(var data: Data) {
    fun size(): int = data.n + 98
    operator *(ref value: Box): ref Data { return ref value.data }
    operator *(mut ref value: Box): mut ref Data { return ref value.data }
}
fun main(): int {
    var v = Box(Data(1))
    if (v.size() != 99 || (*v).size() != 1 || v.n != 1) return 1
    v.n = 3
    v.inc()
    val t = v
    if (t.n != 4) return 2
    return t.n
}
""", status=4)
    run("""
import std.memory
struct Data(var x: int) {
    fun get(): int = x
}
fun main(): int {
    var a = indirect<Data>(Data(2))
    var b = a
    a.x = 4
    if (a.x != 4 || b.x != 2) return 1
    b.x = 7
    if (a.x != 4) return 2
    val c = move a
    return c.get() + b.get()
}
""", status=11)
    run("""
import std.memory
var drops = 0
var copies = 0
struct Item(val n: int) {
    Item(view other: Item) { n = other.n + 1; copies += 1 }
    ~Item() { drops = drops * 10 + n }
}
fun count() {
    val x = indirect<Item>(Item(1))
    val y = x
}
fun main(): int {
    count()
    if (copies != 1) return 1
    return drops
}
""", status=21)
    run("""
import std.memory
struct Point(var x: int)
fun main(): int {
    var a = indirect<indirect<Point>>(indirect<Point>(Point(8)))
    if (a.x != 8 || (*a).x != 8) return 1
    a.x = 6
    return (**a).x
}
""", status=6)
    run("""
import std.memory
struct Node(val n: int, var next: indirect<Node>? = null)
fun main(): int {
    var c = Node(5)
    val b = Node(6, indirect<Node>(c))
    val a = Node(7, indirect<Node>(b))
    return a.n + a.next!!.n + a.next!!.next!!.n
}
""", status=18)
    run("""
import std.memory
struct Point(var n: int) {
    fun read(): int = n
}
fun main(): int {
    var maybe: indirect<Point>? = indirect<Point>(Point(8))
    maybe!!.n += 1
    val other = maybe!!
    maybe!!.n += 2
    return maybe!!.read() + other.n
}
""", status=20)
    run("""
import std.memory
fun main(): int {
    var a = indirect<int>(4)
    val b = a
    *a = 5
    return *a + *b
}
""", status=9)
    run("""
import std.memory
var log = 0
class Item(var x: int) {
    ~Item() { log += x }
}
fun run(): int {
    val item = Item(7)
    var p = indirect<Item>(item)
    val q = p
    p.x = 3
    return q.x + item.x
}
fun main(): int {
    val result = run()
    if (log != 3) return 1
    return result
}
""", status=6)

    unique = """
import std.memory
struct Handle(val id: int) {
    Handle(view other: Handle) = delete
}
"""
    run(unique + """
fun main(): int {
    val h = indirect<Handle>(Handle(8))
    val next = move h
    return next.id
}
""", status=8)
    reject(unique + """
fun main(): int {
    val h = indirect<Handle>(Handle(8))
    val copy = h
    return copy.id
}
""", "cannot be copied")
    run("""
import std.memory
enum Failure { stopped }
var drops = 0
struct Item(val n: int) {
    Item(view source: Item) {
        if (source.n == 8) throw Failure.stopped
        n = source.n
    }
    ~Item() { drops += n }
}
fun test() {
    val live = indirect<Item>(Item(8))
    val copy = live
}
fun main(): int {
    try { test() } catch (Failure.stopped) { return drops }
    return 0
}
""", status=8)
    reject("""
struct Loop {
    operator *(ref v: Loop): ref Loop { return ref v }
}
fun f(v: Loop): int = v.missing
""", "forms a cycle")
    reject("""
struct Data(val n: int)
struct Box(val data: Data) {
    operator *(v: Box): Data = v.data
}
fun f(v: Box): int = v.n
""", "has no member")
    reject("""
struct Data(val n: int) { fun get(): int = n }
struct Box(val data: Data) {
    fun get(t: int): int = t
    operator *(ref v: Box): ref Data { return ref v.data }
}
fun f(v: Box): int = v.get()
""")
    reject("""
import std.memory
struct Data(var n: int)
fun f(value: view indirect<Data>) { value.n = 2 }
""")
