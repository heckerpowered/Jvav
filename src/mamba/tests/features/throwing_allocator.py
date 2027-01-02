"""Check the allocation policy and recovery after failed container mutations."""


def verify(run, reject):
    imports = """
import std.collections
import std.memory.allocator
"""
    run(imports + """
fun append<A>(v: mut vector<int, A>) { v.push_back(42) }
fun main(): int {
    val pool = throwing_allocator<int>()
    if (pool.allocate(0) != null) return 1
    val p = pool.allocate(2)
    p[1] = 7
    if (p[1] != 7) return 2
    pool.deallocate(p, 2)
    val normal = vector<int>()
    val v = vector<int, throwing_allocator<int>>()
    if (!noexcept(append(normal)) || noexcept(append(v)) || !noexcept(v.clear())) return 3
    append(v)
    val cursor = v.iterator()
    val capacity = v.capacity()
    try { v.reserve(usize.max_value); return 4 } catch (allocation_error.size_overflow) {}
    try { v.reserve(usize.max_value / sizeof(int)); return 5 } catch (allocation_error.out_of_memory) {}
    if (v.size() != 1 || v.capacity() != capacity || cursor.next() != 42) return 6
    append(v)
    val ring = deque<int, throwing_allocator<int>>()
    try { ring.reserve(usize.max_value); return 7 } catch (allocation_error.size_overflow) {}
    ring.push_front(1)
    val table = hash_map<int, int, throwing_allocator<map_entry<int, int>>>()
    try { table.reserve(usize.max_value / sizeof(usize)); return 8 } catch (allocation_error.size_overflow) {}
    table[1] = 5
    return table[1] + v[1] + ring.front() - 48
}
""")
    reject(imports + """
fun wrong() {
    val p = throwing_allocator<int>().allocate(1)
    p[1] = 1
}
""", "outside the accessible range")
    reject(imports + """
fun maybe(n: usize): int* {
    val p = allocator<int>().try_allocate(n)
    if (n == 0) throw allocation_error.size_overflow
    return p
}
fun wrong() { val p = maybe(1); p[0] = 1 }
""", "within bounds")

    # Independent entry and bucket allocators make either allocation fail on demand.
    fault = imports + """
enum fault { denied }
var blocked = 0
var live = 0
struct pool<T>(val id: int) {
    fun allocate(n: usize): T* {
        if (blocked == this.id) throw fault.denied
        val p = allocator<T>().allocate(n)
        live += 1
        return p
    }
    unsafe noexcept fun deallocate(p: T*, n: usize) {
        live -= 1
        unsafe { allocator<T>().deallocate(p, n) }
    }
}
fun main(): int {
    val result = exercise()
    if (result != 0) return result
    if (live != 0) return 99
    return 0
}
"""
    run(fault + """
var drops = 0
struct unique {
    val id: int
    unique(id: int) { this.id = id }
    unique(view other: unique) = delete
    unique(move other: unique) { this.id = other.id }
    ~unique() { drops += 1 }
}
fun exercise(): int {
    val v = vector<unique, pool<unique>>(pool<unique>(1))
    v.push_back(unique(4))
    val revision = v.version()
    blocked = 1
    try { v.insert(0, unique(7)); return 1 } catch (fault.denied) {}
    if (drops != 1 || v.version() != revision || v.size() != 1 || v[0].id != 4) return 2
    blocked = 0
    v.push_back(unique(5))
    v.clear()
    if (drops != 3) return 3
    val ring = deque<int, pool<int>>(pool<int>(1))
    ring.push_back(1)
    ring.push_back(2)
    discard ring.pop_front()
    ring.push_back(3)
    val cursor = ring.iterator()
    val links = list<int, pool<list_node<int>>>(pool<list_node<int>>(1))
    links.push_back(5)
    val start = links.iterator()
    blocked = 1
    try { ring.push_front(4); return 4 } catch (fault.denied) {}
    try { links.insert(0, 3); return 5 } catch (fault.denied) {}
    if (cursor.next() != 2 || cursor.next() != 3 || start.next() != 5) return 6
    blocked = 0
    ring.push_front(1)
    links.push_back(6)
    return ring.front() + ring.back() + links.front() + links.back() - 15
}
""")
    run(fault + """
fun exercise(): int {
    val m = hash_map<int, int, pool<map_entry<int, int>>, pool<usize>>(pool<map_entry<int, int>>(1), pool<usize>(2))
    blocked = 1
    try { m[1] = 10; return 1 } catch (fault.denied) {}
    if (!m.empty() || live != 0) return 2
    blocked = 0
    for (var i = 0; i < 6; i += 1) m[i] = 10 + i
    discard m.remove(2)
    val cursor = m.iterator()
    for (var id = 1; id <= 2; id += 1) {
        blocked = id
        try { m.reserve(64); return 3 } catch (fault.denied) {}
        if (live != 2 || m.size() != 5 || m.contains(2) || m[4] != 14 || !cursor.has_next()) return 4
    }
    blocked = 0
    m[2] = 12
    blocked = 2
    try { m[6] = 16; return 5 } catch (fault.denied) {}
    if (m.size() != 6 || m.contains(6) || m[5] != 15) return 6
    blocked = 0
    m[6] = 16
    m.reserve(64)
    for (var i = 0; i <= 6; i += 1) if (m[i] != i + 10) return 7
    return 0
}
""")
    run(fault + """
fun exercise(): int {
    val table = hash_map<string, int, pool<map_entry<string, int>>, pool<usize>>(pool<map_entry<string, int>>(1), pool<usize>(2))
    table.reserve(1)
    blocked = 1
    if (!table.put("", 1) || table.put("", 2)) return 1
    val it = table.iterator()
    try { discard table.put("next", 3); return 2 } catch (fault.denied) {}
    if (!it.has_next() || table.size() != 1 || table[""] != 2 || table.contains("next")) return 3
    blocked = 0
    if (!table.put("next", 4) || !table.remove("")) return 4
    if (table.put("next", 5) || table.size() != 1 || table["next"] != 5) return 5
    if (!table.put("", 6) || table.size() != 2 || table[""] != 6) return 6
    blocked = 2
    try { table.reserve(128); return 7 } catch (fault.denied) {}
    if (table.size() != 2 || table["next"] != 5 || table[""] != 6) return 8
    blocked = 0
    table.clear()
    table.reserve(0)
    if (!table.put("next", 9) || table["next"] != 9) return 9
    return 0
}
""")
    run(fault + """
fun exercise(): int {
    val ordered = map<int, int, pool<tree_node<int, int>>>(pool<tree_node<int, int>>(1))
    val flat = flat_set<int, pool<map_entry<int, bool>>>(pool<map_entry<int, bool>>(1))
    ordered[3] = 42
    discard flat.insert(3)
    blocked = 1
    try { ordered[1] = 9; return 1 } catch (fault.denied) {}
    try { discard flat.insert(1); return 2 } catch (fault.denied) {}
    if (ordered.size() != 1 || ordered[3] != 42 || flat.size() != 1 || !flat.contains(3)) return 3
    try { discard basic_bit_set<pool<uint32>>(64, pool<uint32>(1)); return 4 } catch (fault.denied) {}
    blocked = 0
    ordered[1] = 9
    if (!flat.insert(1) || flat.lower_bound(3) != 1 || ordered.lower_bound(3) != 1) return 5
    return 0
}
""")
    run(fault + """
struct key(val number: int) {
    view fun hash_code(): usize {
        if (blocked == 3 && this.number == 2) throw fault.denied
        return 0
    }
    operator ==(view a: key, view b: key): bool = a.number == b.number
    operator <(view a: key, view b: key): bool {
        if (blocked == 3) throw fault.denied
        return a.number < b.number
    }
}
fun exercise(): int {
    val keys = hash_set<key, pool<map_entry<key, bool>>, pool<usize>>(pool<map_entry<key, bool>>(1), pool<usize>(2))
    val heap = priority_queue<key, pool<key>>(pool<key>(1))
    for (var i = 0; i < 6; i += 1) {
        discard keys.insert(key(i))
        heap.push(key(i))
    }
    blocked = 3
    try { keys.reserve(100); return 1 } catch (fault.denied) {}
    try { heap.push(key(10)); return 2 } catch (fault.denied) {}
    try { discard heap.pop(); return 3 } catch (fault.denied) {}
    if (live != 3 || keys.size() != 6 || heap.size() != 6) return 4
    blocked = 0
    for (var i = 5; i >= 0; i -= 1) {
        if (!keys.contains(key(i)) || heap.pop().number != i) return 5
    }
    return 0
}
""")
    run(fault + """
fun exercise(): int {
    val fifo = queue<int, pool<int>>(pool<int>(1))
    val lifo = stack<int, pool<int>>(pool<int>(1))
    val heap = priority_queue<int, pool<int>>(pool<int>(1))
    fifo.push(2)
    lifo.push(2)
    heap.push(2)
    blocked = 1
    try { fifo.push(3); return 1 } catch (fault.denied) {}
    try { lifo.push(3); return 2 } catch (fault.denied) {}
    try { heap.push(3); return 3 } catch (fault.denied) {}
    if (fifo.size() != 1 || lifo.size() != 1 || heap.size() != 1) return 4
    blocked = 0
    fifo.push(3)
    lifo.push(3)
    heap.push(3)
    if (fifo.pop() != 2 || lifo.pop() != 3 || heap.pop() != 3) return 5
    if (fifo.pop() != 3 || lifo.pop() != 2 || heap.pop() != 2) return 6
    return 0
}
""")
