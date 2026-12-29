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

    run("""
import std.algorithm
import std.collections
var reads = 0
fun observed(value: int): bool {
    reads += 1
    return value == 5
}
fun main(): int {
    val values = vector<int>()
    for (var n = 0; n <= 137; n += 1) {
        if (values.any { it < 0 } || !values.none { it == 93 }) return 1
        if (!values.all { it < 41 } || (values.any { it == 40 }) != (n > 40)) return 2
        if (find_if(values) { it == 5 } != (n <= 5 ? n : 5) as usize) return 3
        if (find_if(values) { it == 89 } != n as usize) return 4
        if (n > 0 && !values.any { it == ((n - 1) % 41) }) return 5
        values.push_back(n % 41)
    }
    if (!values.any { observed(it) } || reads != 6) return 6
    return 0
}
""")

    run("""
// Increment wraps in the cursor's width. The top limit is tested
// before consuming, while the bottom limit is tested afterwards.
fun count(start: uint8, top: uint8, bottom: uint8): int {
    var i = start
    var n = 0
    while (i != top) {
        n += 1
        i = (i + 1) as uint8
        if (i == bottom) break
    }
    return n
}
fun stop_reason(start: uint8, top: uint8, bottom: uint8): int {
    var i = start
    var n = 0
    while (i != top) {
        n += 1
        i = (i + 1) as uint8
        if (i == bottom) return -n
    }
    return n
}
fun main(): int {
    for (var s = 0; s <= 255; s += 85) {
        for (var a = 0; a < 256; a += 1) {
            for (var b = 0; b < 256; b += 1) {
                val top = (a + 256 - s) & 255
                val bottom = ((b + 255 - s) & 255) + 1
                val expected = top < bottom ? top : bottom
                if (count(s as uint8, a as uint8, b as uint8) != expected) return 1
                if (stop_reason(s as uint8, a as uint8, b as uint8) != (top < bottom ? top : -bottom)) return 2
            }
        }
    }
    return 0
}
""")

    run(r"""
import std.algorithm
import std.collections

fun main(): int {
    var items: int[5] = {1, 1, 2, 2, 3}
    var count = 0
    do {
        var saved: int[5] = {}
        for (var i = 0; i < 5; i += 1) saved[i] = items[i]
        val inc = next_permutation(items)
        if (prev_permutation(items) != inc) return 1
        if (saved[0] != items[0] || saved[1] != items[1] || saved[2] != items[2] || saved[3] != items[3] || saved[4] != items[4]) return 2
        count += 1
        if (count > 30) return 3
    } while (next_permutation(items))
    if (count != 30 || items[0] != 1 || items[4] != 3) return 4
    val combination = vector<usize>()
    if (next_combination(combination, 3)) return 5
    for (var i: usize = 0; i < 3; i += 1) combination.push_back(i)
    count = 1
    while (next_combination(combination, 9)) {
        if (combination[0] >= combination[1] || combination[1] >= combination[2] || combination[2] >= 9) return 6
        count += 1
        if (count > 84) return 7
    }
    if (count != 84 || combination[0] != 0 || combination[1] != 1 || combination[2] != 2) return 8
    return 0
}
""")

    run(r"""
import std.math.random
import std.memory

constexpr val zero_seed = xorshift32(0)
constexpr val unit_seed = xorshift32(1)

fun main(): int {
    constexpr { assert(zero_seed == 270369 && unit_seed == zero_seed) }
    val seeds: uint32[6] = {0, 1, 2, 3, 0x80000000, 0xffffffff}
    val values = span<view uint32>(seeds)
    for (var j = 0; j < seeds.length; j += 1) {
        val seed = values[j as usize]
        var expected: uint32 = seed == 0 ? 1 : seed
        var state = seed
        for (var i = 0; i < 1024; i += 1) {
            expected ^= expected << 13
            expected ^= expected >> 17
            expected ^= expected << 5
            state = state.xorshift32()
            if (state == 0 || state != expected) return 3
        }
    }
    return 0
}
""")

    run(r"""
import std.math

constexpr val positive = floor_div(-17, 16)
constexpr val negative = ceil_div(17, -16)

fun main(): int {
    constexpr { assert(positive == -2 && negative == -1) }
    for (var x = -128; x <= 127; x += 1) {
        // Compare the specialized constant-divisor path with a direct
        // construction that has no remainder or sign test in common.
        val below = x >= 0 ? x / 7 : -((6 - x) / 7)
        val above = x <= 0 ? x / 7 : (x + 6) / 7
        if (floor_div(x, 7) != below || ceil_div(x, 7) != above) return 11
        if (floor_div(x, -7) != -above || ceil_div(x, -7) != -below) return 12
        if (floor_div(x, 8) != x >> 3 || ceil_div(x, 8) != ((x + 7) >> 3)) return 13
        for (var y = -128; y <= 127; y += 1) {
            if (y == 0 || (x == -128 && y == -1)) continue
            val f = floor_div(x as int8, y as int8) as int
            val c = ceil_div(x as int8, y as int8) as int
            val r = x % y
            if (f != x / y - (r != 0 && (x < 0) != (y < 0) ? 1 : 0)) return 1
            if (c != x / y + (r != 0 && (x < 0) == (y < 0) ? 1 : 0)) return 2
            if (floor_div(x, y) != f || ceil_div(x, y) != c) return 3
            // A sign check on a different value must stay independent.
            if ((x % 7 != 0 && y < 0) != (below != above && y < 0)) return 14
        }
    }
    if (floor_div(int64.min_value, 3) != -3074457345618258603) return 4
    if (ceil_div(int64.min_value, 3) != -3074457345618258602) return 5
    if (floor_div(0 as uint64, 12 as uint64) != 0 || ceil_div(uint64.max_value, 2 as uint64) != (uint64.max_value / 2 + 1)) return 6
    if (ceil_div(7 as int8, 2 as uint16) != 4 || floor_div(9 as uint16, -2 as int8) != -5) return 7
    if (floor_div(15 as ubitint(4), 4 as ubitint(4)) != 3) return 8
    if (ceil_div(-1 as bitint(81), 2 as bitint(81)) != 0) return 9
    if (floor_div(1 as int64, int64.min_value) != -1 || ceil_div(-1 as int64, int64.min_value) != 1) return 10
    return 0
}
""")

    run(r"""
import std.collections

fun sum_pairs(items: flat_map<int, int>, seed: int): int64 {
    var total: int64 = 0
    for (var i = 0; i < 67; i += 1) {
        val entry = items.entry_at(((seed + 19 * i) & 127) as usize)
        total += (entry.second + entry.first) as int64
    }
    return total
}

fun differences(items: flat_map<int, int>, seed: int): int64 {
    var total: int64 = 0
    for (var i = 0; i < 67; i += 1) {
        val entry = items.entry_at(((seed + 19 * i) & 127) as usize)
        total += (entry.second - entry.first) as int64
    }
    return total
}

fun mixed(items: flat_map<int, int>, seed: int): int64 {
    var total: int64 = 0
    for (var i = 0; i < 67; i += 1) {
        val a = items.entry_at(((seed + 19 * i) & 127) as usize)
        val b = items.entry_at(((3 * seed + 23 * i) & 127) as usize)
        total += (a.second + b.first) as int64
    }
    return total
}

fun main(): int {
    val items = flat_map<int, int>()
    for (var i = 0; i < 128; i += 1) discard items.put(i * 3 - 10, 5 - i * i)
    for (var seed = 0; seed < 128; seed += 1) {
        var sum: int64 = 0
        var diff: int64 = 0
        var cross: int64 = 0
        for (var i = 0; i < 67; i += 1) {
            val p = (seed + 19 * i) % 128
            val q = (3 * seed + 23 * i) % 128
            sum += (3 * p - 5 - p * p) as int64
            diff += (15 - p * p - 3 * p) as int64
            cross += (3 * q - 5 - p * p) as int64
        }
        if (sum_pairs(items, seed) != sum) return 1
        if (differences(items, seed) != diff) return 2
        if (mixed(items, seed) != cross) return 3
    }
    return 0
}
""")
