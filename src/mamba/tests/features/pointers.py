"""Typed addresses, reference replacement and storage lifetime."""


def verify(run, reject):
    run("""
var drops = 0
class Item(var n: int) { ~Item() { drops += 1 } }
fun take(): int {
    var a = Item(18)
    var b = a
    val p: Item* = &a
    val q: Item* = &b
    if (p == q || *p != *q) return 1
    *p = Item(30)
    if (a.n != 30 || b.n != 18 || drops != 0) return 2
    q[0] = a
    if (a != b || drops != 1) return 3
    val keep = *p
    *p = Item(8)
    *q = Item(9)
    if (keep.n != 30 || drops != 1) return 4
    return 0
}
fun main(): int {
    val r = take()
    if (r != 0) return r
    if (drops != 4) return 5
    return 0
}
""")
    run("""
class Item(var n: int)
fun main(): int {
    var a = Item(18)
    var b = a
    if (&a == &b) return 1
    unsafe {
        val raw = __addressof(a)
        if (raw != __addressof(b)) return 2
        val slot = &a
        *slot = Item(99)
        if (raw == __addressof(a) || raw != __addressof(b)) return 3
    }
    return 0
}
""")
    run("""
class Item(var n: int)
class Holder(var item: Item)
fun main(): int {
    var a = Holder(Item(5))
    val p: Item* = &a.item
    val b = a
    a = Holder(Item(9))
    *p = Item(7)
    if (a.item.n != 9 || b.item.n != 7) return 1
    val q: Item* = &a.item
    (*q).n = 17
    if (a.item.n != 17) return 2
    return 0
}
""")
    run("""
import std.memory
var drops = 0
class Item(var n: int) { ~Item() { drops += 1 } }
fun check(): int {
    var items: Item[2] = {Item(1), Item(2)}
    val span_items = span<Item>(items)
    val ptr: Item* = &items[0]
    val q = ptr + 1
    if (q - ptr != 1 || (*q).n != 2) return 1
    ptr[0] = ptr[1]
    if (drops != 1 || items[0] != items[1]) return 2
    span_items[1] = Item(3)
    if (items[0].n != 2 || items[1].n != 3) return 3
    *q = *q
    return 0
}
fun main(): int {
    val result = check()
    if (result != 0) return result
    if (drops != 3) return 4
    return 0
}
""")
    run("""
import std.memory
import std.memory.allocator
var drops = 0
class Item(var n: int) { ~Item() { drops += 1 } }
fun check(): int {
    val pool = allocator<Item>()
    val raw = pool.allocate(2)
    unsafe {
        val data = span<Item>(raw, 2)
        pool.construct_at(raw, Item(4))
        pool.construct_at(&data[1], Item(6))
        if (raw[0].n + raw[1].n != 10) return 1
        raw[0] = raw[1]
        if (drops != 1) return 2
        pool.destroy_at(raw)
        pool.destroy_at(&data[1])
        pool.deallocate(raw, 2)
    }
    return 0
}
fun main(): int {
    val r = check()
    if (r != 0) return r
    if (drops != 2) return 3
    return 0
}
""")
    run("""
class Item(var n: int)
unsafe fun change<T>(p: T*, value: T) { unsafe { *p = value } }
fun main(): int {
    var a = Item(1)
    var p: Item* = &a
    val pp: Item** = &p
    **pp = Item(2)
    if (a.n != 2) return 1
    unsafe { change(p, Item(3)) }
    if (a.n != 3) return 2
    return 0
}
""")
    run("""
class Item(var n: int)
noalloc fun update(a: Item, b: Item): int {
    var value = a
    val p = &value
    *p = b
    return value.n
}
fun main(): int {
    if (update(Item(8), Item(9)) != 9) return 1
    return 0
}
""")
    run("""
class Item(var n: int)
class Holder(var item: Item)
noalloc fun get(input: Holder): int {
    var a = input
    val p = &a.item
    return (*p).n
}
fun main(): int {
    if (get(Holder(Item(42))) != 42) return 1
    return 0
}
""")
    run("""
class Item(var n: int)
fun get(view a: Item): int {
    val p = &a
    return (*p).n
}
fun main(): int {
    if (get(Item(42)) != 42) return 1
    return 0
}
""")
    run("""
fun main(): int {
    var a = "alpha"
    val p: string* = &a
    val s = *p
    *p = s + " beta"
    if (s != "alpha" || a != "alpha beta") return 1
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    var a: int[] = {1, 2, 3}
    val b: int[] = {4}
    var p: int[]* = &a
    val q: int[]** = &p
    **q = b
    if ((*p)[0] != 4) return 1
    val vec = vector<int[]>()
    vec.push_back(a)
    vec.push_back({5, 7})
    vec.reserve(9)
    val popped = vec.pop_back()
    if (popped.length < 2 || popped[1] != 7) return 2
    val first = vec[0]
    if (first.length < 1 || first[0] != 4) return 3
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    var x: int? = 3
    val p: int?* = &x
    *p = null
    if (x.has_value) return 1
    val vec = vector<int?>()
    vec.push_back(null)
    vec.push_back(7)
    if (!vec.pop_back().has_value || vec.pop_back().has_value) return 2
    return 0
}
""")
    run("""
fun main(): int {
    var data: int*[] = { null }
    val p: int*[]* = &data
    if ((*p)[0] != null) return 1
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    var data: bitint(128)[] = { 42 }
    val p: bitint(128)[]* = &data
    val values = vector<bitint(128)[]>()
    values.push_back(*p)
    val result = values.pop_back()
    if (result.length != 1 || result[0] != 42) return 1
    return 0
}
""")
    run("""
import std.collections
enum Choice { first, second }
fun main(): int {
    val flags = vector<bool>()
    flags.push_back(true)
    if (!flags.pop_back()) return 1
    val choices = vector<Choice>()
    choices.push_back(Choice.second)
    if (choices.pop_back() != Choice.second) return 2
    return 0
}
""")

    item = "class Item(var n: int)\n"
    reject(item + "fun bad() { val a = Item(1); val p = &a; *p = Item(2) }", "read-only")
    reject(item + "fun bad(view a: Item) { val p = &a; (*p).n = 3 }", "read-only")
    reject(item + "fun bad(view a: Item) { val p = &a; p[0].n = 3 }", "read-only")
    reject(item + "fun bad(view a: Item): Item { val p = &a; return *p }", "view cannot escape")
    reject(item + "fun bad(): Item* { var a = Item(1); return &a }", "outlive")
    reject(item + """
class Holder(var item: Item)
fun bad(): Item* { val a = Holder(Item(1)); return &a.item }
""", "outlive")
    reject("fun bad(): int[]* { var a: int[] = {1}; return &a }", "outlive")
    reject("""
import std.memory.allocator
class Item(var n: int)
fun bad() {
    val pool = allocator<Item>()
    val p = pool.allocate(2)
    p[0] = Item(1)
}
""", "initialized")
    reject("fun take(p: int*): int = move p[0]", "owning local")
    reject("fun take(p: view int*): int = unsafe move p[0]", "owning local")

    run(r"""
var drops = 0
var order_ok = true
class borrowed_item(var value: int) {
    ~borrowed_item() {
        if (this.value >= 0) {
            if (this.value != 256 - drops) order_ok = false
            drops += 1
        }
    }
}
enum borrow_failure { stop }

fun keep_fields(fail: bool): int {
    var current = borrowed_item(0)
    val first = &current.value
    for (var i = 0; i <= 256; i += 1) {
        val p = &current.value
        val again = &current.value
        if (p != again || *p != i) return 1
        current = borrowed_item(i == 256 ? -1 : i + 1)
        if (*first != 0 || *p != i || drops != 0) return 2
    }
    if (fail) throw borrow_failure.stop
    return 0
}

fun main(): int {
    if (keep_fields(false) != 0 || !order_ok || drops != 257) return 3
    drops = 0
    try { discard keep_fields(true); return 4 } catch (borrow_failure.stop) {}
    if (!order_ok || drops != 257) return 5
    return 0
}
""")
