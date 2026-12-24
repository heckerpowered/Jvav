"""Indexed mutation, stable key ordering and sorted multiset operations."""


def verify(run, reject):
    run("""
import std.algorithm
import std.collections
import std.collections.sequence
fun main(): int {
    val v = range(0, 10).map { (7 * it + 1) % 5 }.to_vector()
    sort(v)
    if (v[0] != 0 || v[9] != 4 || lower_bound(v, 2) != 4 || upper_bound(v, 2) != 6) return 1
    if (!binary_search(v, 4) || binary_search(v, 7)) return 2
    reverse(v)
    if (v[0] != 4 || v[9] != 0) return 3
    rotate(v, 12)
    if (v[0] != 3 || v[9] != 4) return 4
    discard shuffle(v, 42)
    partial_sort(v, 3)
    if (v[0] != 0 || v[1] != 0 || v[2] != 1) return 5
    stable_sort(v)
    for (var i: usize = 0; i < 10; i += 1) if (v[i] != (i / 2) as int) return 6
    val a = range(1, 6).to_vector()
    sort_by(a) { it % 2 }
    if (a[0] != 2 || a[1] != 4 || a[2] != 1 || a[4] != 5) return 7
    sort(a)
    if (!next_permutation(a) || a[4] != 4 || !prev_permutation(a) || a[4] != 5) return 8
    if (prev_permutation(a) || a[0] != 5 || next_permutation(a) || a[0] != 1) return 9
    return 0
}
""")
    run("""
import std.algorithm
import std.collections
import std.collections.sequence
noalloc fun check(items: mut vector<int>): int {
    sort(items)
    reverse(items)
    sort(items)
    if (lower_bound(items, 3) != 2 || upper_bound(items, 4) != 4) return 1
    if (!next_permutation(items) || !prev_permutation(items)) return 2
    return 0
}
fun main(): int {
    val empty = vector<int>()
    sort(empty)
    stable_sort(empty)
    partial_sort(empty, 5)
    rotate(empty, 1)
    if (next_permutation(empty) || prev_permutation(empty) || binary_search(empty, 3)) return 1
    if (unique(empty) != 0 || remove_if(empty) { it == 0 } != 0) return 2
    val a = range(1, 5).to_vector()
    if (check(a) != 0) return 3
    val x = range(0, 3).map { it / 2 }.to_vector()
    var n = 1
    while (next_permutation(x)) n += 1
    if (n != 3 || x[0] != 0 || x[2] != 1) return 4
    val b = range(1, 4).to_vector()
    val c = range(1, 4).to_vector()
    val seed = shuffle(b, 0)
    if (shuffle(c, 1) != seed || c[0] != b[0] || c[1] != b[1]) return 5
    return 0
}
""")
    run("""
import std.algorithm
import std.collections
import std.collections.sequence
var calls = 0
fun key(n: int): int {
    calls += 1
    return n % 4
}
fun main(): int {
    for (var n = 0; n < 37; n += 1) {
        val items = range(0, n).map { (it * 73 + 5) % 11 }.to_vector()
        val full = items.as_sequence().to_vector()
        sort(full)
        stable_sort(items)
        for (var i: usize = 0; i<items.size(); i += 1) {
            if (full[i] != items[i] || (i > 0 && items[i - 1]>items[i])) return 1
        }
        for (var k: usize = 0; k <= items.size() + 1; k += 1) {
            val xs = items.as_sequence().reversed().to_vector()
            partial_sort(xs, k)
            for (var j: usize = 0; j<k && j<items.size(); j += 1) if (xs[j] != items[j]) return 2
        }
    }
    val values = range(0, 31).to_vector()
    sort_by(values) { key(it) }
    if (calls != 31) return 3
    for (var i: usize = 1; i<values.size(); i += 1) {
        val a = values[i - 1]
        val b = values[i]
        if (a % 4>b % 4 || (a % 4 == b % 4 && a>b)) return 4
    }
    return 0
}
""")
    run("""
import std.algorithm
import std.collections
fun main(): int {
    var xs: int[4] = {4, 1, 3, 2}
    sort(xs)
    if (xs[0] != 1 || xs[3] != 4) return 1
    val d = deque<int>()
    d.push_back(2)
    d.push_back(1)
    sort(d)
    if (d[0] != 1) return 2
    return 0
}
""")
    run("""
import std.memory
import std.algorithm
import std.collections
fun main(): int {
    var xs: int[4] = {4, 1, 3, 2}
    var s = span<int>(xs)
    sort(s)
    if (xs[0] != 1 || xs[3] != 4) return 1
    val d = deque<int>()
    d.push_back(2)
    d.push_back(1)
    sort(d)
    if (d[0] != 1) return 2
    return 0
}
""")
    run("""
import std.algorithm
import std.collections
import std.collections.sequence
fun main(): int {
    val x = range(0, 8).to_vector()
    if (find(x, 9) != 8 || find(x, 3) != 3) return 1
    if (find_if(x) { it > 4 } != 5 || count_if(x) { it % 2 == 0 } != 4) return 2
    val y = transform(x) { it * 2 }
    if (y[4] != 8 || y.size() != 8) return 3
    if (partition(x) { it % 2 == 1 } != 4 || x[2] != 5) return 4
    if (remove_if(x) { it % 2 == 0 } != 4 || x.size() != 4 || x[3] != 7) return 5
    fill(y, 10)
    if (unique(y) != 7 || y[0] != 10) return 6
    copy(x, y)
    if (x.size() != 4 || y.size() != 5 || y[1] != 1) return 7
    move(x, y)
    if (x.size() != 0 || y.size() != 9 || y[5] != 1 || y[8] != 7) return 8
    return 0
}
""")
    run("""
import std.algorithm
import std.collections
import std.collections.sequence
fun main(): int {
    val x = range(0, 6).map { it / 2 }.to_vector()
    val y = range(1, 5).to_vector()
    if (merge(x, y).as_sequence().join_to_string("") != "0011122234") return 1
    if (set_union(x, y).as_sequence().join_to_string("") != "00112234") return 2
    if (set_difference(x, y).as_sequence().join_to_string("") != "0012") return 3
    if (set_intersection(x, y).as_sequence().join_to_string("") != "12") return 4
    if (set_symmetric_difference(x, y).as_sequence().join_to_string("") != "001234") return 5
    return 0
}
""")
    run("""
import std.algorithm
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
    val source = vector<Unique>()
    val target = vector<Unique>()
    for (var i = 0; i < 16; i += 1) source.push_back(Unique(16 - i))
    sort(source)
    move(source, target)
    if (!source.empty() || target[0].value != 1 || target[15].value != 16) return 1
    return 0
}
fun main(): int {
    val status = consume()
    if (status != 0) return status
    return drops - 16
}
""")
