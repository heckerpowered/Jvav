def verify(run, reject):
    run("""
var events = 0
class Leaf {
    val id: int
    ~Leaf() { events = events * 10 + this.id }
}
class Pair {
    val first: Leaf
    val second: Leaf
    ~Pair() { events = events * 10 + this.first.id + this.second.id }
}
fun exercise(): int {
    val pair = Pair(Leaf(1), Leaf(2))
    val alias = pair
    if (pair != alias) return 1
    return events
}
fun main(): int {
    if (exercise() != 0) return 1
    if (events != 321) return 2
    return 0
}
""")
    run("""
var events = 0
enum Failure { stopped }
class Child {
    ~Child() { events += 1 }
}
class Parent {
    val child: Child
    val value: int
    ~Parent() { events += 100 }
}
fun fail(): int { throw Failure.stopped }
fun main(): int {
    try {
        val live = Child()
        val incomplete = Parent(Child(), fail())
        return 1
    } catch (Failure.stopped) {
        if (events != 2) return 2
    }
    return 0
}
""")
    run("""
var count = 0
class Counted<T> {
    val item: T
    ~Counted() { count += 1 }
}
fun replace() {
    var owner = Counted<int>(1)
    val alias = owner
    var saved = owner
    owner = Counted<int>(2)
    if (count != 0 || alias.item != 1 || saved.item != 1) count = 100
}
fun main(): int {
    replace()
    Counted<bool>(true)
    return count
}
""", status=3)
    reject("class Bad { ~Bad(n: int) {} }", "destructor")
    reject("class Bad { static ~Bad() {} }", "destructor")
    reject("class Bad { ~Bad(): int = 1 }", "destructor")
    reject("enum E { bad } class Bad { ~Bad() { throw E.bad } }", "noexcept")
    reject("class Resource { ~Resource() {} } fun main() { Resource().deinit() }")
    reject("""
var released = false
class Resource { ~Resource() { released = true } }
pure fun use() { Resource() }
""", "pure function")

    # A nonescaping object can pass through borrowed calls and be finalized
    # during unwinding. A published object still needs its ordinary lifetime.
    run("""
var drops = 0
var total = 0
enum Failure { stop }
class Counter(mut var value: int) {
    fun add(count: int) {
        for (var i = 0; i < count; i += 1) this.value += i
    }
    fun account() {
        total += this.value
        drops += 1
    }
    ~Counter() { this.account() }
}
fun update(item: Counter, count: int) {
    item.add(count)
    if (count == 4) throw Failure.stop
}
fun exercise() {
    for (var i = 1; i <= 5; i += 1) {
        val item = Counter(i)
        val alias = item
        update(alias, i)
    }
}
val kept = Counter(70)
fun main(): int {
    try { exercise(); return 1 } catch (Failure.stop) {}
    if (drops != 4 || total != 20) return 2
    update(kept, 3)
    if (drops != 4 || kept.value != 73) return 3
    return 0
}
""")
    run("""
import std.runtime
var drops = 0
class Item(val id: int) { ~Item() { drops = drops * 10 + this.id } }
class Slot(mut var value: Item?) {
    fun clear(): int {
        this.value = null
        return drops
    }

    fun read(): int {
        if (!this.value.has_value) return -1
        val item = this.value ?: fastfail()
        return item.id
    }
}
fun check(item: Item, prior: int): int {
    if (prior != 0 || drops != 0) return -1
    return item.id
}
fun consume(slot: Slot): int {
    val saved = slot.value ?: fastfail()
    return check(saved, slot.clear())
}
fun replace(slot: Slot): int {
    val saved = slot.value ?: Item(7)
    slot.value = Item(5)
    return saved.id
}
fun main(): int {
    val slot = Slot(Item(3))
    if (slot.read() != 3 || consume(slot) != 3 || drops != 3) return 1
    if (slot.read() != -1 || replace(slot) != 7 || drops != 37) return 2
    if (replace(slot) != 5 || drops != 375 || slot.read() != 5) return 3
    if (slot.clear() != 3755 || slot.read() != -1) return 4
    return 0
}
""")
