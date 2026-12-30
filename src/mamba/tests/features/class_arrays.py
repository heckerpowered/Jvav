"""Class identity, private array storage and last-owner cleanup."""


def verify(run, reject):
    run("""
class Item(var n: int)
fun check(index: int): int {
    val i = index & 2
    val a = Item(7)
    val b = Item(7)
    val one: Item[] = {a, b, a}
    val two: Item[] = {a, b, a}
    val three: Item[] = {b, a, b}
    if (one.length != 3 || one[i] != two[i] || one[i] == three[i]) return 1
    a.n = 31
    if (one[i].n != 31 || two[0].n != 31 || three[2].n != 7) return 2
    return 0
}
fun main(): int = check(2)
""")
    run("""
class Empty {}
fun check(index: int): int {
    val i = index & 2
    val a = Empty()
    val b = Empty()
    val items: Empty[] = {a, b, a}
    if (items[i] == b || items[1] != b || items[0] != a) return 1
    return 0
}
fun main(): int = check(2)
""")
    run("""
var log = 0
class Item(val n: int) { ~Item() { log = log * 10 + n } }
fun change(index: int): int {
    val i = index & 1
    var row: Item[3] = {Item(1), Item(2), Item(3)}
    row[i] = row[i]
    if (log != 0) return 1
    row[i] = row[0]
    if (log != 2 || row[i] != row[0]) return 2
    val alias = row[2]
    row[2] = row[i]
    if (alias.n != 3 || log != 2) return 3
    return 0
}
fun main(): int {
    val result = change(1)
    if (result != 0) return result
    if (log != 231) return 4
    return 0
}
""")
    run("""
var total = 0
class Item(val n: int) { ~Item() { total += n } }
enum Failure { stop }
fun stop() {
    val a = Item(4)
    val b = Item(9)
    var left: Item[2] = {a,b}
    val right: Item[2] = {b,a}
    left[0] = right[0]
    throw Failure.stop
}
fun main(): int {
    try { stop() } catch (Failure.stop) {
        if (total == 13) return 0
    }
    return 1
}
""")
    run("""
class Item(var n: int)
fun escape(i: int): Item {
    val a = Item(5)
    val items: Item[] = {a, Item(7), a}
    return items[i & 1]
}
fun main(): int {
    var items: Item[2] = {Item(4), Item(5)}
    val alias = items[0]
    val slot = &items[0]
    unsafe {
        val id = __addressof(alias)
        *slot = escape(1)
        if (id != __addressof(alias) || id == __addressof(items[0])) return 1
    }
    if (items[0].n != 7 || alias.n != 4) return 2
    return 0
}
""")
    run("""
class Item(val n: int)
fun check(n: int): int {
    var items: Item[2] = {Item(0), Item(1)}
    for (var i = 2; i < n; i += 1) items[i & 1] = Item(i)
    if (items[0] == items[1]) return 1
    return items[0].n + items[1].n
}
fun main(): int = check(12) - 21
""")
    run("""
var log = 0
class Item(val n: int) { ~Item() { log = log * 10 + n } }
fun select(seed: int): int {
    val items: Item[] = {Item(1), Item(2), Item(3), Item(4)}
    if (seed == 0) return items.length
    return items[seed & 3].n
}
fun main(): int {
    if (select(0) != 4 || log != 4321) return 1
    log = 0
    if (select(2) != 3 || log != 4321) return 2
    return 0
}
""")
    run("""
var drops = 0
class Item(val n: int) { ~Item() { drops += n } }
fun aliases(seed: int): int {
    val a = Item(1)
    val b = Item(2)
    val first: Item[] = {a, b, b, a}
    val second: Item[] = {b, a, a, b}
    var slots: Item[2] = {a, b}
    slots[1] = first[seed & 3]
    if (slots[1] != second[(seed + 2) & 3]) return 1
    return drops
}
fun main(): int {
    if (aliases(0) != 0 || drops != 3) return 1
    return 0
}
""")

    run("""
import std.text
import std.memory.buffer

enum Failure { stop }
struct Name(val text: string)
var log = 0
class Item(val n: int) { ~Item() { log = log * 10 + n } }
fun new_item(n: int): Item = Item(n)

fun check(n: int, stop: bool): int {
    val short = "a".repeat(3)
    val long = "xy".repeat(5)
    val a = byte[](3)
    val b = byte[](10)
    for (var i = 0; i < n; i += 1) {
        val first = (i & 1) == 0
        val text = first ? short : long
        val bytes = first ? a : b
        val name = Name(text)
        if (name.text.size() != bytes.bytes.length) return 1
        if (text.size() != (first ? 3 : 10)) return 2
        if (stop && i == 3) throw Failure.stop
    }
    return 0
}

fun replace(first: bool): int {
    var a = new_item(1)
    val b = new_item(2)
    val item = first ? a : b
    a = new_item(3)
    if (log != (first ? 0 : 1)) return 3
    if (item.n != (first ? 1 : 2)) return 4
    return 0
}

fun escape(first: bool): Item {
    val a = new_item(4)
    val b = new_item(5)
    return first ? a : b
}

fun main(): int {
    if (check(128, false) != 0) return 1
    try { discard check(7, true); return 2 } catch (Failure.stop) {}
    if (replace(true) != 0 || log != 123) return 3
    log = 0
    if (replace(false) != 0 || log != 123) return 4
    log = 0
    val saved = escape(true)
    if (log != 5 || saved.n != 4) return 5
    return 0
}
""")

    run(r"""
import std.collections
import std.runtime

enum Failure { stop }
var drops = 0
class Item(val n: int) { ~Item() { drops = drops * 10 + n } }
class Cell(var current: Item?)
struct Reader(val data: vector<int>?) {
    inline fun count(): usize {
        val values = this.data ?: fastfail()
        return values.size()
    }
    inline fun at(i: usize): int {
        val values = this.data ?: fastfail()
        return values[i]
    }
}

fun sum(reader: Reader): int {
    var result = 0
    for (var i: usize = 0; i < reader.count(); i += 1) result += reader.at(i)
    return result
}

fun take(cell: mut Cell, stop: bool): int {
    val saved = cell.current ?: return 0
    cell.current = null
    if (drops != 0) return -1
    if (stop) throw Failure.stop
    return saved.n
}

fun main(): int {
    val values = vector<int>()
    for (var i = 0; i < 32; i += 1) values.push_back(i)
    if (sum(Reader(values)) != 496) return 1
    val cell = Cell(Item(3))
    if (take(cell, false) != 3 || drops != 3 || take(cell, false) != 0) return 2
    drops = 0
    cell.current = Item(7)
    try { discard take(cell, true); return 3 } catch (Failure.stop) {}
    if (drops != 7) return 4
    return 0
}
""")

    run(r"""
import std.text
import std.serialization.binary

struct Header(val kind: byte, val code: uint16, val value: uint32)
struct Message(val header: Header, [binary_field(max_length: 128)] val text: string)

fun measure(n: int, length: usize): usize {
    val short = "a".repeat(3)
    val long = "b".repeat(length)
    var total: usize = 0
    for (var i = 0; i < n; i += 1) {
        val text = (i & 1) == 0 ? short : long
        total += binary.encoded_size(Message(Header(1, 2, 3), text))
    }
    return total
}

var drops = 0
class Item(val bit: int) { ~Item() { drops += bit } }
struct Entry(val index: int, val item: Item)
enum Failure { stop, invalid }

fun select(first: bool, stop: bool): Entry {
    var left = Item(1)
    val right = Item(2)
    for (var i = 0; i < 4; i += 1) {
        val owner = first ? left : right
        val entry = Entry(i, owner)
        if (i != 2) continue
        left = Item(4)
        if (drops != (first ? 0 : 1)) throw Failure.invalid
        if (stop) throw Failure.stop
        return entry
    }
    throw Failure.invalid
}

fun check(first: bool): bool {
    val saved = select(first, false)
    return saved.index == 2 && saved.item.bit == (first ? 1 : 2) && drops == (first ? 6 : 5)
}

fun main(): int {
    if (measure(64, 128) != (11 + 137) * 32) return 1
    try { discard measure(8, 129); return 2 } catch (binary_error.byte_limit) {}
    if (!check(true) || drops != 7) return 3
    drops = 0
    if (!check(false) || drops != 7) return 4
    drops = 0
    try { discard select(true, true); return 5 } catch (Failure.stop) {}
    if (drops != 7) return 6
    return 0
}
""")
