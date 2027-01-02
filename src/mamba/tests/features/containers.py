"""Native collection storage, ownership and traversal."""


def verify(run, reject):
    run("""
import std.collections
var drops = 0
struct Unique {
    val value: int
    Unique(x: int) { value = x }
    Unique(view other: Unique) = delete
    Unique(move other: Unique) { value = other.value }
    ~Unique() { drops += 1 }
}
fun consume(): int {
    val items = vector<Unique>()
    val item = Unique(42)
    items.push_back(move item)
    items.reserve(8)
    val result = items.pop_back()
    return result.value
}
fun main(): int {
    if (consume() != 42 || drops != 1) return 1
    return 0
}
""")
    reject("""
import std.collections
struct Borrowed(ref n: int)
fun leak(): vector<Borrowed> {
    val n = 3
    val items = vector<Borrowed>()
    items.push_back(Borrowed(ref n))
    return items
}
""", "outlive")
    run("""
import std.collections
import std.memory.allocator
struct Pool {
    noexcept fun allocate(n: usize): Value* = allocator<Value>().allocate(n)
    unsafe noexcept fun deallocate(p: Value*, n: usize) {
        unsafe { allocator<Value>().deallocate(p, n) }
    }
}
var drops = 0
class Value(val n: int) {
    ~Value() { drops += 1 }
}
fun consume(): int {
    val items = vector<Value, Pool>()
    for (var i = 0; i < 80; i += 1) items.push_back(Value(i))
    val alias = items
    val keep = items[2]
    val last = alias.pop_back()
    alias[2] = Value(90)
    items.clear()
    if (drops != 79 || last.n != 79 || keep.n != 2) return 1
    return 0
}
fun main(): int {
    if (consume() != 0 || drops != 81) return 2
    return 0
}
""")
    run("""
import std.collections
import std.memory.allocator
struct Pool {
    noexcept fun allocate(n: usize): void** = allocator<void*>().allocate(n)
    unsafe noexcept fun deallocate(p: void**, n: usize) {
        unsafe { allocator<void*>().deallocate(p, n) }
    }
}
fun main(): int {
    val items = vector<string, Pool>()
    items.push_back("a")
    items.push_back("b")
    items.reserve(8)
    if (items[0] != "a" || items.pop_back() != "b") return 1
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    val values = hash_map<int, string>()
    val keys = hash_set<int>()
    // All keys start at the same bucket throughout this test.
    for (var i = 0; i < 64; i += 1) {
        val key = i * 1024
        if (!values.put(key, "first") || !keys.insert(key)) return 1
        if (values.put(key, "next") || keys.insert(key)) return 2
    }
    for (var i = 0; i < 64; i += 2) {
        val key = i * 1024
        if (!values.remove(key) || !keys.remove(key)) return 3
        if (values.get(key).has_value || keys.contains(key)) return 4
    }
    values.reserve(128)
    val sorted = map<int, string>()
    val ordered = set<int>()
    for (entry in values) {
        if (!keys.contains(entry.first) || entry.second != "next") return 5
        sorted[entry.first] = entry.second
        if (!ordered.insert(entry.first)) return 6
    }
    var index: usize = 0
    for (key in ordered) {
        if (key != (2 * (index as int) + 1) * 1024 || sorted.lower_bound(key) != index) return 7
        if (sorted[key] != "next") return 8
        index += 1
    }
    if (index != 32 || !sorted.remove(1024) || !ordered.remove(1024)) return 9
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    val ends = deque<int>()
    val links = list<int>()
    val heap = priority_queue<int>()
    for (var i = 0; i < 33; i += 1) {
        ends.push_back(i)
        links.push_back(i)
        heap.push((7 * i) % 33)
    }
    for (var i = 0; i < 16; i += 1) {
        if (ends.pop_front() != i || ends.pop_back() != 32 - i) return 1
        if (links.remove_at(1) != i + 1) return 2
    }
    if (ends.pop_back() != 16 || !ends.empty()) return 3
    for (var i = 32; i >= 0; i -= 1) {
        if (heap.top() != i || heap.pop() != i) return 4
    }
    links.insert(1, 16)
    links[0] = 15
    val fifo = queue<int>()
    val lifo = stack<int>()
    for (item in links) {
        fifo.push(item)
        lifo.push(item)
    }
    val doubled = fifo.map_now { it * 2 }
    if (doubled.size() != 18 || doubled[0] != 30 || doubled[17] != 64) return 5
    for (var i = 0; i < 18; i += 1) {
        if (fifo.pop() != i + 15 || lifo.pop() != 32 - i) return 6
    }
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    val bits = bit_set(67)
    for (var i: usize = 0; i < bits.size(); i += 1) bits[i] = true
    if (!bits.all() || bits.count() != 67) return 1
    bits.reset(31)
    bits.flip(63)
    var count = 0
    for (bit in bits) if (bit) count += 1
    if (count != 65 || bits[31] || bits[63]) return 2
    bits.clear()
    if (!bits.none() || bits.empty()) return 3
    return 0
}
""")
    run("""
import std.collections
var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }
fun exercise(): int {
    val ring = deque<Item>()
    ring.reserve(5)
    for (var i = 0; i < 5; i += 1) ring.push_back(Item(i))
    if (ring.pop_front().id != 0 || ring.pop_front().id != 1) return 1
    ring.push_back(Item(5))
    ring.push_back(Item(6))
    ring.push_front(Item(1))
    ring.reserve(13)
    if (ring.front().id != 1 || ring.back().id != 6) return 2
    val cursor = ring.iterator()
    ring[1] = Item(22)
    if (cursor.next().id != 1 || cursor.next().id != 22) return 3
    val links = list<Item>()
    while (!ring.empty()) links.push_front(ring.pop_back())
    val node = unsafe links.first_node()
    links.push_back(Item(7))
    links.insert(1, Item(12))
    discard links.remove_at(1)
    unsafe { if (node != links.first_node() || node.value.id != 1) return 4 }
    if (links.pop_back().id != 7) return 5
    links[1] = Item(2)
    for (item in links) ring.push_back(item)
    links.clear()
    for (var i = 1; i <= 6; i += 1) {
        if (ring.pop_front().id != i) return 6
    }
    val stack_items = stack<int>()
    stack_items.push(1)
    stack_items.push(2)
    val current = stack_items.iterator()
    if (current.next() != 2 || current.next() != 1 || current.has_next()) return 7
    return 0
}
fun main(): int {
    val r = exercise()
    if (r != 0) return r
    if (drops != 12) return 8
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    val tree = map<int, int>()
    val flat = flat_map<int, int>()
    val keys = set<int>()
    val sorted = flat_set<int>()
    // Alternate between full permutations and partial erasure, then drain the tree.
    for (var step = 0; step < 960; step += 1) {
        val key = ((step % 127) * (1 + step / 127) + 37) % 127
        if ((step / 127) % 2 == 0 || step % 3 == 0) {
            if (tree.put(key, step) != flat.put(key, step)) return 1
            if (keys.insert(key) != sorted.insert(key)) return 2
        } else {
            if (tree.remove(key) != flat.remove(key)) return 3
            if (keys.remove(key) != sorted.remove(key)) return 4
        }
        if (tree.size() != flat.size() || tree.size() != keys.size()) return 5
        if (tree.lower_bound(key) != flat.lower_bound(key)) return 6
        if (step % 13 == 0) {
            var index: usize = 0
            for (item in tree) {
                val other = flat.entry_at(index)
                if (item.first != other.first || item.second != other.second) return 7
                if (tree.entry_at(index).first != keys.at(index) || sorted.at(index) != item.first) return 8
                if (tree.lower_bound(item.first) != index) return 9
                index += 1
            }
            if (index != flat.size()) return 10
        }
    }
    for (var i = 0; i < 127; i += 1) {
        val key = (i * 71) % 127
        if (tree.remove(key) != flat.remove(key)) return 11
    }
    if (!tree.empty() || !flat.empty()) return 12
    return 0
}
""")
    run("""
import std.collections
var drops = 0
struct Unique {
    val value: int
    Unique(x: int) { value = x }
    Unique(view other: Unique) = delete
    Unique(move other: Unique) { value = other.value }
    ~Unique() { drops += 1 }
    operator <(view left: Unique, view right: Unique): bool = left.value < right.value
}
fun consume(): int {
    val fifo = queue<Unique>()
    val lifo = stack<Unique>()
    val links = list<Unique>()
    val heap = priority_queue<Unique>()
    val sorted = map<int, Unique>()
    val flat = flat_map<int, Unique>()
    val hash = hash_map<int, Unique>()
    for (var i = 0; i < 15; i += 1) {
        val item = Unique(i)
        fifo.push(move item)
        val result = fifo.pop()
        lifo.push(move result)
        links.push_front(Unique(i))
        heap.push(Unique(i))
        sorted[i] = Unique(i)
        flat[14 - i] = Unique(i)
        hash[i] = Unique(i)
        sorted[i] = Unique(i)
        flat[14 - i] = Unique(i)
        hash[i] = Unique(i)
    }
    for (var i = 0; i < 15; i += 1) {
        val a = lifo.pop()
        val b = links.pop_front()
        val c = heap.pop()
        if (a.value != 14 - i || a.value != b.value || a.value != c.value) return 1
        if (!sorted.remove(i) || !flat.remove(i) || !hash.remove(i)) return 2
    }
    return 0
}
fun main(): int {
    val r = consume()
    if (r != 0) return r
    if (drops != 135) return 3
    return 0
}
""")
    run("""
import std.collections
var drops = 0
struct Key {
    val id: int
    Key(x: int) { id = x }
    Key(view other: Key) = delete
    Key(move other: Key) { id = other.id }
    ~Key() { drops += 1 }
    view fun hash_code(): usize = this.id as usize
    operator <(view a: Key, view b: Key): bool = a.id < b.id
    operator ==(view a: Key, view b: Key): bool = a.id == b.id
}
fun exercise(): int {
    val t = set<Key>()
    val f = flat_set<Key>()
    val h = hash_set<Key>()
    for (var i = 0; i < 30; i += 1) {
        val key = Key(i)
        if (!t.insert(move key) || !f.insert(Key(i)) || !h.insert(Key(i))) return 1
        if (t.insert(Key(i)) || f.insert(Key(i)) || h.insert(Key(i))) return 2
    }
    for (var i = 0; i < 30; i += 1) {
        val key = Key(i)
        if (!t.remove(key) || !f.remove(key) || !h.remove(key)) return 3
    }
    return 0
}
fun main(): int {
    val r = exercise()
    if (r != 0) return r
    if (drops != 210) return 4
    return 0
}
""")
    run("""
import std.collections
import std.memory.allocator
var outstanding: usize = 0
var used: int = 0
struct Pool<T>(val id: int) {
    noexcept fun allocate(n: usize): T* {
        used = used | id
        outstanding += n
        return allocator<T>().allocate(n)
    }
    unsafe noexcept fun deallocate(p: T*, n: usize) {
        outstanding -= n
        unsafe { allocator<T>().deallocate(p, n) }
    }
}
fun exercise() {
    val ring = deque<int, Pool<int>>(Pool<int>(1))
    val q = queue<int, Pool<int>>(Pool<int>(2))
    val s = stack<int, Pool<int>>(Pool<int>(4))
    val heap = priority_queue<int, Pool<int>>(Pool<int>(8))
    val links = list<int, Pool<list_node<int>>>(Pool<list_node<int>>(16))
    val bits = basic_bit_set<Pool<uint32>>(63, Pool<uint32>(32))
    val h = hash_map<int, int, Pool<map_entry<int, int>>, Pool<usize>>(Pool<map_entry<int, int>>(64), Pool<usize>(128))
    val hs = hash_set<int, Pool<map_entry<int, bool>>, Pool<usize>>(Pool<map_entry<int, bool>>(256), Pool<usize>(512))
    val t = map<int, int, Pool<tree_node<int, int>>>(Pool<tree_node<int, int>>(1024))
    val ts = set<int, Pool<tree_node<int, bool>>>(Pool<tree_node<int, bool>>(2048))
    val f = flat_map<int, int, Pool<map_entry<int, int>>>(Pool<map_entry<int, int>>(4096))
    val fs = flat_set<int, Pool<map_entry<int, bool>>>(Pool<map_entry<int, bool>>(8192))
    for (var i = 0; i < 24; i += 1) {
        ring.push_front(i)
        q.push(i)
        s.push(i)
        heap.push(i)
        links.push_back(i)
        bits[i as usize] = true
        h[i] = i
        t[i] = i
        f[i] = i
        discard hs.insert(i)
        discard ts.insert(i)
        discard fs.insert(i)
    }
}
fun main(): int {
    exercise()
    if (outstanding != 0 || used != 16383) return 1
    return 0
}
""")
    run("""
import std.collections
fun bits(a: bit_set): int {
    val iter: bit_iterator = a.iterator()
    if (!iter.has_next()) return 1
    return 0
}
fun main(): int {
    val a: bit_set = bit_set(8)
    val t = map<string, int>()
    val f = flat_map<string, int>()
    val h = hash_map<string, int>()
    t["orange"] = 42
    f["orange"] = 42
    h["orange"] = 42
    if (t["orange"] != 42 || f["orange"] != 42 || h["orange"] != 42) return 2
    t["or"] = 2
    t["z"] = 3
    f["or"] = 2
    if (t.entry_at(0).first != "or" || t.lower_bound("p") != 2 || f.lower_bound("orange") != 1) return 3
    val heap = priority_queue<string>()
    heap.push("pear")
    heap.push("peach")
    if (heap.pop() != "pear") return 4
    return bits(a)
}
""")
    for collection in ("deque", "list"):
        reject("""
import std.collections
struct Borrowed(ref n: int)
fun leak(): COLLECTION<Borrowed> {
    val n = 3
    val items = COLLECTION<Borrowed>()
    items.push_back(Borrowed(ref n))
    return items
}
""".replace("COLLECTION", collection), "outlive")

    run("""
import std.collections
var drops = 0
struct Unique {
    val n: int
    Unique(n: int) { this.n = n }
    Unique(view other: Unique) = delete
    Unique(move other: Unique) { n = other.n }
    ~Unique() { drops += 1 }
}
fun check(): int {
    val values = vector<Unique>()
    values.push_back(Unique(2))
    values.insert(0, Unique(0))
    values.insert(1, Unique(1))
    values.insert(3, Unique(3))
    values.reserve(17)
    val middle = values.remove_at(1)
    val first = values.remove_at(0)
    if (drops != 0 || first.n != 0 || middle.n != 1) return 1
    if (values.size() != 2 || values[0].n != 2 || values[1].n != 3) return 2
    return 0
}
fun main(): int {
    val error = check()
    if (error != 0) return error
    return drops == 4 ? 0 : 3
}
""")

    run("""
import std.algorithm
import std.memory.allocator
import std.collections
var allocations = 0
var released = 0
struct Pool {
    noexcept fun allocate(n: usize): int* {
        allocations += 1
        return allocator<int>().allocate(n)
    }
    unsafe noexcept fun deallocate(p: int*, n: usize) {
        released += 1
        unsafe { allocator<int>().deallocate(p, n) }
    }
}
fun check(): int {
    val source = vector<int, Pool>(Pool())
    val dest = vector<int, Pool>(Pool())
    source.reserve(31)
    for (var i = 0; i < 32; i += 1) source.push_back(i)
    if (allocations != 2 || released != 1) return 1
    copy(source, dest)
    // Custom allocators observe the same calls as repeated insertion.
    if (dest.capacity() != 32 || allocations != 8 || released != 6) return 2
    for (var i: usize = 0; i < 32; i += 1) if (dest[i] != i as int) return 3
    return 0
}
fun main(): int {
    val result = check()
    if (result != 0) return result
    return released == 8 ? 0 : 4
}
""")

    run("""
import std.collections
fun step(values: mut vector<int>, i: int): int {
    if (i == 12) values.push_back(1000)
    return values.size() as int
}
fun main(): int {
    val items = vector<int>()
    items.reserve(1027)
    for (var i = 0; i < 1027; i += 1) items.push_back(i * 17 + 9)
    if (items.size() != 1027 || items.version() != 1027) return 1
    for (var i: usize = 0; i < items.size(); i += 1) if (items[i] != (i as int) * 17 + 9) return 2

    val other = vector<int>()
    other.reserve(31)
    for (var i = 0; i < 31; i += 1) other.push_back(step(other, i))
    if (other.size() != 32 || other.version() != 32 || other[12] != 1000) return 3
    for (var i: usize = 0; i < other.size(); i += 1) if (i != 12 && other[i] != i as int) return 4
    return 0
}
""")

    run("""
import std.collections
fun main(): int {
    for (var head = 0; head < 13; head += 1) {
        for (var used = 0; used <= 13; used += 1) {
            val ring = deque<int>()
            ring.reserve(13)
            for (var i = 0; i < head; i += 1) {
                ring.push_back(i)
                if (ring.pop_front() != i) return 1
            }
            for (var i = 0; i < used; i += 1) ring.push_back(i * 17)
            val before = ring.version()
            val cursor = ring.iterator()
            ring.reserve(21)
            if (ring.version() != before || ring.size() != used as usize) return 2
            for (var i = 0; i < used; i += 1) if (cursor.next() != i * 17) return 3
            if (cursor.has_next()) return 4
            for (var i = 0; i < used; i += 1) if (ring.pop_front() != i * 17) return 5
        }
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.text

fun retained_key(): string {
    val table = hash_map<string, int>()
    table["x".repeat(31)] = 23
    for (entry in table) {
        if (entry.first.size() != 31 || entry.second != 23) return "bad"
        table.clear()
        return entry.first
    }
    return "empty"
}

fun replace_value(): int {
    val table = map<string, string>()
    table["k".repeat(66)] = "a".repeat(35)
    for (entry in table) {
        val n = entry.second.size()
        table[entry.first] = "b".repeat(64)
        if (entry.second.size() != n || entry.second != "a".repeat(35)) return 1
        if (table["k".repeat(66)].size() != 64) return 2
    }
    return 0
}

enum Stop { now, wrong }
fun stop_early(table: mut hash_map<string, int>) {
    for (entry in table) {
        if (entry.first.size() > 0) {
            table.clear()
            if (entry.first != "a".repeat(29)) throw Stop.wrong
            throw Stop.now
        }
    }
}

fun main(): int {
    if (retained_key() != "x".repeat(31) || replace_value() != 0) return 1
    val names = hash_map<string, int>()
    val sorted = map<string, int>()
    for (var i = 1; i <= 40; i += 1) {
        val key = "y".repeat(i as usize)
        names[key] = i
        sorted[key] = i
    }
    var sum = 0
    for (entry in names) sum += (entry.first.size() as int) * entry.second
    if (sum != 22140) return 2
    var index: usize = 1
    for (entry in sorted) {
        if (entry.first.size() != index || entry.second != index as int) return 3
        index += 1
    }
    if (index != 41) return 4
    names.clear()
    names["a".repeat(29)] = 41
    try { stop_early(names) } catch (Stop.now) {
        if (names.empty()) return 0
    }
    return 5
}
""")

    run(r"""
import std.collections

var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }

fun objects(): int {
    val items = deque<Item>()
    items.reserve(8)
    for (var i = 0; i < 8; i += 1) items.push_back(Item(i))
    for (var i = 0; i < 5; i += 1) items.push_back(items.pop_front())
    val it = items.iterator()
    val first = it.next()
    items[0] = Item(99)
    if (first.id != 5 || drops != 0) return 1
    items.reserve(13)
    for (var i = 1; i < 8; i += 1) if (it.next().id != (i + 5) % 8) return 2
    if (it.has_next()) return 3
    return 0
}

fun main(): int {
    for (var n = 1; n <= 17; n += 1) {
        for (var head = 0; head < n; head += 1) {
            val items = deque<int>()
            items.reserve(n as usize)
            for (var i = 0; i < head; i += 1) items.push_back(-1)
            for (var i = 0; i < head; i += 1) discard items.pop_front()
            for (var count = 1; count <= n; count += 1) {
                items.push_back(count)
                var expected = 1
                for (item in items) {
                    if (item != expected) return 1
                    expected += 1
                }
                if (expected != count + 1) return 2
            }
        }
    }
    if (objects() != 0 || drops != 9) return 3
    return 0
}
""")

    run(r"""
import std.collections

enum Stop { now }

var calls = 0
fun checked_stamp(value: int): int {
    calls += 1
    if (value == 2) throw Stop.now
    return value
}

fun main(): int {
    val v = vector<int>()
    val empty = v.map_now { it + 1 }
    if (!empty.empty() || empty.capacity() != 0) return 1
    for (var i = 0; i < 17; i += 1) v.push_back(i)
    val mapped = v.map_now { n ->
        if (n == 0) {
            v.reserve(81)
            v[1] = 23
        }
        (n as int64) + 2
    }
    if (mapped.size() != 17 || mapped.capacity() != 17 || mapped[1] != 25 || mapped[16] != 18) return 2
    val filtered = v.filter_now { n ->
        if (n == 0) {
            v.reserve(160)
            v[3] = 94
        }
        (n & 1) == 0
    }
    if (filtered.size() != 10 || filtered.capacity() != 16 || filtered[2] != 94 || filtered[9] != 16) return 3
    try {
        discard v.map_now { checked_stamp(it) }
        return 4
    } catch {}
    if (calls != 3 || v.size() != 17 || v[3] != 94) return 5
    try {
        discard v.filter_now { checked_stamp(it) != 0 }
        return 6
    } catch {}
    if (calls != 6 || v[1] != 23 || v[16] != 16) return 7
    for (var i = 17; i < 259; i += 1) v.push_back(i)
    calls = 0
    val sparse = v.filter_now { n ->
        calls += 1
        n < 3 || n == 256 || n == 258
    }
    if (calls != 259 || sparse.size() != 4 || sparse.capacity() != 4) return 8
    if (sparse[0] != 0 || sparse[1] != 2 || sparse[2] != 256 || sparse[3] != 258) return 9
    return 0
}
""")

    run(r"""
import std.collections

fun verify(n: usize): int {
    val bits = bit_set(n)
    if (!bits.none() || bits.count() != 0 || bits.size() != n) return 1
    var expected: usize = 0
    for (var i: usize = 0; i < n; i += 1) {
        if (i % 5 == 0) bits.set(i)
        if (i % 3 != 0) bits.flip(i)
        if (i % 11 == 7) bits.reset(i)
    }
    var i: usize = 0
    for (b in bits) {
        val value = (i % 11 != 7) && ((i % 5 == 0) != (i % 3 != 0))
        if (b != value || bits[i] != value || bits.test(i) != value) return 2
        if (value) expected += 1
        i += 1
    }
    if (i != n || bits.count() != expected) return 3
    for (var j: usize = 0; j < n; j += 1) bits[j] = true
    if (!bits.all() || bits.count() != n) return 4
    bits.clear()
    if (bits.any() || bits.count() != 0) return 5
    return 0
}

fun main(): int {
    for (var n: usize = 0; n < 132; n += 1) {
        val code = verify(n)
        if (code != 0) return code
    }
    return verify(8201)
}
""")

    run(r"""
import std.collections
import std.memory.allocator

var allocations = 0
struct Pool {
    noexcept fun allocate(count: usize): int* {
        allocations += 1
        return allocator<int>().allocate(count)
    }
    unsafe noexcept fun deallocate(data: int*, count: usize) {
        unsafe { allocator<int>().deallocate(data, count) }
    }
}

fun insert_extra(dst: queue<int>, value: int): int {
    if (value == 12) dst.push(-1)
    return value
}

fun main(): int {
    val a = deque<byte>()
    for (var i = 0; i < 257; i += 1) a.push_back((i * 7) as byte)
    if (a.size() != 257 || a.version() != 257) return 1
    a.push_front(55)
    for (var i = 256; i >= 0; i -= 1) if (a.pop_back() != (i * 7) as byte) return 2
    if (a.pop_front() != 55 || a.version() != 516) return 3

    val fifo = queue<int64>()
    for (var i: usize = 0; i < 1031; i += 1) fifo.push(i as int64 - 19)
    val lifo = stack<int16>()
    for (var i = 0; i < 1031; i += 1) lifo.push((i - 19) as int16)
    if (lifo.top() != 1011 || fifo.front() != -19 || fifo.back() != 1011) return 4
    for (var i = 0; i < 1031; i += 1) {
        if (fifo.pop() != i as int64 - 19 || lifo.pop() != (1011 - i) as int16) return 5
    }
    if (!lifo.empty() || !fifo.empty()) return 6

    val custom = queue<int, Pool>()
    for (var i = 0; i < 17; i += 1) custom.push(i)
    if (allocations != 6 || custom.back() != 16) return 7
    val extra = queue<int>()
    for (var i = 0; i < 31; i += 1) extra.push(insert_extra(extra, i))
    if (extra.size() != 32) return 8
    for (var i = 0; i < 12; i += 1) if (extra.pop() != i) return 9
    if (extra.pop() != -1 || extra.pop() != 12) return 10
    val partial = deque<int>()
    for (var i = 0; i < 63; i += 1) {
        if (i == 17) break
        partial.push_back(i)
    }
    if (partial.size() != 17 || partial.version() != 17 || partial.back() != 16) return 11
    return 0
}
""")

    run(r"""
import std.collections
fun main(): int {
    val tree = map<int, int>()
    for (var i = 0; i < 4096; i += 1) {
        val key = (i * 313) % 4096
        if (!tree.put(key, key * 2)) return 1
    }
    for (var i = 0; i < 4096; i += 3) {
        if (!tree.remove(i)) return 2
    }

    val cursor = tree.iterator()
    var rank: usize = 0
    for (item in tree) {
        if (item.first == 1 && tree.put(4094, 99)) return 3
        val key = (rank / 2 * 3 + rank % 2 + 1) as int
        if (item.first != key || tree.entry_at(rank).first != key) return 4
        if (item.second != (key == 4094 ? 99 : key * 2)) return 5
        if (rank % 2 == 0 && cursor.next().first != tree.entry_at(rank / 2).first) return 6
        rank += 1
    }
    if (rank != tree.size() || !cursor.has_next()) return 7
    var other = (rank + 1) / 2
    while (cursor.has_next()) {
        if (cursor.next().first != tree.entry_at(other).first) return 8
        other += 1
    }
    if (other != rank) return 9
    return 0
}
""")

    run(r"""
import std.collections
import std.text
import std.io
import std.utility

fun main(): int {
    val values = hash_map<string, int>()
    val literal = "é\0a猫string key-64"
    val heap = format("é\0a", "猫string key-", 64)
    val before = heap.hash_code()
    var found = -1
    if (values.try_get(literal, found) || found != -1) return 9
    if (!values.put(heap, 8) || !values.contains(literal) || values[literal] != 8) return 1
    if (values.put(literal, 9) || values[heap] != 9 || heap.hash_code() != before) return 2
    if (!values.try_get(literal, found) || found != 9) return 10
    val keys = vector<string>()
    for (var n: usize = 0; n <= 128; n += 1) {
        val key = "A".repeat(n)
        keys.push_back(key)
        if (!values.put(key, n as int)) return 3
    }
    values.reserve(1024)
    for (var i: usize = 0; i < keys.size(); i += 1) {
        val key = keys[i]
        if (values[key] != i as int || values["A".repeat(i)] != i as int) return 4
        if (i % 2 == 0 && !values.remove(key)) return 5
    }
    for (var i: usize = 0; i < keys.size(); i += 1) {
        val copy = "A".repeat(i)
        if (values.contains(copy) != (i % 2 != 0)) return 6
        found = -2
        if (values.try_get(copy, found) != (i % 2 != 0)) return 11
        if (found != (i % 2 != 0 ? i as int : -2)) return 12
    }
    if (values[heap] != 9 || !values.remove(literal) || values.contains(heap)) return 7
    for (var i = 0; i < 32; i += 1) {
        val key = format("same-width-", 1000 + i)
        values[key] = i
        if (!values.try_get(key, found) || found != i) return 13
        if (!values.remove(format("same-width-", 1000 + i))) return 8
        if (values.try_get(key, found) || found != i) return 14
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.memory

fun check(size: int, step: int): bool {
    val data = vector<int>()
    var storage: int[163] = {}
    val reference = span<int>(storage)
    for (var i = 0; i < size; i += 1) {
        data.push_back(5 * i + step)
        reference[i as usize] = 5 * i + step
    }
    for (var i = 0; i < 64; i += 1) {
        val p = ((i * step + 1) & 127) as usize
        data.swap_at(i as usize, p)
    }
    for (var i = 0; i < 64; i += 1) {
        val p = (i * step + 1) & 127
        val saved = reference[i as usize]
        reference[i as usize] = reference[p as usize]
        reference[p as usize] = saved
    }
    for (var i = 0; i < size; i += 1) {
        if (data[i as usize] != reference[i as usize]) return false
    }
    return true
}

fun main(): int {
    // The masked upper bound need not fit if no actual index reaches it.
    if (!check(64, 0) || !check(65, 1)) return 1
    if (!check(128, 73) || !check(163, 19)) return 2
    return 0
}
""")

    run(r"""
import std.collections

fun main(): int {
    for (var capacity: usize = 1; capacity <= 69; capacity += 1) {
        val items = deque<int>()
        items.reserve(capacity)
        for (var i: usize = 0; i < capacity; i += 1) items.push_back(i as int)
        for (var step: usize = 0; step <= 2 * capacity; step += 1) {
            for (var i: usize = 0; i < capacity; i += 1) if (items[i] != (step + i) as int) return 1
            if (items.pop_front() != step as int) return 2
            items.push_back((step + capacity) as int)
        }
        val start = items.front()
        val iter = items.iterator()
        items.reserve(capacity * 2 + 5)
        for (var i: usize = 0; i < capacity; i += 1) {
            if (items[i] != start + i as int || iter.next() != items[i]) return 3
            items[i] = -(i as int)
        }
        while (!items.empty()) {
            val last = items.size() - 1
            if (items.pop_back() != -(last as int)) return 4
        }
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.text

struct Point { val x: int; val y: int }

fun main(): int {
    val data = vector<int>()
    if (data.first() != null || data.last() != null || data.single() != null) return 1
    data.push_back(0)
    if ((data.first() ?: 1) != 0 || (data.last() ?: 1) != 0 || (data.single() ?: 1) != 0) return 2
    data.push_back(-9)
    val iter = data.iterator()
    data.reserve(41)
    if (data.first()!! != 0 || data.last()!! != -9 || data.single() != null) return 3
    if (iter.next() != 0 || iter.next() != -9 || iter.has_next()) return 4
    discard data.pop_back()
    data[0] = 17
    if (data.single()!! != 17) return 5
    val points = vector<Point>()
    points.push_back(Point(3, 7))
    val first = points.single()!!
    points.push_back(Point(8, 11))
    if (first.y != 7 || points.first()!!.x != 3 || points.last()!!.y != 11 || points.single() != null) return 6
    val text = vector<string>()
    text.push_back("abc".repeat(50))
    val saved = text.last()!!
    text.clear()
    if (saved.size() != 150 || text.first() != null) return 7
    return 0
}
""")

    run(r"""
import std.collections

fun main(): int {
    for (var n: usize = 1; n <= 65; n += 1) {
        var data = vector<int>()
        data.reserve(n + 3)
        for (var i: usize = 0; i < n; i += 1) data.push_back(i as int * 17 - 103)
        for (var k: usize = 0; k < n; k += 1) {
            val index = (k * 67 + n - 1) % n
            val before = data.version()
            val previous = data[index]
            val tail = data[n - 1]
            if (data.swap_remove(index) != previous || data.size() != n - 1) return 1
            if (data.version() != before + 1) return 2
            if (index < n - 1 && data[index] != tail) return 3
            data.push_back(previous)
            if (data.size() != n || data[n - 1] != previous || data.version() != before + 2) return 4
        }
    }
    return 0
}
""")

    run(r"""
import std.collections

fun main(): int {
    for (var size: usize = 0; size <= 67; size += 1) {
        val q = deque<int>()
        q.reserve(size + 1)
        for (var i: usize = 0; i < size; i += 1) q.push_back(i as int)
        val rev = q.version()
        for (var j = 1; j <= 137; j += 1) {
            q.push_front(-j)
            if (q.pop_back() != size as int - j || q.size() != size) return 1
        }
        for (var k = 0; k < 137; k += 1) {
            q.push_back(size as int - 137 + k)
            if (q.pop_front() != k - 137 || q.size() != size) return 2
        }
        if (q.version() != rev + 4 * 137) return 3
        for (var i: usize = 0; i < size; i += 1) if (q[i] != i as int) return 4
        q.push_front(-1)
        q.push_back(size as int)
        if (q.front() != -1 || q.back() != size as int) return 5
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.text
import std.io

private fun shares(view a: string, view b: string): bool {
    unsafe { return a.as_bytes().data == b.as_bytes().data }
}

private fun distinct(view a: string, view b: string): bool {
    unsafe { return a.as_bytes().data != b.as_bytes().data }
}

fun main(): int {
    val empty = ""
    val table = hash_map<string, int>()
    if (!shares(empty, empty) || distinct(empty, empty)) return 1
    for (var i = 0; i < 192; i += 1) {
        val key = format("a猫", i)
        val alias = key
        val other = format("b猫", i)
        if (!shares(alias, key) || distinct(alias, key)) return 2
        if (shares(other, key) || !distinct(key, other) || shares(key, empty)) return 3
        unsafe {
            if (alias.as_bytes().subspan(1, 3).data == key.as_bytes().data) return 4
        }
        if (!table.put(alias, i)) return 5
        var found = -1
        if (!table.try_get(key, found) || found != i) return 6
        if (table.try_get(other, found) || found != i) return 7
        if (table.size() % 6 == 0) {
            if (!table.remove(key) || table.try_get(key, found) || found != i) return 8
            if (!table.put(format("a猫", i), i)) return 9
        }
    }
    for (var i = 0; i < 192; i += 2) {
        if (!table.remove(format("a猫", i))) return 10
    }
    for (var i = 0; i < 192; i += 1) {
        var found = -1
        if (table.try_get(format("a猫", i), found) != (i % 2 == 1)) return 11
        if (found != (i % 2 == 1 ? i : -1)) return 12
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.memory.allocator

var allocations = 0
struct Pool {
    noexcept fun allocate(count: usize): int* {
        allocations += 1
        return allocator<int>().allocate(count)
    }
    unsafe noexcept fun deallocate(data: int*, count: usize) {
        unsafe { allocator<int>().deallocate(data, count) }
    }
}

fun only_sum(seed: int): int {
    var result = 0
    val s = stack<int>()
    for (var i = 0; i < 17; i += 1) {
        s.push(seed - i)
        result += s.top() + s.size() as int
    }
    return result
}

fun main(): int {
    if (only_sum(42) != 17 * 43) return 1
    val s = stack<int>()
    var sum = 0
    for (var i = 0; i < 17; i += 1) {
        s.push(-i)
        sum += s.top() + s.top() + s.size() as int
    }
    if (sum != -119 || s.size() != 17) return 2
    for (var i = 16; i >= 0; i -= 1) if (s.pop() != -i) return 3
    val q = queue<int16>()
    sum = 0
    for (var i = 0; i < 33; i += 1) {
        q.push((i - 16) as int16)
        sum += q.back() as int + q.size() as int
    }
    if (sum != 561 || q.front() != -16 || q.back() != 16) return 4
    for (var i = 0; i < 33; i += 1) if (q.pop() != (i - 16) as int16) return 5
    val d = deque<byte>()
    sum = 0
    for (var i = 0; i < 257; i += 1) {
        d.push_back(i as byte)
        sum += d.back() as int
    }
    if (sum != 32640 || d.version() != 257 || d[255] != 255) return 6
    val v = vector<int>()
    sum = 0
    for (var i = 0; i < 33; i += 1) {
        v.push_back(i)
        sum += v.size() as int
    }
    if (sum != 561 || v.size() != 33 || v.capacity() != 64 || v[32] != 32) return 7
    val pool = stack<int, Pool>()
    sum = 0
    for (var i = 0; i < 17; i += 1) {
        pool.push(i)
        sum += pool.top()
    }
    if (allocations != 6 || sum != 136) return 8
    val previous = stack<int>()
    previous.push(-1)
    sum = 0
    for (var i = 0; i < 17; i += 1) {
        sum += previous.top()
        previous.push(i)
    }
    if (sum != 119 || previous.top() != 16) return 9
    return 0
}
""")

    run(r"""
import std.collections

fun main(): int {
    for (var size = 0; size <= 67; size += 1) {
        val ring = deque<int>()
        ring.reserve(size as usize)
        for (var i = 0; i < size; i += 1) ring.push_back(i)
        val revision = ring.version()
        var sum = 0
        for (var i = 0; i < 137; i += 1) {
            ring.push_front(-1 - i)
            sum += ring.pop_back()
        }
        if (sum != 137 * (size - 69) || ring.size() != size as usize) return 1
        for (var i = 0; i < size; i += 1) {
            if (ring[i as usize] != i - 137) return 2
        }
        for (var i = 0; i < 137; i += 1) {
            ring.push_back(size + i - 137)
            sum -= ring.pop_front()
        }
        if (sum != size * 137 || ring.version() != revision + 4 * 137) return 3
        for (var i = 0; i < size; i += 1) {
            if (ring[i as usize] != i) return 4
        }
        for (var i = 0; i < 31; i += 1) {
            ring.push_back(i)
            sum += ring.pop_back()
        }
        if (sum != size * 137 + 465 || ring.size() != size as usize) return 5
    }
    // An intervening update or a different receiver can change the
    // number of slots needed even though the two ends appear to match.
    val src = deque<int>()
    val dst = deque<int>()
    for (var i = 0; i < 129; i += 1) src.push_back(i)
    var total = 0
    for (var i = 0; i < 129; i += 1) {
        dst.push_front(i)
        total += src.pop_back()
    }
    if (!src.empty() || dst.size() != 129 || total != 8256) return 6
    for (var i = 0; i < 127; i += 1) {
        dst.push_back(i)
        if (i % 2 == 0) dst.push_back(i)
        discard dst.pop_front()
    }
    if (dst.size() != 193 || dst.back() != 126) return 7
    return 0
}
""")

    run(r"""
import std.collections

fun main(): int {
    val m = map<int, int>()
    for (var n = 1; n <= 513; n = (n == 66 ? 513 : n + 1)) {
        for (var i = 0; i < n; i += 1) {
            val k = (i * 67) % n - n / 2
            if (!m.put(k, i) || m.put(k, k)) return 1
        }
        var lo = -(n / 2)
        var hi = lo + n - 1
        for (var step = 0; step < n; step += 1) {
            if (m.contains(lo - 1) || m.contains(hi + 1) || !m.contains(lo) || !m.contains(hi)) return 2
            val it = m.iterator()
            var expected = lo
            while (it.has_next()) {
                val entry = it.next()
                if (entry.first != expected || entry.second != m[expected] || m.lower_bound(expected) != (expected - lo) as usize) return 3
                expected += 1
            }
            if (expected != hi + 1) return 4
            if ((step & 1) == 0) {
                if (!m.remove(lo)) return 5
                lo += 1
            } else {
                if (!m.remove(hi)) return 6
                hi -= 1
            }
        }
        if (!m.empty() || m.iterator().has_next()) return 7
        discard m.put(int.min_value, 1)
        discard m.put(int.max_value, 2)
        val minimum = int.min_value
        val maximum = int.max_value
        if (m[minimum] != 1 || m[maximum] != 2 || m.contains(0)) return 8
        m.clear()
    }
    // Alternate ends across rotations, remove a middle key, then reuse the storage.
    val u = map<uint64, int>()
    u.reserve(1024)
    for (var i = 0; i < 320; i += 1) {
        if (!u.put((320 - i) as uint64, -i) || !u.put((321 + i) as uint64, i)) return 11
    }
    val bottom = 0 as uint64
    val top = uint64.max_value
    if (u.contains(bottom) || u.contains(top) || !u.put(top, 17) || !u.put(bottom, 13)) return 12
    val mid = 320 as uint64
    if (!u.remove(mid) || u.contains(mid) || u.put(top, 19) || u[top] != 19 || u[bottom] != 13) return 13
    if (!u.remove(top) || !u.remove(bottom) || u.contains(top) || u.contains(bottom)) return 14
    if (u.iterator().next().first != 1 || u.entry_at(u.size() - 1).first != 640) return 15
    u.clear()
    if (u.iterator().has_next() || !u.put(top, 21) || u.iterator().next().first != top) return 16
    val words = map<string, int>()
    discard words.put("m", 0)
    discard words.put("z", 1)
    discard words.put("a", 2)
    if (!words.remove("m") || words.iterator().next().first != "a") return 9
    if (!words.remove("a") || words.iterator().next().first != "z") return 10
    return 0
}
""")

    run(r"""
import std.collections

fun check_bits(shift: usize): int {
    val bits = bit_set(259)
    bits.set(258)
    for (var i: usize = 0; i < 256; i += 1) bits.set(i)
    if (bits.count() != 257 || !bits.test(258) || bits.test(256)) return 1
    for (var i: usize = 0; i < 256; i += 1) bits.flip((i + shift) & 255)
    if (bits.count() != 1 || !bits.test(258)) return 2
    for (var i: usize = 0; i < 96; i += 1) bits.flip(i)
    for (var i: usize = 0; i < 64; i += 1) bits.reset(i)
    if (bits.count() != 33 || bits.test(63) || !bits.test(64) || !bits.test(95)) return 3
    // Neither a repeated index nor a data-dependent exit visits a whole prefix once.
    for (var i: usize = 0; i < 256; i += 1) bits.flip((i + shift) & 127)
    if (bits.count() != 33) return 4
    for (var i: usize = 0; i < 128; i += 1) {
        if (i == 17) break
        bits.set(i)
    }
    if (bits.count() != 50 || !bits.test(16) || bits.test(17)) return 5
    var seen: usize = 0
    for (var i: usize = 0; i < 256; i += 1) {
        if (bits.test(i)) seen += 1
        bits.reset(i)
    }
    if (seen != 49 || bits.count() != 1) return 6
    for (var i: usize = 0; i < 31; i += 1) bits.set(i)
    if (bits.count() != 32 || bits.test(31)) return 7
    var last: usize = 0
    while (last < 73) {
        bits.flip(last)
        last += 1
    }
    if (last != 73 || bits.count() != 43 || bits.test(30) || !bits.test(31) || !bits.test(72) || bits.test(73)) return 8
    for (var i: usize = 0; i < 65; i += 1) bits.reset(i)
    if (bits.count() != 9 || bits.test(64) || !bits.test(65) || !bits.test(258)) return 9
    return 0
}

fun main(): int {
    for (var i: usize = 0; i < 256; i += 1) {
        val result = check_bits(i)
        if (result != 0) return result
    }
    return 0
}
""")

    # Reload the backing storage after a reserve through a second handle.
    # The edit pair restores the length but must advance the version twice.
    run(r"""
import std.collections

fun replace(data: mut vector<int>, other: mut vector<int>): int {
    var expected: int[33] = {}
    val version = data.version()
    for (var i: usize = 0; i < 513; i += 1) {
        val index = i * 7 % 33
        if (i % 41 == 17) {
            other.reserve(other.capacity() + 3)
            other[index] = -1
            expected[index] = -1
        }
        val old = data.swap_remove(index)
        data.push_back(i as int)
        if (old != expected[index]) return 1
        expected[index] = expected[32]
        expected[32] = i as int
    }
    if (other.size() != 33 || data.version() != version + 1026) return 2
    for (var i: usize = 0; i < 33; i += 1) if (other[i] != expected[i]) return 3
    return 0
}
fun main(): int {
    val items = vector<int>()
    for (var i = 0; i < 33; i += 1) items.push_back(0)
    return replace(items, items)
}
""")

    run(r"""
import std.collections

fun replace(values: mut vector<uint8>, other: mut vector<uint8>, index: usize, grow: bool): usize {
    val item = values.swap_remove(index)
    val observed = other.size()
    if (grow) other.push_back(99)
    values.push_back(item)
    return observed
}

fun main(): int {
    val a = vector<uint8>()
    val b = vector<uint8>()
    for (var i: usize = 0; i < 32; i += 1) a.push_back(i as uint8)
    val version = a.version()
    if (replace(a, a, 1, false) != 31 || a.size() != 32 || a[1] != 31 || a[31] != 1) return 1
    if (replace(a, b, 31, true) != 0 || a.size() != 32 || b.size() != 1 || b[0] != 99) return 2
    if (replace(a, a, 0, true) != 31 || a.size() != 33 || a[0] != 1) return 3
    if (a[31] != 99 || a[32] != 0 || a.version() != version + 7) return 4
    return 0
}
""")

    run(r"""
import std.collections

fun drain(count: int, descending: bool): int {
    val pairs = map<int, int>()
    val keys = set<int>()
    for (var i = 0; i < count; i += 1) {
        val k = (i * 73) % count - count / 2
        if (!pairs.put(k, k + 13) || !keys.insert(k)) return 1
    }
    for (var i = 0; i < count; i += 1) {
        val k = (descending ? count - 1 - i : i) - count / 2
        val rank: usize = descending ? pairs.size() - 1 : 0
        if (pairs.entry_at(rank).first != k || pairs.lower_bound(k) != rank || keys.at(rank) != k) return 2
        if (pairs[k] != k + 13 || !pairs.remove(k) || !keys.remove(k)) return 3
        if (pairs.remove(k) || keys.remove(k)) return 4
        if ((count - i - 1) as usize != pairs.size() || keys.size() != pairs.size()) return 5
    }
    return 0
}

fun main(): int {
    for (var n = 1; n <= 1024; n *= 2) {
        val lo = drain(n, false)
        if (lo != 0) return lo
        val hi = drain(n, true)
        if (hi != 0) return hi + 5
    }
    val names = map<int, string>()
    for (var i = 0; i < 256; i += 1) discard names.put(i, i % 2 == 0 ? "even" : "odd")
    for (var i = 0; i < 128; i += 1) {
        val right = 255 - i
        if (names[i] == names[right] || !names.remove(right) || !names.remove(i)) return 11
    }
    return names.empty() ? 0 : 12
}
""")

    run(r"""
import std.concurrency.shared
import std.collections
class entity(val id: int)
fun check(keys: usize, width: usize, writers: usize): int {
    val owners = vector<entity>()
    val initial = vector<uint32>()
    val expected = vector<usize>()
    for (var i: usize = 0; i < keys; i += 1) {
        owners.push_back(entity(i as int))
        expected.push_back(0)
    }
    for (var i: usize = 0; i < width; i += 1) initial.push_back((i % keys) as uint32)
    val views = shared_views<entity>(owners, writers, width)
    views.reset(initial)
    for (var i: usize = 0; i < width; i += 1) expected[i % keys] += writers
    for (var pass: usize = 0; pass < 8; pass += 1) {
        val edits: usize = pass == 0 ? 1 : (pass < 4 ? 30 + pass : 1 + width * (pass - 3))
        for (var w: usize = 0; w < writers; w += 1) {
            for (var i: usize = 0; i < edits; i += 1) {
                val target = (w * 7 + i * 19 + pass * 17) % keys
                val slot = i % width
                views.set(w, slot, target)
                views.set(w, slot, target)
                if (views.get(w, slot).id != target as int) return 1
            }
            views.swap(w, 0, width - 1)
        }
        for (var i: usize = 0; i < keys; i += 1) {
            if (views.count(i) != expected[i]) return 2
            expected[i] = 0
        }
        if (pass == 5) views.reset(initial)
        else if (writers == 1 && pass % 2 == 0) {
            if (views.checkpoint() != 1) return 3
        } else views.publish()
        views.publish()
        for (var w: usize = 0; w < writers; w += 1) {
            for (var i: usize = 0; i < width; i += 1) {
                val key = views.index(w, i)
                if (pass == 5 && key != i % keys) return 4
                expected[key] += 1
            }
        }
        for (var i: usize = 0; i < keys; i += 1) {
            if (views.count(i) != expected[i]) return 5
        }
    }
    return 0
}

fun main(): int {
    if (check(63, 130, 1) != 0) return 1
    if (check(128, 1, 1) != 0) return 2
    if (check(2048, 2048, 1) != 0) return 3
    if (check(4096, 4097, 1) != 0) return 4
    if (check(4097, 5101, 1) != 0) return 5
    if (check(258, 301, 3) != 0) return 6
    return 0
}
""")

    run(r"""
import std.collections
import std.text
import std.io

private fun label(i: usize): string {
    if (i == 0) return ""
    if (i % 3 == 0) return format("编号-", i)
    return format("common-prefix-abcdefghijklmnopqrstuvwxyz-", i)
}

fun main(): int {
    val names = vector<string>()
    val table = hash_map<string, int>()
    var expected: int[521] = {}
    for (var i: usize = 0; i < expected.length; i += 1) names.push_back(label(i))
    for (var step: usize = 0; step < 18; step += 1) {
        var count: usize = 0
        for (var i: usize = 0; i < expected.length; i += 1) {
            if ((i + step) % 5 < 2) {
                if (table.remove(label(i)) != (expected[i] != 0)) return 1
                expected[i] = 0
            } else {
                val n = 1 + i as int + 600 * (step as int)
                if (table.put(names[i], n) != (expected[i] == 0)) return 2
                expected[i] = n
                count += 1
            }
        }
        if (table.size() != count) return 3
        for (var i: usize = 0; i < expected.length; i += 1) {
            var x = -1
            var y = -1
            val name = names[i]
            val target = expected[i]
            val found = table.try_get(name, x)
            val same = table.try_get(label(i), y)
            if (found != same || found != (target != 0)) return 4
            if (x != y || x != (found ? target : -1)) return 5
        }
    }
    table.clear()
    var original = 67
    if (table.try_get("", original) || original != 67) return 6
    // Fill to a growth boundary, remove keys away from the tail, and
    // rebuild with tombstones before the next round of insertions.
    for (var round: usize = 0; round < 4; round += 1) {
        for (var i: usize = 0; i < 384; i += 1) {
            if (table.get_or_put(label(i)) { i as int } != i as int) return 7
        }
        for (var i: usize = 0; i < 384; i += 3) if (!table.remove(label(i))) return 8
        table.reserve(round == 2 ? 4096 : 384)
        for (var i: usize = 0; i < 384; i += 1) {
            val key = label(i)
            if (table.contains(key) != (i % 3 != 0)) return 9
            if (table.put(key, i as int) != (i % 3 == 0)) return 10
            if (table[key] != i as int) return 11
        }
        if (table.size() != 384) return 12
        table.clear()
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.text
import std.utility

enum factory_error { failed }

private val data = hash_map<string, int>()
private val numbers = hash_map<int,int>()
private val table = hash_map<string, int>()

fun main(): int {
    val first = data.get_or_put("m") {
        discard data.put("x", 1)
        discard data.put("p", 2)
        discard data.put("n", 3)
        4
    }
    if (first != 4 || data.size() != 4 || data["m"] != 4) return 1
    if (data.get_or_put("m") { throw factory_error.failed } != 4) return 2
    val other = data.get_or_put("o") {
        data.reserve(256)
        5
    }
    if (other != 5 || data["o"] != 5 || data["p"] != 2) return 3
    val repeated = data.get_or_put("a") {
        discard data.get_or_put("a") { 10 }
        11
    }
    if (repeated != 11 || data["a"] != 11 || data.size() != 6) return 4
    try {
        discard data.get_or_put("b") {
            discard data.remove("o")
            throw factory_error.failed
        }
        return 5
    } catch (factory_error.failed) {}
    if (data.size() != 5 || data.contains("b") || data.contains("o")) return 6
    discard data.get_or_put("k") {
        data.clear()
        discard data.put("", 7)
        discard data.put("世界", 8)
        9
    }
    if (data.size() != 3 || data["k"] != 9 || data[""] != 7) return 7

    for (var i = 0; i < 1000; i += 1) {
        val k = (i * 593) % 1000
        val value = numbers.get_or_put(k) { k + 1 }
        if (value != k + 1) return 8
    }
    for (var i = 0; i < 1000; i += 1) {
        if (numbers[i] != i + 1) return 9
    }
    discard numbers.get_or_put(-1) {
        discard numbers.remove(0)
        discard numbers.put(-7, 1)
        -2
    }
    if (numbers.size() != 1001 || numbers[-7] != 1 || numbers[-1] != -2) return 10
    val lists = hash_map<string,vector<int>>()
    lists.get_or_put("key") { vector<int>() }.push_back(42)
    if (lists.get_or_put("key") { throw factory_error.failed }[0] != 42) return 11

    table.reserve(9)
    table["a"] = 1
    table["b"] = 2
    table["c"] = 3
    discard table.remove("b")
    discard table.get_or_put("d") {
        table.reserve(9)
        4
    }
    if (table["d"] != 4 || table["a"] != 1 || table["c"] != 3) return 12
    discard table.get_or_put("z") {
        table.reserve(8192)
        26
    }
    if (table.size() != 4 || table["z"] != 26) return 13
    return 0
}
""")

    run(r"""
import std.collections
import std.text
import std.utility

enum factory_error { failed }

private val data = map<string, int>()
private val numbers = map<int,int>()

fun main(): int {
    val first = data.get_or_put("m") {
        discard data.put("x", 1)
        discard data.put("p", 2)
        discard data.put("n", 3)
        4
    }
    if (first != 4 || data.size() != 4 || data["m"] != 4) return 1
    if (data.get_or_put("m") { throw factory_error.failed } != 4) return 2
    val other = data.get_or_put("o") {
        data.reserve(256)
        5
    }
    if (other != 5 || data.entry_at(2).first != "o" || data.lower_bound("p") != 3) return 3
    val repeated = data.get_or_put("a") {
        discard data.get_or_put("a") { 10 }
        11
    }
    if (repeated != 11 || data["a"] != 11 || data.size() != 6) return 4
    try {
        discard data.get_or_put("b") {
            discard data.remove("o")
            throw factory_error.failed
        }
        return 5
    } catch (factory_error.failed) {}
    if (data.size() != 5 || data.contains("b") || data.contains("o")) return 6
    discard data.get_or_put("k") {
        data.clear()
        discard data.put("", 7)
        discard data.put("世界", 8)
        9
    }
    if (data.size() != 3 || data.lower_bound("k") != 1 || data.entry_at(1).second != 9) return 7

    for (var i = 0; i < 1000; i += 1) {
        val k = (i * 593) % 1000
        val value = numbers.get_or_put(k) { k + 1 }
        if (value != k + 1) return 8
    }
    for (var i = 0; i < 1000; i += 1) {
        if (numbers.lower_bound(i) != i as usize || numbers.entry_at(i as usize).second != i + 1) return 9
    }
    discard numbers.get_or_put(-1) {
        discard numbers.remove(0)
        discard numbers.put(-7, 1)
        -2
    }
    if (numbers.size() != 1001 || numbers.entry_at(1).first != -1 || numbers[-1] != -2) return 10
    val lists = map<string,vector<int>>()
    lists.get_or_put("key") { vector<int>() }.push_back(42)
    if (lists.get_or_put("key") { throw factory_error.failed }[0] != 42) return 11
    return 0
}
""")

    run(r"""
import std.collections

private fun answers(v: vector<int>, needle: int, miss: bool): bool {
    if (v.none { it == needle } != miss) return false
    if (v.all { needle != it } != miss) return false
    return v.any { needle == it } != miss
}

private fun search(v: vector<int>, index: usize): int {
    val x = v[index]
    val all = v.all { it != x } ? 1 : 0
    val none = v.none { it == x } ? 2 : 0
    val any = v.any { it == x } ? 4 : 0
    val absent = v.none { x + 1 == it } ? 8 : 0
    val different = v.all { x + 1 != it } ? 16 : 0
    return all + none + any + absent + different
}

fun main(): int {
    val v = vector<int>()
    if (!answers(v, 1, true)) return 1
    for (var i = 0; i < 131; i += 1) {
        v.push_back(3 * i - 201)
        for (var j: usize = 0; j < v.size(); j += 1) {
            if (search(v, j) != 28) return 2
            if (!answers(v, v[j], false) || !answers(v, v[j] - 1, true)) return 3
            if ((v.find { it <= v[j] } ?: 0) != -201) return 4
        }
    }
    var calls = 0
    if (v.none { calls += 1; it == -195 } || calls != 3) return 5
    calls = 0
    if (v.all { calls += 1; it < -165 } || calls != 13) return 6
    return 0
}
""")

    run(r"""
import std.collections
import std.io
import std.text

private fun label(n: int): string = format("树\0", n, "-same-ending")

fun main(): int {
    val keys = vector<string>()
    val items = hash_map<string, int>()
    for (var i = 0; i < 129; i += 1) {
        val k = label(i)
        if (!items.put(k, i)) return 1
        keys.push_back(k)
    }
    for (var i = 0; i < 129; i += 2) if (!items.remove(label(i))) return 2
    for (var i = 0; i < 129; i += 4) if (!items.put(label(i), i + 1000)) return 3
    for (var i = 0; i < 129; i += 1) {
        val key = keys[i as usize]
        val exists = i % 4 != 2
        val wanted = i % 4 == 0 ? i + 1000 : exists ? i : -1
        var out = -1
        if (items.try_get(key, out) != exists || out != wanted) return 4
        out = -1
        if (items.try_get(label(i), out) != exists || out != wanted) return 5
        if (items.try_get(key + "\0", out) || out != wanted) return 6
        if (items.try_get("树", out) || out != wanted) return 7
    }
    items.clear()
    var value = 71
    if (items.try_get(label(11), value) || value != 71) return 8
    items.reserve(16)
    if (items.try_get(label(11), value) || value != 71) return 9
    val large = "x".repeat(8192)
    if (!items.put(large, 2) || !items.remove(large)) return 10
    if (items.try_get(large, value) || value != 71) return 11
    if (!items.put(large, 8) || !items.try_get(large, value) || value != 8) return 12
    return 0
}
""")
