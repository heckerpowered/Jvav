"""Lazy value cursors, stored closures and callback ownership."""


def verify(run, reject):
    run("""
import std.collections
import std.collections.sequence
var visits = 0
var transforms = 0
fun accepted(x: int, threshold: int): bool {
    visits += 1
    return x > threshold
}
fun times(x: int, factor: int): int {
    transforms += 1
    return x * factor
}
fun main(): int {
    val values = vector<int>()
    for (var i = 0; i < 30; i += 1) values.push_back(i)
    var threshold = 2
    var factor = 3
    val lazy = values.as_sequence().filter { accepted(it, threshold) }.map { times(it, factor) }.take(2)
    threshold = 100
    factor = 30
    if (visits != 0 || transforms != 0) return 1
    for (x in lazy.take(0)) return 2
    if (visits != 0 || transforms != 0) return 3
    var a = lazy.iterator()
    if (!a.has_next() || !a.has_next() || visits != 4 || transforms != 0) return 4
    var b = a
    if (a.next() != 9 || a.next() != 12 || a.has_next()) return 5
    if (visits != 5 || transforms != 2) return 6
    if (b.next() != 9 || b.next() != 12 || b.has_next()) return 7
    if (visits != 6 || transforms != 4) return 8
    val result = lazy.to_vector()
    if (result.size() != 2 || result[0] != 9 || result[1] != 12) return 9
    if (visits != 11 || transforms != 6) return 10
    return 0
}
""")
    run("""
import std.collections.sequence
fun build(offset: int) {
    val x = offset + 1
    val y = offset + 2
    return range(0, 3).map { value -> value + offset + x + y }
}
fun main(): int {
    val a = build(1)
    val b = build(3)
    var x = a.iterator()
    var y = b.iterator()
    if (x.next() != 6 || y.next() != 12 || x.next() != 7) return 1
    val both = a.map() { it * 2 }.to_vector()
    if (both[2] != 16) return 2
    return 0
}
""")
    run("""
import std.collections.sequence
noalloc fun sum(low: int, factor: int, plus: int, more: int): int {
    val s = range(1, 7).filter { it > low }.map { it * factor + plus + more }.take(2)
    var total = 0
    for (value in s) total += value
    return total
}
fun main(): int = sum(2, 3, 1, 2) - 27
""")
    run("""
import std.collections.sequence
fun make(offset: int) = { x: int -> x + offset }
noalloc fun sum(offset: int): int {
    val add = make(offset)
    val scale = { x: int -> add(x) * offset }
    val s = range(1, 3).map(scale)
    var total = 0
    for (value in s) total += value
    return total
}
fun main(): int = sum(2) - 14
""")
    run("""
import std.collections.sequence
struct Holder<F>(val callback: F) {
    fun run(x: int): int = this.callback(x)
}
fun store<F: (int) -> int>(f: F): Holder<F> = Holder<F>(f)
noalloc fun compute(delta: int): int {
    val f = { x: int -> x + delta }
    val a = store(f)
    val b = store() { it * delta }
    if (typeof(a) == typeof(b)) return 1
    if (typeof(a) != typeof(store(f))) return 2
    return a.run(2) + b.run(2) - 11
}
fun main(): int = compute(3)
""")
    run("""
import std.collections.sequence
fun choose(n: int, first: bool): (int) -> int {
    var a = n
    val f = { x: int -> x + a + n }
    a = 100
    if (first) return f
    return { x -> x * n }
}
fun build(n: int, first: bool): sequence<int, map_cursor<int, int, int_cursor, unary_function<int, int>>> {
    return range(2, 4).map(choose(n, first))
}
fun main(): int {
    val a = build(3, true).to_vector()
    val b = build(3, false).to_vector()
    if (a[0] != 8 || b[0] != 6) return 1
    return 0
}
""")
    reject("""
import std.collections
import std.collections.sequence
noalloc fun sum(): int {
    val s = range(0, 3).map() { vector<int>().size() as int + it }
    var total = 0
    for (x in s) total += x
    return total
}
""", "cannot prove noalloc")
    reject("""
fun apply<F: (int) -> bool>(f: F): bool = f(1)
fun main(): int {
    val f = { x: int -> x * 2 }
    if (apply(f)) return 1
    return 0
}
""", "Unsatisfied requirement")
    run("""
import std.collections.sequence
fun plus(x: int): int = x + 1
fun main(): int {
    val factor = 2
    val b = 5
    val c = 6
    val a = range(1, 4).map() { it * factor }.map() { it + b + c + factor }.map(plus).to_vector()
    if (a[0] != 16 || a[2] != 20) return 1
    return 0
}
""")
    run("""
import std.collections.sequence
fun even(n: int): bool = n % 2 == 0
fun twice(n: int): int = n * 2
fun main(): int {
    val a = range(1, 9).filter(even).map(twice).to_vector()
    if (a.size() != 4 || a[3] != 16) return 1
    val b = range(0, 3).map() { it + 1 }.filter() { it > 1 }.to_vector()
    if (b.size() != 2 || b[1] != 3) return 2
    return 0
}
""")
    run("""
import std.collections.sequence
struct Above(val min: int) {
    operator ()(item: int): bool = item > this.min
}
struct Scale(val factor: int) {
    operator ()(item: int): int = item * this.factor
}
noalloc fun test(low: int, factor: int): int {
    val s = range(1, 7).filter_by(Above(low)).map_by<int, Scale>(Scale(factor)).take(2)
    var total = 0
    for (x in s) total += x
    return total
}
fun main(): int {
    if (test(2, 3) != 21) return 1
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
struct Keep(val keep: bool) {
    operator ()(item: int?): bool = this.keep
}
fun main(): int {
    val v = vector<int?>()
    v.push_back(null)
    v.push_back(2)
    var cursor = v.as_sequence().filter_by(Keep(true)).iterator()
    if (!cursor.has_next() || cursor.next().has_value || (cursor.next() ?: 0) != 2) return 1
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }
fun run(): int {
    val v = vector<Item>()
    v.push_back(Item(3))
    v.push_back(Item(1))
    v.push_back(Item(5))
    val limit = 2
    val lazy = v.as_sequence().filter { it.id > limit }
    var a = lazy.iterator()
    if (!a.has_next()) return 1
    v[0] = Item(0)
    if (drops != 0) return 2
    var b = a
    if (a.next().id != 3 || b.next().id != 3) return 3
    val result = lazy.map { it.id }.to_vector()
    if (result.size() != 1 || result[0] != 5) return 4
    return 0
}
fun main(): int {
    val value = run()
    if (value != 0) return value
    if (drops != 4) return 5
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
import std.memory.allocator
var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }
fun build(): sequence<Item, vector_cursor<Item, allocator<Item>>> {
    val v = vector<Item>()
    v.push_back(Item(1))
    v.push_back(Item(2))
    return v.as_sequence()
}
fun run(): int {
    val lazy = build()
    if (drops != 0) return 1
    val output = lazy.map() { it }.to_vector()
    if (output.size() != 2 || output[1].id != 2 || drops != 0) return 2
    return 0
}
fun main(): int {
    val status = run()
    if (status != 0) return status
    if (drops != 2) return 3
    return 0
}
""")
    run("""
var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }
fun run(): int {
    val project: (Item) -> int = { x: Item -> x.id }
    val a = Item(7)
    if (project(a) != 7 || drops != 0) return 1
    if (project(Item(9)) != 9) return 2
    if (drops != 1) return 3
    return 0
}
fun main(): int {
    val status = run()
    if (status != 0) return status
    if (drops != 2) return 4
    return 0
}
""")
    reject("""
import std.collections.sequence
fun f(view x: int): int {
    val s = range(1, 5).map { it + x }
    return 0
}
""", "cannot capture parameter")
    run("""
import std.collections
import std.collections.sequence
var calls = 0
fun scale(value: int, factor: int): int {
    calls += 1
    return value * factor
}
fun main(): int {
    val v = vector<int>()
    v.push_back(1)
    v.push_back(2)
    v.push_back(3)
    var factor = 3
    val a = v.filter_now { it > 1 }.map_now { x -> scale(x, factor) }
    if (calls != 2 || a.size() != 2 || a[0] != 6) return 1
    val b = v.as_sequence().filter { it > 1 }.map { x -> scale(x, factor) }
    factor = 4
    if (calls != 2) return 2
    var total = 0
    b.take(1).for_each { total += it }
    if (calls != 3 || total != 6) return 3
    val c = b.to_vector().map_now { it - 1 }
    if (calls != 5 || c.size() != 2 || c[1] != 8) return 4
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
fun main(): int {
    val numbers: int[3] = {1, -1, 20}
    var total = 0
    numbers.filter { it > 0 }.map { it * 2 }.for_each { total += it }
    if (total != 42) return 1
    val v = vector<int>()
    v.push_back(1)
    v.push_back(2)
    v.for_each { a -> v.for_each { b -> total += a * b } }
    if (total != 51) return 2
    val both = v.map_now { a -> range(1, 3).map { b -> a * b }.to_vector() }
    if (both.size() != 2 || both[1][1] != 4) return 3
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
noalloc fun main(): int {
    var numbers: int[3] = {1, -1, 20}
    val selected = numbers.filter { it > 0 }
    val first = numbers.as_sequence().take(1)
    numbers[0] = 2
    numbers[1] = 20
    if (selected.sum() != 42 || first.sum() != 2) return 1
    numbers[0] = 3
    if (selected.sum() != 43 || first.sum() != 3) return 2
    return 0
}
""")
    reject("""
import std.collections
import std.collections.sequence
fun leak(): sequence<int, span_iterator<int>> {
    val storage: int[3] = {1, 2, 3}
    return storage.sequence_view()
}
fun main(): int = 0
""", "address may outlive")
    reject("""
import std.collections
import std.collections.sequence
fun leak(): sequence<int, take_cursor<int, span_iterator<int>>> {
    val storage: int[3] = {1, 2, 3}
    return storage.take(1)
}
fun main(): int = 0
""", "address may outlive")
    reject("""
import std.collections
import std.collections.sequence
fun main(): int {
    val base: int[3] = {1, 2, 3}
    var cursor = base.filter(positive)
    if (base[0] != 0) {
        val extra: int[3] = {4, 5, 6}
        cursor = extra.filter(positive)
    }
    return cursor.sum() - 15
}
fun positive(value: int): bool = value > 0
""", "address may outlive")
    reject("""
import std.collections
import std.collections.sequence
struct box { val items: int[3] = {1, 2, 3} }
fun main(): int {
    val r = box().items.take(2)
    return r.sum()
}
""", "address may outlive")
    reject("""
import std.collections
import std.collections.sequence
fun make(data: view int[3]): sequence<int, span_iterator<int>> = data.as_sequence()
fun main(): int = 0
""", "address may outlive")
    reject("""
import std.collections
import std.collections.sequence
fun T.alter<T>() where T is sequence_source { this[0] = 0 }
fun main(): int {
    val numbers: int[3] = {2, -2, 40}
    numbers.alter()
    return numbers[0]
}
""", "read-only")
    run("""
import std.collections
struct Source(val value: int) {
    fun map<U, F: (int) -> U>(transform: F): U = transform(this.value)
    fun filter<P: (int) -> bool>(predicate: P): bool = predicate(this.value)
}
noalloc fun main(): int {
    val n = 4
    val x = Source(2)
    if (!x.filter { it < n }) return 1
    return x.map { i -> i * n } - 8
}
""")
    run("""
import std.collections
import std.collections.sequence
var visits = 0
fun count(x: int): int {
    visits += 1
    return x % 3
}
fun main(): int {
    val s = range(0, 100).filter { it > 1 }.map { count(it) }.take(5)
    val v: vector<int> = s.to<vector>()
    if (visits != 5 || v.size() != 5 || v[0] != 2 || v[4] != 0) return 1
    val l: list<int> = s.to<list>()
    if (visits != 10 || l.size() != 5 || l.front() != 2 || l.back() != 0) return 2
    val d: deque<int> = s.to<deque>()
    if (visits != 15 || d.size() != 5 || d.pop_front() != 2 || d.back() != 0) return 3
    val h: hash_set<int> = s.to<hash_set>()
    if (visits != 20 || h.size() != 3 || !h.contains(1)) return 4
    if (!s.take(0).to<vector>().empty() || visits != 20) return 5
    val old = s.to_vector()
    if (old[0] != 2 || visits != 25) return 6
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
var visits = 0
fun observe(x: int): int {
    visits += 1
    return x
}
fun main(): int {
    val s = range(2, 12).map { observe(it) }.drop(2).take(4)
    var cursor = s.iterator()
    if (cursor.exact_remaining() != 4 || visits != 0) return 1
    if (cursor.next() != 4 || cursor.exact_remaining() != 3 || visits != 3) return 2
    val values = s.map_indexed { i, x -> x + (i as int) }.to_vector()
    if (values.size() != 4 || values.version() != 4 || values[3] != 10 || visits != 9) return 3
    if (!s.take(0).to_vector().empty() || visits != 9) return 4
    if (!s.drop(4).to_vector().empty() || visits != 15) return 5
    val both = range(1, 4).concat(range(7, 9)).zip(range(0, 4))
    if (both.iterator().exact_remaining() != 4 || both.to_vector()[3].first != 7) return 6
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
var probes = 0
var hints = 0
struct cursor(var index: int, val estimate: usize?) {
    view fun exact_remaining(): usize? {
        hints += 1
        return this.estimate
    }
    mut fun has_next(): bool {
        probes += 1
        return this.index < 5
    }
    mut fun next(): int {
        this.index += 1
        return this.index
    }
}
fun collect(estimate: usize?): bool {
    val before = probes
    val queries = hints
    val values = sequence<int, cursor>(cursor(0, estimate)).map { it * 2 }.to_vector()
    return hints == queries + 1 && probes == before + 6 && values.size() == 5 && values.version() == 5 && values[4] == 10
}
fun main(): int {
    if (!collect(5) || !collect(null) || !collect(2) || !collect(6)) return 1
    val a = sequence<int, cursor>(cursor(0, usize.max_value))
    val b = a.concat(range(0, 1))
    if (b.iterator().exact_remaining() != null || b.to_vector().size() != 6) return 2
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
fun main(): int {
    val s = range(1, 6).map { it % 3 }
    val q = s.to<queue>()
    val lifo = s.to<stack>()
    val pq = s.to<priority_queue>()
    val flat = s.to<flat_set>()
    val tree = s.to<set>()
    if (q.pop() != 1 || lifo.pop() != 2 || pq.pop() != 2) return 1
    if (flat.size() != 3 || tree.size() != 3 || tree.at(0) != 0) return 2
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
var drops = 0
class Item(val value: int) { ~Item() { drops += 1 } }
fun run(): int {
    val s = range(1, 4).map { Item(it) }.take(2)
    val a = s.to<vector>()
    val b = s.to<list>()
    if (drops != 0 || a[1].value != 2 || b.front().value != 1) return 1
    return 0
}
fun main(): int {
    val status = run()
    if (status != 0) return status
    return drops - 4
}
""")
    run(["""
namespace sinks
import std.collections
class Sink<T> {
    val values = vector<T>()
    fun push_back(value: T) { this.values.push_back(value) }
}
""", """
import std.collections.sequence
import sinks
fun forward<C<class T>, T, I>(items: sequence<T, I>): C<T> = items.to<C>()
fun main(): int {
    val s = range(0, 4).map { it > 1 }
    val out: Sink<bool> = forward<Sink>(s)
    if (out.values.size() != 4 || out.values[0] || !out.values[2]) return 1
    return 0
}
"""])
    run("""
import std.collections
import std.collections.sequence
struct Bucket<T> {
    var size: int = 0
    mut fun push_back(value: T) { this.size += 1 }
}
fun main(): int {
    val s = range(1, 6).to<Bucket>()
    return s.size - 5
}
""")
    run("""
struct Record<A, B>(val key: A, val value: B)
fun create<C<class K, class V>, T, U>(first: T, second: U): C<T, U> = C<T, U>(first, second)
fun main(): int {
    val result = create<Record>(3, true)
    if (!result.value) return 1
    return result.key - 3
}
""")
    run("""
import std.collections
import std.collections.sequence
fun collect<A<class T>, B<class T>, T, I>(items: sequence<T, I>): int {
    val all = items.to<A>()
    val unique = items.to<B>()
    if (all.size() != 6 || unique.size() != 3) return 1
    return 0
}
fun main(): int = collect<vector, hash_set>(range(0, 6).map { it % 3 })
""")
    reject("""
fun create<C<class E, class E>>(): int = 0
fun main(): int = 0
""", "duplicate type parameter name")
    reject("""
fun create<C<_>>(): int = 0
fun main(): int = 0
""", "template list")
    for destination in ("int", "vector<int>", "map"):
        reject("""
import std.collections
import std.collections.sequence
fun main(): int {
    val items = range(0, 3).to<""" + destination + """>()
    return 0
}
""", "expects a class or struct template")
    reject("""
import std.collections.sequence
class Invalid<T> { val count: int = 0 }
fun main(): int {
    val items = range(1, 3).to<Invalid>()
    return 0
}
""", "push_back, insert or push")
    # Shared terminals, lazy cursors, capture lifetimes and independent traversals.
    run("""
import std.collections.sequence
import std.collections
fun main(): int {
    val s = range(1, 6)
    if ((s.first() ?: 0) != 1 || (s.last() ?: 0) != 5 || s.count() != 5 || s.sum() != 15) return 1
    if (s.single() != null || (s.take(1).single() ?: 0) != 1 || s.take(0).first() != null) return 2
    if (!s.any { it == 2 } || s.all { it > 2 } || !s.none { it > 5 }) return 3
    if (!s.contains(4) || (s.find { it > 2 } ?: 0) != 3) return 4
    if ((s.average() ?: 0.0) != 3.0 || s.count { it > 2 } != 3) return 5
    if ((s.reduce { a, b -> a + b } ?: 0) != 15) return 6
    if (s.fold(2) { a, b -> a + b } != 17) return 7
    val m = s.group_by { it % 2 }
    if (m[1].size() != 3 || m[0][1] != 4) return 8
    val a = s.associate_by { it % 2 }
    if (a[1] != 5 || a[0] != 4) return 9
    val p = s.partition { it > 3 }
    if (p.first.size() != 2 || p.second.size() != 3) return 10
    if (s.join_to_string("-") != "1-2-3-4-5") return 11
    return 0
}
""")
    run("""
import std.collections.sequence
import std.collections
fun main(): int {
    val s = range(1, 1)
    if (s.first() != null || s.last() != null || s.single() != null || s.average() != null || s.sum() != 0) return 1
    if (s.reduce { a, b -> a + b } != null) return 2
    if (s.any { true } || !s.all { false } || !s.none { true }) return 3
    if (s.join_to_string() != "") return 4
    return 0
}
""")
    run("""
import std.collections
fun main(): int {
    val v = vector<int>()
    v.push_back(2)
    v.push_back(3)
    val m = v.group_by { it % 2 }
    if (m[0][0] != 2 || !v.contains(3) || v.count() != 2 || !v.any { it == 3 }) return 1
    if (v.sum() != 5 || (v.first() ?: 0) != 2) return 2
    return 0
}
""")
    run("""
import std.collections.sequence
import std.collections
var reads = 0
fun read(i: int): int {
    reads += 1
    return i
}
noalloc fun compute(offset: int): int {
    val s = range(0, 100).map { read(it) }.drop(2).drop_while { it < offset }.take_while { it < 10 }
    var cursor = s.iterator()
    if (!cursor.has_next() || !cursor.has_next() || reads != 4 || cursor.next() != 3) return 1
    if (!s.any { it == 5 } || reads != 10) return 2
    val z = range(0, 4).zip(range(1, 8)).map { it.first + it.second }
    if (z.fold(0) { a, b -> a + b } != 16) return 3
    val n = range(0, 5).flat_map { range(0, it) }.sum()
    if (n != 10) return 4
    return 0
}
fun main(): int = compute(3)
""")
    run("""
import std.collections
import std.collections.sequence
var visits = 0
fun visit(x: int): int { visits += 1
    return x
}
fun maybe(n: int): int? {
    if (n % 2 == 0) return n
    return null
}
fun main(): int {
    val s = range(0, 100).map { visit(it) }.drop(1).drop_while { it < 3 }.take_while { it < 6 }
    if (visits != 0 || s.sum() != 12 || visits != 7) return 1
    val v = s.map_indexed { i, x -> x + (i as int) }.to_vector()
    if (v.size() != 3 || v[2] != 7) return 2
    val a = range(1, 7).map_not_null { maybe(it) }.to_vector()
    if (a.size() != 3 || a[2] != 6) return 3
    val b = range(3, 5).concat(range(1, 3)).zip(range(1, 4)).to_vector()
    if (b.size() != 3 || b[2].first != 1 || b[2].second != 3) return 4
    val d = range(0, 12).map { it % 3 }.distinct()
    if (d.count() != 3 || d.sum() != 3 || d.to_vector()[1] != 1) return 5
    val e = range(2, 12).distinct_by { it % 3 }
    if (e.sum() != 9) return 6
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
var reads = 0
fun read(x: int): int {
    reads += 1
    return x
}
fun main(): int {
    val x = range(1, 8).map { read(it) }.windowed(3)
    val a = x.take(1).to_vector()
    if (reads != 3 || a[0][2] != 3) return 1
    val b = x.to_vector()
    if (b.size() != 5 || b[1][0] != 2 || b[4][2] != 7) return 2
    val c = range(1, 8).chunked(3).to_vector()
    if (c.size() != 3 || c[2].size() != 1 || c[2][0] != 7) return 3
    val d = range(0, 8).windowed(2, 3, true).to_vector()
    if (d.size() != 3 || d[2][0] != 6) return 4
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
fun main(): int {
    val a = range(1, 5).to<list>().as_sequence()
    var x = a.iterator()
    var y = a.iterator()
    if (x.next() != 1 || x.next() != 2 || y.next() != 1 || a.sum() != 10) return 1
    if (range(1, 5).to<deque>().as_sequence().sum() != 10) return 2
    if (range(1, 5).to<hash_set>().as_sequence().sum() != 10) return 3
    val v = range(1, 5).to<vector>()
    if (v.as_sequence().sum() != 10) return 4
    val arr = {1, 2, 3}
    if (arr.as_sequence().sum() != 6) return 5
    return 0
}
""")
    run("""
import std.collections.sequence
import std.collections
fun main(): int {
    val s = range(1, 5)
    if (s.to<queue>().as_sequence().sum() != 10 || s.to<stack>().as_sequence().sum() != 10) return 1
    if (s.to<set>().as_sequence().sum() != 10 || s.to<flat_set>().as_sequence().sum() != 10) return 2
    if (s.to<priority_queue>().as_sequence().sum() != 10) return 3
    val h = s.associate_by { it % 2 }
    if (h.as_sequence().map { it.second }.sum() != 7) return 4
    val b = bit_set(8)
    b.set(3)
    if (b.as_sequence().count { it } != 1) return 5
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
fun main(): int {
    val v = range(0, 4).flat_map { range(0, it) }.to_vector()
    if (v.size() != 6 || v[2] != 1 || v[5] != 2) return 1
    val p = range(1, 4).zip(range(2, 5)).map { it.first + it.second }
    if (p.sum() != 15) return 2
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
fun main(): int {
    val s = range(0, 4).map { range(0, it).to_vector() }.flatten()
    if (s.sum() != 4 || s.count() != 6) return 1
    val t = range(0, 4).flat_map { range(0, it).to_vector() }
    if (t.count() != 6 || t.sum() != 4) return 2
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
var reads = 0
fun key(x: int): int {
    reads += 1
    return x % 2
}
fun main(): int {
    val s = range(1, 6).sorted_by { key(it) }
    if (reads != 0 || s.take(0).count() != 0 || reads != 0) return 1
    if ((s.first() ?: 0) != 2 || reads != 5) return 2
    if (s.join_to_string("") != "24135" || reads != 10) return 3
    if (s.sorted().reversed().join_to_string("") != "54321") return 4
    if (range(1, 6).sorted_by(key).join_to_string("") != "24135") return 5
    return 0
}
""")
    run("""
import std.collections.sequence
import std.collections
fun odd(i: int): bool = (i % 2) == 1
fun twice(i: int): int = i * 2
fun indexed(i: usize, x: int): int = i as int + x
fun main(): int {
    val a = range(1, 10).drop_while(odd).take_while(odd).sum()
    if (a != 0) return 1
    if (range(0, 5).map_indexed(indexed).sum() != 20) return 2
    if (range(0, 3).distinct_by(twice).sum() != 3) return 3
    return 0
}
""")
    run("""
import std.collections.sequence
import std.collections
fun main(): int {
    val v = vector<uint64>()
    v.push_back(0)
    v.push_back(uint64.max_value)
    if (v.as_sequence().join_to_string("|") != "0|18446744073709551615") return 1
    if (range(0, 2).map { it == 0 }.join_to_string() != "true, false") return 2
    val a = vector<string>()
    a.push_back("甲")
    a.push_back("乙")
    if (a.as_sequence().join_to_string("，") != "甲，乙") return 3
    return 0
}
""")
    run("""
import std.collections.sequence
import std.collections
var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }
fun run(): int {
    val s = range(0, 8).map { Item(it) }.distinct_by { it.id % 4 }
    val a = s.windowed(2).take(2).to_vector()
    if (a.size() != 2 || a[1][0].id != 1 || drops != 0) return 1
    val b = s.sorted_by { 10 - it.id }.to_vector()
    if (b[0].id != 3 || drops != 4) return 2
    return 0
}
fun main(): int {
    val x = run()
    if (x != 0) return x
    if (drops != 11) return 3
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
var visits = 0
fun observe(x: int): int {
    visits = visits * 10 + x
    return x + 1
}
fun main(): int {
    val source = range(1, 6).map(observe).map { it * 2 }
    val backwards = source.reversed()
    var it = backwards.iterator()
    if (visits != 0 || !it.has_next() || visits != 12345) return 1
    if (!it.has_next() || it.next() != 12) return 2
    var copy = it
    if (copy.next() != 10 || it.next() != 10 || visits != 12345) return 3
    visits = 0
    val v = source.to_vector()
    if (visits != 12345 || v.capacity() != 8 || v.size() != 5 || v.version() != 5 || v[4] != 12) return 4
    visits = 0
    if (source.take(2).join_to_string("、") != "4、6" || visits != 12) return 5
    if (range(6, 1).map(observe).to_vector().capacity() != 0 || visits != 12) return 6
    if (range(0, 5).flat_map { range(1, it) }.sum() != 10) return 7
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
noexcept fun join_fields(fields: vector<string>): string = fields.as_sequence().join_to_string("、")
noexcept fun list_numbers(): string = range(-1, 3).join_to_string()
fun main(): int {
    val fields = vector<string>()
    if (join_fields(fields) != "") return 1
    fields.push_back("猫")
    fields.push_back("")
    fields.push_back("狗")
    if (join_fields(fields) != "猫、、狗" || list_numbers() != "-1, 0, 1, 2") return 2
    val parts = range(1, 4).concat(range(7, 9))
    if (parts.sum() != 21 || parts.fold(0) { a, b -> a * 10 + b } != 12378) return 3
    val nested = range(0, 5).flat_map { range(1, it) }
    if (nested.fold(0) { a, b -> a * 10 + b } != 112123) return 4
    if (range(0, 5).filter { it % 2 == 0 }.concat(range(1, 4)).sum() != 12) return 5
    return 0
}
""")
    run("""
import std.collections
import std.collections.sequence
enum Stop { requested }
var effects = 0
var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }
fun visit(x: int): int {
    effects += 1
    if (x == 4) throw Stop.requested
    return x
}
fun main(): int {
    try { discard range(1, 12).map { visit(it) }.to_vector(); return 1 } catch (Stop.requested) {}
    if (effects != 4) return 2
    effects = 0
    try { discard range(1, 12).map { Item(visit(it)) }.to_vector(); return 3 } catch (Stop.requested) {}
    if (effects != 4 || drops != 3) return 4
    return 0
}
""")

    run("""
import std.concurrency.coroutine

private fun terms(mask: int): generator<int> {
    for (var i = 0; i < 257; i += 1) yield mask ^ i
}

fun signed_sum(mask: int): int64 {
    var sum: int64 = -7
    for (item in terms(mask)) sum += item as int64
    return sum
}

fun unsigned_sum(mask: int): uint64 {
    var sum: uint64 = 3
    for (var i = 0; i < 257; i += 1) sum += (mask ^ i) as uint32 as uint64
    return sum
}

fun prefix(mask: int, stop: int): int64 {
    var sum: int64 = 0
    for (item in terms(mask)) {
        if (item == stop) break
        sum += item as int64
    }
    return sum
}

fun main(): int {
    // The odd trip count leaves a tail. Neither sum fits in one 32-bit lane.
    val triangle: int64 = 256 * 257 / 2
    if (signed_sum(int.min_value) != (int.min_value as int64) * 257 + triangle - 7) return 1
    if (signed_sum(int.max_value) != (int.max_value as int64) * 257 - triangle - 7) return 2
    if (unsigned_sum(-1) != (uint32.max_value as uint64) * 257 - (triangle as uint64) + 3) return 3
    if (unsigned_sum(0) != (triangle as uint64) + 3) return 4
    if (prefix(int.min_value, int.min_value + 5) != (int.min_value as int64) * 5 + 10) return 5
    if (prefix(0, 0) != 0 || prefix(0, -1) != triangle) return 6
    return 0
}
""")

    run("""
import std.concurrency.coroutine
import std.collections.sequence

private fun values(k: int): generator<int> {
    for (var i = 0; i < 5; i += 1) yield k + i
}

private fun positions(k: int, choose_second: bool): int {
    val source = values(k)
    val first = source.iterator()
    discard first.next()
    val second = source.iterator()
    val selected = choose_second ? second : first
    val n = selected.next()
    return n * 100 + first.next() * 10 + second.next()
}

enum Stop { requested }

private fun checked(n: int): int {
    if (n == 5) throw Stop.requested
    return n
}

fun main(): int {
    if (positions(2, false) != 342 || positions(2, true) != 233) return 1
    var sum = 0
    try {
        for (item in values(2).as_sequence().map { checked(it) }.take(5)) sum += item
        return 2
    } catch (Stop.requested) {
        if (sum != 9) return 3
    }
    for (item in values(8).as_sequence().take(0)) return 4
    return 0
}
""")

    run(r"""
import std.collections
import std.collections.sequence

var calls = 0
fun count(value: int): int {
    calls += 1
    return value
}
fun verify(n: int, width: usize, step: usize, partial: bool): int {
    val source = range(0, n).map { count(it) }.windowed(width, step, partial)
    var cursor = source.iterator()
    calls = 0
    val length = n as usize
    var pos: usize = 0
    while (pos < length && (partial || width <= length - pos)) {
        if (!cursor.has_next() || !cursor.has_next()) return 1
        val row = cursor.next()
        val count = width < length - pos ? width : length - pos
        if (row.size() != count || calls as usize != pos + count) return 2
        for (var j: usize = 0; j < count; j += 1) {
            if (row[j] != (pos + j) as int) return 3
            row[j] = -1
        }
        pos += step
    }
    if (cursor.has_next() || calls != n) return 4
    return 0
}

fun main(): int {
    for (var width: usize = 1; width <= 9; width += 1) {
        for (var step: usize = 1; step <= 12; step += 1) {
            if (verify(31, width, step, false) != 0) return 1
            if (verify(27, width, step, true) != 0) return 2
        }
    }
    if (verify(0, 3, 1, true) != 0 || verify(2, 4, 3, false) != 0) return 3
    val seq = range(0, 130).distinct_by { it % 7 }.reversed()
    if (seq.join_to_string("") != "6543210" || seq.sum() != 21) return 4
    return 0
}
""")

    run(r"""
import std.collections
import std.collections.sequence

var visits = 0
var mapped = 0
var seen = 0

struct Odd(val parity: int) {
    operator ()(n: int): bool {
        visits += 1
        seen = seen * 10 + n
        return (n & 1) == this.parity
    }
}

struct Widen(val scale: int64) {
    operator ()(n: int): int64 {
        mapped += 1
        return (n as int64) * this.scale
    }
}

fun main(): int {
    val stream = range(1, 6).filter_by(Odd(1)).map_by<int64, Widen>(Widen(7))
    if (stream.sum() != 63 || visits != 5 || mapped != 3 || seen != 12345) return 1
    seen = 0
    if (stream.fold(1) { acc, item -> acc * 10 + item as int } != 1945) return 2
    if (visits != 10 || mapped != 6 || seen != 12345) return 3
    seen = 0
    var cursor = stream.iterator()
    if (!cursor.has_next() || !cursor.has_next()) return 4
    val pending = sequence<int64, map_cursor<int, int64, filter_cursor<int, int_cursor, Odd>, Widen>>(cursor)
    if (pending.sum() != 63 || mapped != 9 || visits != 15 || seen != 12345) return 5
    if (cursor.next() != 7 || mapped != 10) return 6
    if (range(0, 4).filter { it > 9 }.map { it * 2 }.sum() != 0) return 7
    val v = vector<int>()
    for (var i = 0; i < 17; i += 1) v.push_back(i - 8)
    if (v.as_sequence().filter { it < 0 }.map { it * 3 }.sum() != -108) return 8
    return 0
}
""")

    run(r"""
import std.collections

enum part_error { stop }

private fun check(input: vector<int>, mask: int): bool {
    var visited: usize = 0
    val p = input.partition {
        visited += 1
        (it & mask) == 0
    }
    val yes = p.first
    val no = p.second
    if (visited != input.size() || yes.size() + no.size() != visited) return false
    if (yes.version() != yes.size() || no.version() != no.size()) return false
    var i: usize = 0
    var j: usize = 0
    for (item in input) {
        if ((item & mask) == 0) {
            if (yes[i] != item) return false
            i += 1
        } else {
            if (no[j] != item) return false
            j += 1
        }
    }
    return i == yes.size() && j == no.size() && i == input.count { (it & mask) == 0 }
}

fun main(): int {
    val v = vector<int>()
    for (var i = 0; i <= 133; i += 1) {
        if (!check(v, 0) || !check(v, 1) || !check(v, 63) || !check(v, -1)) return 1
        v.push_back(i + 1)
    }
    var calls = 0
    val shared = v
    val r = v.partition {
        calls += 1
        if (calls == 1) {
            shared.reserve(1024)
            shared[2] = -9
        }
        it < 0
    }
    if (calls != 134 || r.first.size() != 1 || r.first[0] != -9) return 2
    calls = 0
    val n = v.count {
        calls += 1
        if (calls == 2) {
            shared.reserve(2048)
            shared[3] = -7
        }
        it < 0
    }
    if (n != 2 || calls != 134) return 3
    calls = 0
    try {
        discard v.partition {
            calls += 1
            if (it == 33) throw part_error.stop
            (it & 1) != 0
        }
        return 4
    } catch (e: part_error) {
        if (calls != 33 || v.size() != 134) return 5
    }
    val names = vector<string>()
    names.push_back("雪")
    names.push_back("sun")
    val groups = names.partition { it == "sun" }
    if (groups.first[0] != "sun" || groups.second[0] != "雪") return 6
    return 0
}
""")
