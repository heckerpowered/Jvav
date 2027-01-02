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

    # The extracted element outlives a replaced optional container, even on unwind.
    run("""
import std.collections
import std.runtime

enum Fault { interrupted }
var drops = 0
class Child(val id: int) { ~Child() { drops += this.id } }
class Box(mut var children: vector<Child>?) {
    inline fun child(index: usize): Child = (children ?: fastfail())[index]
}

fun exercise(fail: bool): int {
    val box = Box(vector<Child>())
    (box.children ?: fastfail()).push_back(Child(1))
    (box.children ?: fastfail()).push_back(Child(2))
    val selected = box.child(1)
    box.children = null
    if (drops != 1 || selected.id != 2) return 1
    if (fail) throw Fault.interrupted
    return 0
}
fun main(): int {
    if (exercise(false) != 0 || drops != 3) return 1
    drops = 0
    try { discard exercise(true); return 2 } catch (Fault.interrupted) {}
    if (drops != 3) return 3
    return 0
}
""")

    # A text view keeps the selected bytes when a later argument replaces
    # the owner or a mutable field. Temporary receivers live through the call.
    run("""
import std.text

class Caption(val label: string, mut var other: string) {
    fun same(expected: string_view): bool = equals_label(label, expected)
}

fun equals_label(left: string_view, right: string_view): bool = left == right
fun check(first: string_view, other: string_view, expected: string_view, state: int): bool {
    return first == expected && other == expected && state == 1
}

fun change(caption: Caption): int {
    caption.other = "b".repeat(79)
    return 1
}
class Window(mut var current: Caption)
fun swap(window: Window): int {
    window.current = Caption("d".repeat(79), "d".repeat(79))
    return 1
}

fun main(): int {
    val expected = "a".repeat(79)
    val fixed = Caption("a".repeat(79), "a".repeat(79))
    if (!fixed.same(expected) || !check(fixed.label, fixed.other, expected, change(fixed))) return 1
    if (fixed.other != "b".repeat(79)) return 2
    val window = Window(Caption("a".repeat(79), "a".repeat(79)))
    if (!check(window.current.label, window.current.other, expected, swap(window))) return 3
    if (!window.current.same("d".repeat(79))) return 4
    if (!equals_label(Caption("a".repeat(79), "").label, expected)) return 5
    return 0
}
""")

    # A nonescaping object can pass through calls that do not retain it and be finalized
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

    run("""
var sequence = 0
enum failure { stop }
class owned(val n: int) {
    ~owned() { sequence = sequence * 10 + this.n }
}
class packet {
    val first: owned
    val second: owned
    packet(step: int) {
        if (step == 0) throw failure.stop
        this.first = owned(1)
        if (step == 1) throw failure.stop
        this.second = owned(2)
        if (step == 2) throw failure.stop
    }
}
fun consume(step: int): int {
    val p = packet(step)
    val alias = p
    if (sequence != 0 || alias != p) return 0
    return p.first.n + alias.second.n
}
fun forwarded(step: int): packet = packet(step)
fun main(): int {
    for (var k = 0; k < 40; k += 1) {
        val step = k % 4
        sequence = 0
        try {
            if (consume(step) != 3 || step != 3) return 1
        } catch (failure.stop) {
            if (step == 3) return 2
        }
        if (sequence != (step < 2 ? step : 21)) return 3
    }
    sequence = 0
    if ((try? packet(1)) != null || sequence != 1) return 4
    sequence = 0
    val result = forwarded(3)
    if ((try? forwarded(2)) != null || sequence != 21) return 5
    return result.first.n - 1
}
""")

    run("""
var destroyed = 0
class item(val id: int) {
    ~item() { destroyed += this.id }
}
struct pair_of_items(val first: item, val second: item, val label: string)
enum fault { stop }
struct partial {
    val first: item
    val second: item
    partial(a: item, b: item, fail: bool) {
        this.first = a
        if (fail) throw fault.stop
        this.second = b
    }
}
fun accept(value: pair_of_items): int {
    if (destroyed != 0 || value.first.id != 1 || value.second.id != 2) return 1
    return value.label == "saved" ? 0 : 2
}
fun share(): int {
    val x = item(4)
    val two = pair_of_items(x, x, "shared")
    val copy = two
    if (destroyed != 3 || copy.first != x || copy.second != x) return 3
    return 0
}
fun main(): int {
    val status = accept(pair_of_items(item(1), item(2), "saved"))
    if (status != 0 || destroyed != 3) return 4
    if (share() != 0 || destroyed != 7) return 5
    try { discard partial(item(8), item(16), true); return 6 } catch (fault.stop) {}
    if (destroyed != 31) return 7
    return 0
}
""")

    run("""
import std.io
import std.collections

struct Label(val name: string, val suffix: string, val id: int)
var drops = 0
class Order(val id: int) { ~Order() { drops += this.id } }
struct Shipment(val order: Order, val text: string)
enum Fault { stopped }

fun label(n: int): Label {
    val text = format("item-", n)
    return Label(text, text, n)
}

fun shipment(n: int): Shipment {
    val text = label(n)
    return Shipment(Order(n), text.name)
}

fun consume(value: Shipment) {
    if (value.order.id == 4 && value.text == "item-4") throw Fault.stopped
}

fun keep(): int {
    val first = shipment(1)
    val copy = first
    val second = shipment(2)
    try { consume(shipment(4)); return 1 } catch (Fault.stopped) {}
    if (drops != 4 || first.text != "item-1" || second.text != "item-2" || copy.order.id != 1) return 2
    return 0
}

fun main(): int {
    val labels = vector<Label>()
    for (var i = 0; i < 129; i += 1) labels.push_back(label(i))
    for (var i: usize = 0; i < labels.size(); i += 1) {
        val v = labels[i]
        if (v.name != format("item-", i) || v.suffix != v.name || v.id != i as int) return 3
    }
    if (keep() != 0 || drops != 7) return 4
    return 0
}
""")

    run("""
import std.io.buffer
import std.memory

var drops = 0
class Window {
    val storage: byte_storage
    val bytes: span<byte>
    ~Window() { drops += 1 }
}
class Holder(mut var current: Window)
struct Slot(mut ref current: Window)
enum Fault { interrupted }

fun window(value: byte): Window {
    var data: byte* = null
    unsafe {
        val storage = jvav_io_storage(1, &data)
        *data = value
        return Window(storage, span<byte>(data, 1))
    }
}
fun replace(mut ref item: Window, fail: bool = false): int {
    val prior = drops
    item = window(43)
    if (drops != prior) return -1
    if (fail) throw Fault.interrupted
    return prior
}
fun check(data: span<byte>, prior: int): bool {
    if (drops != prior || data.length != 1) return false
    return data[0] == 42
}
fun check_owner(owner: Window, prior: int): bool {
    if (drops != prior) return false
    return owner.bytes[0] == 42
}
fun check_views(): bool {
    var item = window(42)
    if (!check(item.bytes, replace(ref item))) return false
    if (drops != 1 || item.bytes[0] != 43) return false
    val holder = Holder(window(42))
    if (!check(holder.current.bytes, replace(ref holder.current))) return false
    if (drops != 2 || holder.current.bytes[0] != 43) return false
    if (!check(window(42).bytes, drops)) return false
    return drops == 3
}
fun direct(): bool {
    var item = window(42)
    return check_owner(item, replace(ref item))
}
fun via_field(): bool {
    var item = window(42)
    var slot = Slot(ref item)
    return check(item.bytes, replace(ref slot.current))
}
fun interrupted(): bool {
    var item = window(42)
    val prior = drops
    try {
        discard check(item.bytes, replace(ref item, true))
        return false
    } catch (Fault.interrupted) {
        return drops == prior + 1 && item.bytes[0] == 43
    }
}
fun main(): int {
    if (!check_views() || drops != 5) return 1
    if (!direct() || drops != 7) return 2
    if (!via_field() || drops != 9) return 3
    if (!interrupted() || drops != 11) return 4
    return 0
}
""")
    run("""
import std.memory
import std.memory.buffer

enum Stop { requested }
var drops = 0
class Owner(val id: int) { ~Owner() { drops = drops * 10 + this.id } }
class Cursor(val owner: Owner, val data: byte[]) {
    mut var offset: usize = 0
    inline fun next(): int {
        val src = this.data.bytes
        val i = this.offset
        if (i >= src.length) return -1
        val value = src[i] as int
        this.offset = i + 1
        return value + this.owner.id
    }
}

fun sum_until(limit: int): int {
    var total = 0
    for (var i = 1; i <= limit; i += 1) {
        val reader = Cursor(Owner(i), byte[](4))
        val bytes = reader.data.writable
        for (var j: usize = 0; j < bytes.length; j += 1) bytes[j] = j as byte
        if (i == 2) continue
        for (var n = 0; n < 4; n += 1) {
            val v = reader.next()
            if (i == 4 && n == 1) throw Stop.requested
            if (i == 3 && n == 2) break
            total += v
        }
    }
    return total
}
fun main(): int {
    if (sum_until(3) != 17 || drops != 123) return 1
    drops = 0
    try { discard sum_until(4); return 2 } catch (Stop.requested) {}
    if (drops != 1234) return 3
    return 0
}
""")
