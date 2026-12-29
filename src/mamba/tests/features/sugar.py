"""Safe access, named intrinsics, iteration and closure forwarding."""


def verify(run, reject):
    run("""
import std.memory
struct Node { var value: int }
var n = 0
var obj = Node(12)
var data: int[4] = {0, 3, 4, 5}
fun side(): int { n += 1; return 1 }
var order = 0
fun mark(i: int): usize {
    order = order * 10 + i
    return i as usize
}
fun plus(x: int): int = x + 1
using F = (int) -> int
fun invoke(f: F): int = f?.(side()) ?: 0
fun checked_call(f: F): int = f!!(side())
fun pick(f: F): F = f ?: plus
fun checked(p: Node*): int {
    unsafe {
        val value = p ?: return -1
        return value.value
    }
}
fun expanded(p: Node*): int {
    if (p == null) return -1
    unsafe { return p.value }
}
fun load(p: Node*): int {
    unsafe { return p?.value ?: -2 }
}
fun force(p: Node*): int {
    unsafe { return p!!.value }
}
fun at(p: int*): int {
    unsafe { return p?[side()] ?: 5 }
}
fun select(a: int?, b: int?): int? = a ?: b
fun main(): int {
    if (select(null, null).has_value || select(null, 42)!! != 42 || select(9, 1)!! != 9) return 1
    if (invoke(null) != 0 || n != 0 || invoke(plus) != 2 || n != 1) return 2
    if (pick(null)(5) != 6) return 3
    if (checked(null) != expanded(null) || checked(&obj) != expanded(&obj) || load(null) != -2 || load(&obj) != 12) return 4
    if (force(&obj) != 12 || (try? force(null)).has_value) return 5
    if (at(null) != 5 || n != 1 || at(&data[0]) != 3 || n != 2) return 6
    val part = span<int>(data).subspan(count: 2, offset: 1)
    if (part[1] != 4 || "hello".slice(end: 4, first: 1) != "ell") return 7
    if ("hello".slice(end: mark(4), first: mark(1)) != "ell" || order != 41) return 8
    if (!"hello".is_boundary(index: 3)) return 9
    val tail = span<int>(data).subspan(count: mark(2), offset: mark(1))
    if (order != 4121 || tail[0] != 3 || tail.length != 2) return 10
    val p: Node* = null
    val some: Node*? = p
    if ((some ?: &obj) != null) return 11
    if ((try? checked_call(null)).has_value || n != 2 || checked_call(plus) != 2 || n != 3) return 12
    return 0
}
""")

    run("""
class Counter { mut var value = 0 }
fun iterator(c: Counter): Counter = c
fun has_next(c: Counter): bool = c.value < 3
fun next(c: Counter): int { c.value += 1; return c.value }
fun main(): int {
    var sum = 0
    for (v in Counter()) sum += v
    return sum - 6
}
""")

    run("""
enum failure { bad }
class Handle { mut var number = 0 }
fun invoke(action: () -> void) { action() }
fun configure(item: Handle, body: Handle.() -> void) { item.body() }
fun raise() { throw failure.bad }
fun main(): int {
    val h = Handle()
    try { invoke { throw failure.bad }; return 1 } catch (failure.bad) {}
    try { invoke { h.number += 3; raise() }; return 2 } catch (failure.bad) {}
    if (h.number != 3) return 3
    try { configure(h) { this.number += 4; raise() }; return 4 } catch (failure.bad) {}
    if (h.number != 7) return 5
    return 0
}
""")

    run("""
enum failure { bad }
var released = 0
class Item(val name: string) { ~Item() { released += 1 } }
fun factory(name: string): () -> int {
    val item = Item(name)
    return { ->
        if (name == "bad") throw failure.bad
        return item.name.size() as int
    }
}
fun forward(op: () -> int): int = op()
fun test(): int {
    val first = factory("abc")
    val second = factory("bad")
    if (released != 0 || forward(first) != 3) return 1
    try { discard forward(second); return 2 } catch (failure.bad) {}
    if (released != 0 || first() != 3) return 3
    return 0
}
fun main(): int {
    val code = test()
    if (code != 0) return code
    if (released != 2) return 4
    return 0
}
""")

    run("""
class Counter { mut var n = 0 }
enum failure { stop }
fun forward(x: Counter, body: Counter.() -> void) { x.body() }
fun next(x: Counter, body: Counter.() -> void) { forward(x, body); forward(x, body) }
fun main(): int {
    val obj = Counter()
    val other = Counter()
    try { next(obj) { this.n += 1; other.n += 1; if (this.n == 2) throw failure.stop }; return 1 } catch (failure.stop) {}
    return obj.n + other.n - 4
}
""")

    run("""
var count = 0
class Item(val value: int) { ~Item() { count += 1 } }
struct Payload(val owner: Item)
fun either(x: Payload?, y: Payload?): Payload? = x ?: y
fun select(x: Payload?): Payload? = x ?: null
fun test(): int {
    val x = Payload(Item(42))
    val y = Payload(Item(13))
    val a = either(x, y)
    val b = either(null, y)
    if (a!!.owner.value != 42 || b!!.owner.value != 13 || count != 0) return 1
    if (select(null).has_value || select(x)!!.owner.value != 42) return 2
    return 0
}
fun main(): int {
    val status = test()
    if (status != 0) return status
    if (count != 2) return 3
    return 0
}
""")

    run("""
struct Item { var v: int }
var item = Item(8)
var n = 0
fun side(): int { n += 1; return 42 }
fun assign(p: Item*) { unsafe { p?.v = side() } }
fun get(p: Item*): int { unsafe { return p?.v ?: -1 } }
fun call(f: () -> int): int = f?.() ?: 0
fun main(): int {
    assign(null)
    if (n != 0 || get(null) != -1) return 1
    assign(&item)
    if (n != 1 || item.v != 42) return 2
    val saved = get(&item)
    if (call { saved } != 42) return 3
    return 0
}
""")

    run("""
import std.concurrency.async
class Counter { mut var value = 0 }
var starts = 0
fun async_iterator(c: Counter): Counter { starts += 1; return c }
async fun has_next_async(c: Counter): awaitable<bool> { await yield_now(); return c.value < 3 }
fun next(c: Counter): int { c.value += 1; return c.value }
async fun main(): awaitable<int> {
    var sum = 0
    for await (v in Counter()) sum += v
    if (starts != 1 || sum != 6) return 1
    return 0
}
""")

    reject('fun access(p: int*): int = p?[1] ?: 0', "within bounds")
    reject('fun bad() { discard "abc".slice(first: 0, first: 1) }', "first")
    reject('fun bad() { discard "abc".slice(start: 1, end: 2) }', "start")
    reject('noexcept fun bad(p: int*): int* = p!!', "noexcept")

    run(r"""
var released = 0
class Sink {
    mut var total: usize = 0
    fun run(body: Sink.() -> void) { this.body() }
}
class Token(val count: usize) { ~Token() { released += 1 } }
fun exercise(sink: Sink): int {
    val title = "cargo"
    val wide = u"🚀"
    val rune = U"🚀"
    val token = Token(7)
    sink.run {}
    sink.run { total += title.size() + wide.size() + rune.size() }
    sink.run { total += token.count }
    sink.run { total += 1 }
    if (released != 0 || sink.total != 16) return 1
    return 0
}
fun main(): int {
    val sink = Sink()
    val code = exercise(sink)
    if (code != 0 || released != 1) return 2
    sink.run {}
    if (sink.total != 16) return 3
    return 0
}
""")
