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

    run(r"""
import std.algorithm
import std.collections
import std.math.random
var calls = 0
fun key(value: int): int {
    calls += 1
    return (value * 37 % 17 - 8) * 1024
}
fun main(): int {
    var state: uint32 = 43
    for (var length = 0; length <= 513; length += 1) {
        val words = vector<int>()
        val reference = vector<int>()
        val prefix = vector<int>()
        for (var i = 0; i < length; i += 1) {
            state = xorshift32(state)
            var value = state as int
            if (length % 4 == 0) value = (i & 3) - 1
            if (length % 4 == 1) value = i < length / 2 ? i : length - i
            if (length % 4 == 2) value = i < length - 1 ? 5 : -1
            words.push_back(value)
            reference.push_back(value)
            prefix.push_back(value)
        }
        val k = length as usize / 3
        sort(words)
        stable_sort(reference)
        partial_sort(prefix, k)
        for (var j: usize = 0; j < words.size(); j += 1) {
            if (j != 0 && words[j] < words[j - 1]) return 1
            if (words[j] != reference[j] || (j < k && prefix[j] != words[j])) return 2
        }
    }
    val ids = vector<int>()
    for (var i = 0; i < 2048; i += 1) ids.push_back(i)
    sort_by(ids) { key(it) }
    if (calls != 2048) return 3
    for (var i: usize = 1; i < ids.size(); i += 1) {
        val a = ids[i - 1]
        val b = ids[i]
        if (key(a) > key(b) || (key(a) == key(b) && a >= b)) return 4
    }
    return 0
}
""")
    run(r"""
import std.algorithm
import std.collections
fun main(): int {
    val signed = vector<int64>()
    val positive = vector<uint64>()
    for (var i = 0; i < 80; i += 1) {
        signed.push_back(i % 2 == 0 ? int64.min_value : int64.max_value)
        positive.push_back(i % 2 == 0 ? uint64.max_value : 0 as uint64)
    }
    stable_sort(signed)
    stable_sort(positive)
    if (signed[39] != int64.min_value || signed[40] != int64.max_value) return 1
    if (positive[39] != 0 || positive[40] != uint64.max_value) return 2
    return 0
}
""")

    run("""
import std.algorithm
import std.collections
fun main(): int {
    val x = vector<int>()
    val output = vector<int>()
    output.reserve(3)
    output.push_back(-1)
    for (var n: usize = 0; n <= 98; n += 1) {
        if (is_sorted_until(x) != n || find(x, -2) != n) return 1
        if (lower_bound(x, -1) != 0 || upper_bound(x, 100) != n) return 2
        for (var j: usize = 0; j < n; j += 1) {
            val value = x[j]
            if (find(x, value) != j - (j % 3) || lower_bound(x, value) != find(x, value)) return 3
            val past = j - j % 3 + 3
            if (upper_bound(x, value) != (past < n ? past : n)) return 4
            x[j] = -2
            if (find(x, -2) != j) return 5
            if (is_sorted_until(x) != (j == 0 ? n : j)) return 6
            x[j] = value
        }
        x.push_back((n / 3) as int)
    }
    val previous = output.version()
    copy(x, output)
    if (output[0] != -1 || output.size() != 100 || output.capacity() != 192) return 7
    if (output.version() != previous + x.size()) return 8
    for (var i: usize = 0; i < x.size(); i += 1) if (output[i + 1] != x[i]) return 9
    val mapped = transform(x) { it ^ 42 }
    if (mapped.size() != x.size() || mapped.version() != x.size()) return 10
    for (var i: usize = 0; i < x.size(); i += 1) if (mapped[i] != (x[i] ^ 42)) return 11
    return 0
}
""")

    run("""
import std.algorithm
import std.collections
val values = vector<int>()
fun change(item: int): int {
    if (item == 7) {
        values.reserve(64)
        values[1] = 8
    }
    return item + 1
}
fun main(): int {
    values.push_back(7)
    values.push_back(10)
    val mapped = transform(values) { change(it) }
    if (mapped.size() != 2 || mapped[0] != 8 || mapped[1] != 9) return 1
    val strings = vector<string>()
    val suffix = vector<string>()
    suffix.push_back("a")
    suffix.push_back("b")
    copy(suffix, strings)
    suffix.clear()
    val fractions = transform(mapped) { it as double / 2.0 }
    return strings[1] == "b" && fractions[1] == 4.5 ? 0 : 2
}
""")

    run("""
import std.collections
import std.algorithm
var change_at = 31
fun changed_bound(change: int): int {
    var limit = 512
    var updates = 0
    for (var i = 0; i < 256; i += 1) {
        if (i == limit) {
            updates += 1
            limit += 16
        }
        if (i == change) limit = i + 1
    }
    return updates
}
fun main(): int {
    if (changed_bound(change_at) != 14 || changed_bound(change_at + 224) != 0) return 1
    val values = vector<int>()
    values.reserve(257)
    for (var i = 0; i < 257; i += 1) values.push_back(i)
    if (values.version() != 257 || values.capacity() != 257) return 2
    for (var i = 257; i < 514; i += 1) values.push_back(i)
    if (values.capacity() != 514 || values.version() != 514) return 3
    for (var i: usize = 0; i < 514; i += 1) if (values[i] != i as int) return 4
    if (values.swap_remove(0) != 0 || values[0] != 513 || values.swap_remove(512) != 512) return 5
    if (values.size() != 512 || values.version() != 516) return 6
    values.swap_at(0, 0)
    reverse(values)
    if (values[511] != 513 || values[0] != 511) return 7
    rotate(values, 511)
    if (values[0] != 513 || values[1] != 511) return 8
    fill(values, 7)
    for (item in values) if (item != 7) return 9
    return values.version() == 516 ? 0 : 10
}
""")

    run(r"""
import std.algorithm
import std.collections

fun main(): int {
    val values = vector<int>()
    val positions = flat_map<int, int>()
    for (var n = 0; n <= 65; n += 1) {
        for (var key = -3; key <= 2 * n; key += 1) {
            var lo: usize = 0
            var hi: usize = 0
            var rank: usize = 0
            for (var i = 0; i < n; i += 1) {
                val item = 2 * (i / 3) - 2
                if (item < key) lo += 1
                if (item <= key) hi += 1
                if (2 * i - 2 < key) rank += 1
            }
            if (lower_bound(values, key) != lo || upper_bound(values, key) != hi) return 1
            if (binary_search(values, key) != (lo < hi)) return 2
            if (positions.lower_bound(key) != rank) return 3
            val present = key >= -2 && key % 2 == 0 && rank < n as usize
            if (positions.contains(key) != present || positions.get(key).has_value != present) return 4
            if (present && positions[key] != (key + 2) / 2) return 5
        }
        values.push_back(2 * (n / 3) - 2)
        discard positions.put(2 * n - 2, n)
    }
    return 0
}
""")
