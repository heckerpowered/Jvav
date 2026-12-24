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
