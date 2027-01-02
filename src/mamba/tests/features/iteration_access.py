"""Element references, destructive iteration and the lifetime of partitioned spans."""


def verify(run, reject):
    run("""
import std.collections
fun main(): int {
    val items = vector<int>()
    for (i in 1..5) items.push_back(i)
    for (mut ref value in items) value *= 2
    items.for_each { mut ref n -> n += 1 }
    var sum = 0
    for (ref value in items) sum += value
    if (sum != 35) return 1
    val capacity = items.capacity()
    for (move value in items) {
        if (value == 5) break
    }
    if (items.size() != 3 || items[0] != 7 || items[2] != 11) return 2
    if (items.capacity() != capacity) return 3
    val dest = vector<int>()
    items.for_each { move value -> dest.push_back(move value) }
    if (!items.empty() || dest.size() != 3 || dest[2] != 11) return 4
    items.push_back(42)
    for (ref move in items) return move
    return 5
}
""", status=42)
    run("""
import std.collections
var released = 0
enum fault { stop }
struct guard(val id: int) {
    guard(view other: guard) = delete
    ~guard() { released += id }
}
fun main(): int {
    val items = vector<guard>()
    for (i in 1..4) items.push_back(guard(i))
    try {
        for (move item in items) {
            if (item.id == 2) throw fault.stop
        }
    } catch (fault.stop) {}
    if (released != 3 || items.size() != 2 || items[0].id != 3) return 1
    for (move item in move items) break
    if (released != 10) return 2
    return 0
}
""")
    run("""
import std.memory
fun main(): int {
    var data: int[5] = {1, 2, 3, 4, 5}
    val values = span<int>(data)
    val [left, right] = values.split_at(3)
    if (left.length != 3 || right.length != 2) return 1
    for (mut ref item in left) item *= 2
    var sum = 0
    for (part in values.chunks(2)) sum += part[0]
    if (sum != 13 || data[1] != 4) return 2
    if (!values.split_at(0).left.empty() || !values.split_at(5).right.empty()) return 3
    val readonly = span<view int>(data)
    for (ref x in readonly) if (x <= 0) return 4
    val empty = values.subspan(5, 0).chunks(1).iterator()
    if (empty.has_next() || empty.offset != 0) return 5
    var halves = readonly.subspan(0, 4).chunks(2).iterator()
    if (halves.next().length != 2 || halves.offset != 2) return 6
    if (halves.next().length != 2 || halves.offset != 4 || halves.has_next()) return 7
    var tail = values.chunks(3).iterator()
    if (tail.next().length != 3 || tail.next().length != 2 || tail.offset != 5 || tail.has_next()) return 8
    var wide = values.chunks(usize.max_value).iterator()
    if (wide.next().length != 5 || wide.offset != 5 || wide.has_next()) return 9
    return 0
}
""")
    run("""
import std.collections
import std.concurrency.async
async fun main(): awaitable<int> {
    val q = queue<int>()
    q.push(10)
    q.push(32)
    for (move n in q) break
    val (sender, receiver) = async_queue<int>(1)
    await sender.push_async(q.pop())
    sender.close()
    var total = 10
    for await (move x in receiver) total += x
    return total
}
""", status=42)
    run("""
import std.collections
fun overwrite(values: mut vector<int>, mask: int): int {
    var total = 0
    for (mut ref cell in values) {
        cell ^= mask
        total += cell
    }
    return total
}
fun main(): int {
    val a = vector<int>()
    if (overwrite(a, 123) != 0) return 1
    for (var i = 0; i < 4099; i += 1) a.push_back(i)
    var expected = 0
    for (var i = 0; i < 4099; i += 1) expected += i ^ 37
    if (overwrite(a, 37) != expected) return 2
    for (var i: usize = 0; i < a.size(); i += 1) if (a[i] != (i as int ^ 37)) return 3
    val cap = a.capacity()
    var taken = 0
    for (move x in a) {
        if (x != (taken ^ 37)) return 4
        taken += 1
        if (taken == 9) break
    }
    if (a.size() != 4090 || a.capacity() != cap) return 5
    for (var i: usize = 0; i < a.size(); i += 1) if (a[i] != ((i as int + 9) ^ 37)) return 6
    for (move x in a) {}
    if (!a.empty() || a.capacity() != cap) return 7
    return 0
}
""")
    run("""
import std.collections
import std.memory.allocator
fun advance(alias: mut vector_ref_cursor<int, allocator<int>>) {
    if (alias.has_next()) alias.next_mut() += 10
}
fun write_alternately(a: mut vector<int>) {
    val cursor = a.ref_iterator()
    val other = cursor
    while (cursor.has_next()) {
        cursor.next_mut() += 20
        advance(other)
    }
}
fun main(): int {
    val a = vector<int>()
    for (i in 1..7) a.push_back(i)
    write_alternately(a)
    for (var i: usize = 0; i < a.size(); i += 1) {
        val delta = (i & 1) == 0 ? 20 : 10
        if (a[i] != i as int + 1 + delta) return 1
    }
    return 0
}
""")
    reject("import std.collections\nfun bad(v: vector<int>) { for (ref x in v) x = 0 }")
    reject("import std.collections\nfun bad() { val v = vector<int>(); for (move x in move v) {}; v.clear() }", "moved")
    reject("import std.memory\nfun bad(s: span<view int>) { for (mut ref x in s) x = 3 }")
    reject("import std.memory\nfun bad(): span<int> { var x: int[2] = {}; return span<int>(x).split_at(1).left }", "outlive")

    run(r"""
import std.collections

fun consume(items: mut vector<int>): uint64 {
    var sum: uint64 = 0
    var count = 0
    for (move item in items) {
        sum += (item * 23 + 7) as uint64
        count += 1
        if (count == 129) break
    }
    return sum
}

fun main(): int {
    for (var n = 0; n <= 270; n += 1) {
        var data = vector<int>()
        for (var k = 0; k < n; k += 1) data.push_back(k)
        val alias = data
        var begin = 0
        for (var pass = 0; pass < 3; pass += 1) {
            val end = begin + 129 < n ? begin + 129 : n
            var expected: uint64 = 0
            for (var i = begin; i < end; i += 1) expected += (i * 23 + 7) as uint64
            if (consume(data) != expected) return 1
            if (alias.size() != (n - end) as usize) return 2
            for (var j: usize = 0; j < alias.size(); j += 1) {
                if (alias[j] != end + j as int) return 3
            }
            begin = end
        }
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.memory.allocator

enum failure { stop }

fun early(a: mut vector<int>, mode: int): int {
    var result = 0
    for (ref x in a) {
        if (mode == 0) break
        if (mode == 1) return x
        if (mode == 2) throw failure.stop
        result += x
    }
    return result
}

fun cursor_out(a: mut vector<int>): vector_ref_cursor<int, allocator<int>> = a.ref_iterator()

fun update(a: mut vector<int>) {
    val left = cursor_out(a)
    val right = left
    if (left.has_next()) left.next_mut() += 7
    if (right.has_next()) right.next_mut() += 23
    while (left.has_next()) left.next_mut() -= 1
}

fun sum32(a: mut vector<int>): int {
    var total = 0
    for (ref item in a) total += item
    return total
}

fun run_case(n: int): int {
    val a = vector<int>()
    for (var i = 0; i < n; i += 1) a.push_back(i + 1)
    val initial = n * (n + 1) / 2
    val before = a.version()
    discard early(a, 0)
    if (early(a, 1) != (n > 0 ? 1 : 0)) return 1
    try {
        discard early(a, 2)
        if (n != 0) return 2
    } catch (failure.stop) {
        if (n == 0) return 3
    }
    if (early(a, 3) != initial || a.size() != n as usize || a.version() != before) return 4
    for (var k = 0; k < 9; k += 1) {
        for (mut ref x in a) x += 1
    }
    if (sum32(a) != initial + 9 * n || a.version() != before) return 5
    update(a)
    if (a.version() != before) return 6
    a.push_back(7)
    for (var i: usize = 0; i < n as usize; i += 1) {
        val changed = i == 0 ? 7 : (i == 1 ? 23 : -1)
        if (a[i] != i as int + 10 + changed) return 7
    }
    if (a[n as usize] != 7) return 8
    return 0
}

fun sole_cursor(n: int): vector_ref_cursor<int, allocator<int>> {
    val v = vector<int>()
    v.push_back(n)
    v.push_back(n + 1)
    return v.ref_iterator()
}

fun last_owner(n: int): int {
    val cursor = sole_cursor(n)
    val peer = cursor
    if (peer.next_ref() != n || cursor.next_ref() != n + 1) return 9
    val next = sole_cursor(n + 2)
    if (next.next_ref() != n + 2 || cursor.has_next()) return 10
    return 0
}

fun main(): int {
    for (var i = 0; i <= 132; i += 1) {
        val owner = last_owner(i)
        if (owner != 0) return owner
        val rc = run_case(i)
        if (rc != 0) return rc
    }
    return run_case(8193)
}
""")
