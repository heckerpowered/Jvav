"""Whole-loop field bounds and paths that must retain the guard."""


def verify(run, reject):
    bucket = """
class bucket() {
    var position = 0
    var end = 0
    var faults = 0
    fun prepare(n: int) {
        if (n <= this.end) return
        this.end = n
    }
    fun size(): int = this.position
    fun take() {
        if (this.size() >= this.end) this.faults += 1
        this.position += 1
    }
}
fun reset(b: mut bucket) { b.end = 0 }
"""
    run(bucket + """
fun select(n: int): int {
    val b = bucket()
    b.prepare(n)
    for (var i = 0; i < n; i += 1) {
        if ((i & 1) == 0) b.take()
    }
    return b.size() + b.faults * 100
}
fun main(): int {
    if (select(0) != 0 || select(9) != 5 || select(-1) != 0) return 1
    val b = bucket()
    b.take()
    return b.faults - 1
}
""")
    use = """
fun count(n: int): int {
    val b = bucket()
    b.prepare(n)
    for (var i = 0; i < n; i += 1) { b.take() }
    return b.faults
}
fun main(): int = count(5)
"""
    for before, after, faults in [
        ("b.prepare(n)", "b.prepare(n - 1)", 1),
        ("b.prepare(n)", "b.prepare(n); val alias = b; alias.end = 0", 5),
        ("b.prepare(n)", "b.prepare(n); reset(b)", 5),
        ("b.take()", "b.take(); b.take()", 5),
        ("b.take()", "for (var k = 0; k < 2; k += 1) b.take()", 5),
        ("b.take()", "b.take(); b.end = 0", 4),
    ]:
        run(bucket + use.replace(before, after), faults)
    for before, after, faults in [
        ("position = 0", "position = 1", 1),
        ("position += 1", "position += 2", 2),
        ("n <= this.end", "n > this.end", 5),
        ("this.end = n", "this.end = n - 1", 1),
        ("= this.position", "{ if (this.position == 2) return 5; return this.position }", 1),
        ("this.position += 1", "this.position += 1; this.end = 0", 4),
    ]:
        run(bucket.replace(before, after) + use, faults)
    # An intervening helper must invalidate the earlier field read.
    change = bucket.replace("fun take()", "fun skip() { this.position += 1 }\n    fun take()")
    change = change.replace("        this.position += 1", "        this.skip(); this.position += 1")
    run(change + use, 2)
    run("""
class small() {
    var used: uint8 = 0
    var limit: uint8 = 0
    var misses = 0
    fun prepare(n: uint8) { this.limit = n }
    fun take() {
        if (this.used == this.limit) this.misses += 1
        this.used += 1
    }
}
fun narrow(n: int): int {
    val b = small()
    b.prepare(n as uint8)
    for (var i = 0; i < n; i += 1) b.take()
    return b.misses
}
fun main(): int = narrow(257)
""", 1)
    run("""
import std.collections
class entry(val id: int)
fun fill(n: int): int {
    val values = vector<entry>()
    values.reserve(n as usize)
    for (var i = 0; i < n; i += 1) {
        if ((i & 1) == 0) values.push_back(entry(i))
    }
    if (values.size() != 9 || values[8].id != 16) return 1
    for (var j = 0; j < n; j += 1) values.push_back(entry(j))
    if (values.size() != 26 || values[25].id != 16) return 2
    return 0
}
fun main(): int = fill(17)
""")
    run(bucket + """
fun main(): int {
    val reuse = bucket()
    reuse.prepare(8)
    for (var round = 0; round < 4; round += 1) {
        val fresh = bucket()
        fresh.prepare(8)
        for (var i = 0; i < 8; i += 1) fresh.take()
        if (fresh.faults != 0 || fresh.position != 8) return 1
        for (var i = 0; i < 8; i += 1) reuse.take()
        val short = bucket()
        short.prepare(7)
        for (var i = 0; i < 8; i += 1) short.take()
        if (short.faults != 1) return 2
        val other = bucket()
        other.prepare(8)
        val alias = other
        for (var i = 0; i < 8; i += 1) {
            if (i == round) reset(alias)
            other.take()
        }
        if (other.faults != 8 - round) return 3
    }
    if (reuse.faults != 24 || reuse.position != 32) return 4
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    for (var round = 0; round < 6; round += 1) {
        val a = vector<int>()
        a.reserve(257)
        for (var i = 0; i < 257; i += 1) a.push_back(i + round)
        if (a.version() != 257 || a.capacity() != 257) return 1
        var count = 0
        for (move item in a) {
            if (item != round + count) return 2
            count += 1
            if (count == round * 50 + 7) break
        }
        if (a.size() != (257 - count) as usize || a.version() != 258) return 3
        a.push_back(-42)
        if (a.pop_back() != -42) return 4
        for (item in a) {
            if (item != count + round) return 5
            count += 1
        }
        if (count != 257) return 6
    }
    return 0
}
""")

    run(r"""
import std.collections
import std.memory.allocator

var allocations = 0
var releases = 0
struct Counting {
    noexcept fun allocate(count: usize): int* {
        allocations += 1
        return allocator<int>().allocate(count)
    }
    unsafe noexcept fun deallocate(p: int*, count: usize) {
        releases += 1
        unsafe { allocator<int>().deallocate(p, count) }
    }
}

fun check_custom(): int {
    val items = vector<int, Counting>()
    for (var i = 0; i < 17; i += 1) items.push_back(i)
    if (items.size() != 17 || items.capacity() != 32 || items.version() != 17) return 1
    if (allocations != 6 || releases != 5) return 2
    return 0
}

fun main(): int {
    val fresh = vector<int>()
    for (var i = 0; i < 257; i += 1) fresh.push_back(i * 17)
    if (fresh.capacity() != 512 || fresh.version() != 257) return 1
    for (var i: usize = 0; i < 257; i += 1) if (fresh[i] != (i as int) * 17) return 2

    val observed = vector<usize>()
    for (var i = 0; i < 9; i += 1) observed.push_back(observed.capacity())
    if (observed[0] != 0 || observed[1] != 1 || observed[3] != 4 || observed[8] != 8) return 3

    val partial = vector<int>()
    for (var i = 0; i < 257; i += 1) {
        if (i == 5) break
        partial.push_back(i)
    }
    if (partial.capacity() != 8 || partial.size() != 5) return 4

    val filled = vector<int>()
    filled.reserve(19)
    for (var i = 0; i < 17; i += 1) filled.push_back(i)
    if (filled.capacity() != 19) return 5
    if (check_custom() != 0 || releases != 6) return 6
    return 0
}
""")

    # The address index stays wide, but the stored sum wraps at 32 bits.
    # Include a scalar tail and a nonzero seed in the signed reduction.
    run("""
import std.collections
fun main(): int {
    for (var round = 0; round < 8; round += 1) {
        val offset: int64 = 2147483640 + round
        val items = vector<int>()
        for (var i = 0; i < 257; i += 1) items.push_back((offset + i) as int)
        var sum = int64.max_value - 1
        for (item in items) sum += item
        val wrapped: int64 = 257 - (8 - round)
        val expected = 257 * (offset + 128) - wrapped * 4294967296
        if (sum != int64.max_value - 1 + expected) return 1
        if (items[(8 - round) as usize] != int.min_value) return 2
    }
    return 0
}
""")
