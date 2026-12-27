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
    val doubled = fifo.map { it * 2 }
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
