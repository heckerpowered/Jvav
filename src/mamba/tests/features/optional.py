"""Optional payloads, contextual construction, nesting and lazy fallback."""


def verify(run, reject):
    run(r"""
struct Entry(val id: int, val text: string)
enum Failure { missing }
var calls = 0
fun lookup(key: int): Entry? {
    if (key < 0) return null
    if (key == 0) return Entry(0, "zero")
    if (key > 1) return null
    return Entry(1, "one")
}
fun fallback(): Entry {
    calls += 1
    throw Failure.missing
}
fun require(key: int): Entry = lookup(key) ?: fallback()
fun main(): int {
    for (var key = -1; key <= 2; key += 1) {
        val value = lookup(key)
        val absent = key < 0 || key > 1
        if (value.has_value == absent) return 1
        val before = calls
        val checked = try? require(key)
        if (absent) {
            if (checked != null || calls != before + 1) return 2
            continue
        }
        if (calls != before || value!!.id != key || checked!!.text != (key == 0 ? "zero" : "one")) return 3
    }
    return 0
}
""")

    run("""
var trace = 0
fun observe(step: int, value: uint64?): uint64? {
    trace = trace * 10 + step
    return value
}
fun check(speed: uint64?, other: uint64?, n: uint64): int {
    if ((speed == other) == (speed != other)) return 1
    if ((speed == n) != (n == speed)) return 2
    if ((speed != n) != (n != speed)) return 3
    if (speed == 0) return 4
    if (speed == null) return 5
    if (speed != 0 && other == speed) return 6
    return 7
}
fun narrow(speed: uint64?): uint64 {
    if (speed == 42) return speed
    return 0
}
fun words(a: string?, b: string?): bool = a == b && "ok" == a
fun pair(a: int??, b: int??): bool = a == b
constexpr fun equal(a: uint64?, b: uint64?): bool = a == b
fun main(): int {
    val empty: uint64? = null
    val zero: uint64? = 0
    if (empty == 0 || 0 == empty || !(empty != 0) || !(0 != empty)) return 1
    if (empty != null || null != empty || zero == null || null == zero) return 2
    if (!equal(empty, empty) || equal(empty, zero) || zero != 0 || 0 != zero) return 3
    if (check(empty, zero, 1) != 5 || check(zero, empty, 0) != 4) return 4
    if (check(42, 42, 42) != 6 || check(42, 7, 42) != 7) return 5
    if (narrow(42) != 42 || narrow(null) != 0) return 6
    if (observe(1, null) == observe(2, 1) || trace != 12) return 7
    if (!words("ok", "ok") || words(null, "ok") || words("ok", "other")) return 8
    val inner: int? = null
    val outer: int?? = inner
    if (pair(outer, null) || !pair(outer, outer) || outer != inner) return 9
    return 0
}
""")
    reject("fun bad(x: uint64?): bool = x == -1", "cannot be applied")
    reject("fun bad(x: int?): bool = x > 0", "cannot be applied")
    reject("fun bad(x: uint64?): uint64 { if (x != 0) return x; return 1 }", "expected uint64")
    reject("fun bad(x: int?): int { if (x.has_value == false) return x; return 0 }", "expected int")
    reject("fun bad(x: int?, y: int?): int { if (x == y) return x; return 0 }", "expected int")
    reject("fun bad(x: int?): int { var n = x; if (n == 0) { n = null; return n }; return 1 }", "expected int")
    reject("fun read(value: int?): int { while (val n = value) return n }", "not all paths")
    reject("fun bad(value: int?): int { if (val n = value) return n; return n }")
    run("""
enum token { end, number(int) }
var calls = 0
fun next(): int? {
    calls += 1
    if (calls > 3) return null
    return calls
}
fun pick(input: int?) {
    if (val n = input) return n
    else return 0
}
fun read(item: token): int = if (val token.number(n) = item) n else 0
fun main(): int {
    var total = 0
    while (val n = next()) {
        if (n == 2) continue
        total += n
    }
    if (total != 4 || calls != 4) return 1
    if (pick(null) != 0 || read(token.end) != 0) return 2
    return pick(20) + read(token.number(22)) - 42
}
""")
    run("""
struct Pair<T> {
    val first: T
    val second: T
}
enum Failure { missing }
fun load(ok: bool): Pair<int> {
    if (!ok) throw Failure.missing
    return Pair<int>(20, 22)
}
fun present<T>(value: T?): bool = value.has_value
fun wrap<T>(value: T): T? = value
var calls = 0
fun fallback(): Pair<int> {
    calls += 1
    return Pair<int>(1, 2)
}
fun main(): int {
    val pair: Pair<int>? = try? load(true)
    val empty = try? load(false)
    if (!present(pair) || empty.has_value) return 1
    val result = pair ?: fallback()
    if (calls != 0 || result.first + result.second != 42) return 2
    if ((empty ?: fallback()).second != 2 || calls != 1) return 3
    val again = wrap(result)
    if (!again.has_value || (again ?: fallback()).first != 20) return 4
    return 0
}
""")
    run("""
class Box { var data: string }
class Slot { var box: Box? }
fun make(text: string): Box? {
    val box = Box(text)
    return box
}
fun receive(box: Box?): Box = box ?: Box("missing")
fun main(): int {
    val slot = Slot(null)
    if (slot.box.has_value) return 1
    slot.box = make("kept")
    val chosen = receive(slot.box)
    slot.box = null
    if (chosen.data != "kept" || receive(slot.box).data != "missing") return 2
    val direct = Box("direct")
    if (receive(direct) != direct) return 3
    val present: Box? = direct
    if ((present ?: Box("other")) != direct) return 4
    return 0
}
""")
    run("""
fun choose(value: int? = null): int = value ?: 12
fun main(): int {
    val empty: int? = null
    val outer: int?? = empty
    if (!outer.has_value || (outer ?: 5).has_value) return 1
    if (choose() != 12 || choose(23) != 23) return 2
    val small: uint8? = 7
    if ((small ?: 0) != 7) return 3
    val text: string? = ""
    if (!text.has_value || (text ?: "missing") != "") return 4
    val number: float? = 1.5f
    if ((number ?: 0.0f) != 1.5f) return 5
    val pointer: int* = null
    val address: int*? = pointer
    if (!address.has_value || (address ?: null) != null) return 6
    val items = {1, 2, 3}
    val optional_items = try? items
    if ((optional_items ?: items).length != 3) return 7
    return 0
}
""")
    run("""
var destroyed = 0
class Token {
    val value: int
    ~Token() { destroyed += 1 }
}
fun keep(): int {
    var token: Token? = Token(42)
    val alias = token
    token = null
    val held = alias ?: Token(0)
    if (destroyed != 0 || held.value != 42) return 1
    return 0
}
fun main(): int {
    if (keep() != 0 || destroyed != 1) return 1
    return 0
}
""")
    reject("fun bad(value: int?): int = value", "expected int")
    reject("fun bad(value: int?): int = value.length", "has no member")
    reject('fun bad(): int? = "text"', "expected int?")
    reject("fun work() {} fun bad(): int? = try? work()", "expected int?")
    reject("fun work() {} fun bad() { val result = try? work() }", "a variable cannot have type void")
    reject("fun work() {} fun bad() { try? work() ?: work() }", "operator '?:' cannot be applied to void and void")
    run("""
enum Failure { failed }
var calls = 0
fun work(fail: bool) {
    calls += 1
    if (fail) throw Failure.failed
    calls += 10
}
noexcept fun ignore(fail: bool) { try? work(fail) }
fun main(): int {
    ignore(true)
    if (calls != 1) return 1
    ignore(false)
    if (calls != 12) return 2
    try {
        try? work(true)
        try work(true)
        return 3
    } catch (Failure.failed) {
        if (calls != 14) return 4
    }
    return 0
}
""")
    run("""
enum Failure { failed }
constexpr fun work(fail: bool) {
    if (fail) throw Failure.failed
}
consteval fun check(): int {
    try? work(true)
    try? work(false)
    return 42
}
fun main(): int = check()
""", status=42)
    run("""
struct Point(val x: int, val y: int)
class Box(var number: int) {
    fun plus(n: int): int = number + n
}
class Address(val box: Box?)
var count = 0
fun touch(): int {
    count += 1
    return 1
}
fun read(p: Point?): int = p.x + p.y
fun member(box: Box?): int = box.plus(3)
fun add(x: int?): int {
    if (x != null && x > 0) return x + 1
    return 0
}
fun sub(x: int?): int {
    if (x == null) return -1
    val n: int = x
    return n - 1
}
fun city(a: Address?): int? = a?.box?.plus(touch())
fun main(): int {
    if (add(null) != 0 || add(8) != 9 || sub(null) != -1 || sub(3) != 2) return 1
    if ((try? read(null) ?: 8) != 8 || read(Point(1, 2)) != 3) return 2
    if ((try? member(null) ?: 7) != 7 || member(Box(3)) != 6) return 3
    if (city(null) != null || city(Address(null)) != null || count != 0) return 4
    val box = Box(4)
    if (city(Address(box))!! != 5 || count != 1) return 5
    val absent: Box? = null
    absent?.number = touch()
    if (count != 1) return 6
    val existing: Box? = box
    existing?.number += touch()
    if (count != 2 || box.number != 5) return 7
    return 0
}
""")
    reject("""
fun bad(x: int?): int {
    var y = x
    if (y != null) {
        y = null
        return y + 1
    }
    return 1
}
""", "operator")
    run("""
fun clear(mut ref x: int?) { x = null }
fun main(): int {
    var x: int? = 3
    if (x != null) {
        clear(ref x)
        return x ?: 42
    }
    return 0
}
""", status=42)
    run("""
fun read(x: int?): int {
    if (x.has_value) return x + 1
    return 0
}
fun main(): int = read(41)
""", status=42)
    run("""
fun main(): int {
    var x: int? = 42
    if (x != null) {
        ref y = x
        return y
    }
    return 0
}
""", status=42)
    reject("""
fun bad(x: int?): int {
    var y = x
    mut ref alias = y
    if (y != null) {
        alias = null
        return y + 1
    }
    return 0
}
""", "operator")
    reject("""
fun clear(mut ref x: int?): bool { x = null; return true }
fun bad(x: int?): int {
    var y = x
    if (y != null && clear(ref y)) return y + 1
    return 0
}
""", "operator")
    reject("""
fun bad(x: int?): int {
    var y = x
    ref alias = y
    if (alias != null) {
        y = null
        return alias + 1
    }
    return 0
}
""", "operator")
    reject("""
fun bad(x: int?): int {
    var y = x
    if (y != null) y = null
    else return 0
    return y + 1
}
""", "operator")
    run("""
struct P(var x: int)
fun read(ref n: int): int = n
fun main(): int {
    var p: P? = P(42)
    mut ref n = p.x
    n += 1
    val a: P? = null
    return read(ref p.x) + ((try? read(ref a.x)) ?: 1)
}
""", status=44)
    run("""
class P(var x: int)
fun read(ref n: int): int = n
fun main(): int {
    val p: P? = P(42)
    mut ref n = p.x
    n += 1
    val a: P? = null
    return read(ref p.x) + ((try? read(ref a.x)) ?: 1)
}
""", status=44)
    run("""
struct P(var x: int)
fun read(p: P??): int = (try? p.x) ?: 21
fun main(): int { val a: P? = null; val b: P? = P(21); return read(a) + read(b) }
""", status=42)
    run("""
struct P(var x: int)
noexcept fun get(a: P?): int {
    if (a != null) return a.x
    return 0
}
fun main(): int = get(P(42))
""", status=42)
    run("""
struct P(var x: int) { fun get(): int = x; fun set(v: int) { x = v } }
class Box(var p: P?)
fun main(): int { val b = Box(P(41)); b.p.set(42); return b.p.get() }
""", status=42)
    reject("""
var drops = 0
struct A(val n: int) { ~A() {drops += n} }
fun use() { val a: A? = A(7); val b = a ?: A(5) }
fun main(): int { use(); return drops }
""", "cannot be copied")
    resource = """
var events = 0
enum E {bad}
struct A(val n: int) {
    ~A() {events = events * 10 + n}
    A(view o: A) {n = o.n + 1}
    A(move o: A) {n = o.n + 2}
}
fun fail(): A {throw E.bad}
"""
    run(resource + """
fun use() { val a: A? = A(1); val b = a ?: A(5) }
fun main(): int { use(); return events }
""", status=21)
    run(resource + """
fun use() { val a: A? = A(1); val b = move a ?: A(5) }
fun main(): int { use(); return events }
""", status=3)
    run(resource + """
fun use() { val a: A? = null; val d = A(4); val b = a ?: d }
fun main(): int { use(); return events }
""", status=54)
    run(resource + """
fun use() { val b = (try? fail()) ?: A(5) }
fun main(): int { use(); return events }
""", status=5)
    run(resource + """
fun use() { val a: A? = null; val b = try? a!! }
fun main(): int { use(); return events }
""")
    run("""
var d = 0
var c = 0
struct R(val n: int) {
  R(view other: R) { n = other.n; c += 1 }
  ~R() { d += 1 }
}
fun create(): R? = R(10)
fun check(): int {
    if (!create().has_value || create() == null || null == create()) return 1
    if (d != 3 || c != 0) return 2
    val r = create()
    if (!r.has_value || r == null || null == r || (r) == null) return 3
    if (d != 3 || c != 0) return 4
    return 0
}
fun main(): int {
    val result = check()
    if (result != 0) return result
    if (d != 4 || c != 0) return 5
    return 0
}
""")
    run("""
fun load<T>(view a: T[], or: T): T {
    if (a.length == 0) return or
    return a[0]
}
fun main(): int { val a = {42}; return load(a, 0) }
""", status=42)
    run("""
fun load(a: int[]?): int {
    if (a == null) return 1
    if (a.length == 0) return 2
    return a?[0] ?: 0
}
fun main(): int { return load({42}) }
""", status=42)
    run("""
fun load(a: int[]?): int {
    if (a == null) return 1
    if (a.length == 0) return 2
    return a!![0]
}
fun main(): int { return load({42}) }
""", status=42)
    run("""
fun main(): int { val a: int[]? = null; return a?[0] ?: 42 }
""", status=42)
    reject("""
fun main(): int { val a: int[]? = {1,2,42}; return a?[3] ?: 0 }
""", "outside")
    run("""
fun main(): int { val a: int[][]? = {{1},{2,42}}; return a?[1][1] ?: 0 }
""", status=42)
    reject("""
fun bad(a: int[]?, i: int): int = a?[i] ?: 0
""", "cannot prove")
    run("""
var drops = 0
struct R(val n: int) {
    R(view other: R) = default
    ~R() { drops += 1 }
}
fun get(input: view R?): int = input?.n ?: 0
fun main(): int {
    val x = R(21)
    val a = get(x)
    if (drops != 1) return 1
    val b = get(R(21))
    if (drops != 2) return 2
    return a + b + get(null)
}
""", status=42)
    reject("""
var drops = 0
struct R(val n: int) {
    ~R() { drops += 1 }
}
fun get(input: view R?): int = input?.n ?: 0
fun main(): int {
    val x = R(21)
    val a = get(x)
    if (drops != 1) return 1
    val b = get(R(21))
    if (drops != 2) return 2
    return a + b + get(null)
}
""", "cannot be copied")
    reject("""
fun value(ref x: int?): int = x ?: 1
fun main(): int { val x=42; return value(ref x) }
""", "direct binding requires")
    run("""
fun consume(view a: int?[]?): int {
    if (a == null || a.length == 0) return 0
    return a?[0] ?: 42
}
fun main(): int {
    val a: int?[] = {null, 47}
    return consume(a)
}
""", status=42)
    run("""
fun value(x: view int?): int = 1
fun value(x: view int): int = x
fun main(): int = value(41)+value(null)
""", status=42)
    run("""
class Base(val n: int)
class Sub() : Base(42)
fun value(x: view Base?): int = x?.n ?: 0
fun main(): int = value(Sub())
""", status=42)
    run("""
fun value(x: view int*?): int = x.has_value ? 42 : 0
fun main(): int { val p: int* = null; return value(p) + value(null) }
""", status=42)
    run("""
fun main(): int { val a: int?[2] = {null,42}; return a[1] ?: 0 }
""", status=42)
    run("""
fun main(): int { val a: int[][2] = {{1,2},{42}}; return a[1][0] }
""", status=42)
    run("""
fun main(): int { val a: int?[2] = {}; return a[1] ?: 42 }
""", status=42)
    run("""
fun main(): int { var a: int?[2] = {null,1}; a[0] = 41; return a[0]!! + a[1]!! }
""", status=42)
    run("""
fun main(): int { val a: int?[][1] = {{null,42}}; return a[0][1]!! }
""", status=42)
    run("""
fun main(): int { val a: string?[2] = {}; if (a[0].has_value) return 1; return 42 }
""", status=42)
    run("""
fun main(): int { val a: string?[2] = {null,"ok"}; if (a[0].has_value) return 1; if (a[1]!! == "ok") return 42; return 2 }
""", status=42)
    run("""
fun main(): int { val a: int[]?[2] = {}; if (a[0].has_value) return 1; return 42 }
""", status=42)
    run("""
using Opt = int?
fun main(): int { val a: Opt[2] = {null,42}; return a[1]!! }
""", status=42)
    run("""
val a: string?[1] = {}
fun main(): int { if (a[0].has_value) return 1; return 42 }
""", status=42)
    run("""
class User(val n: int)
fun main(): int { val a: User??[2] = {}; if(a[0].has_value) return 1; return 42 }
""", status=42)
    run("""
fun read(a: view int?[2]): int = a[1] ?: 0
fun main(): int { val a: int?[2] = {null,42}; return read(a) }
""", status=42)
    run("""
fun main(): int { val inner: int? = null; val a: int??[2] = {null,inner}; if (a[0].has_value || !a[1].has_value || a[1]!!.has_value) return 1; return 42 }
""", status=42)
    run("""
struct Slot {val data: int?[2]}
fun main(): int { val s = Slot({null,42}); return s.data[1]!! }
""", status=42)
    run("""
fun main(): int { val a: int?[][2] = {{null,42},{null,12}}; ref x = a[0][1]; return x ?: 0 }
""", status=42)
    run("""
fun main(): int { val a: int?[2] = {null,42}; return (sizeof(a) / sizeof(int?)) as int + 40 }
""", status=42)
    run("""
fun main(): int { val a: float?[2] = {1.5f,40.5f}; return (a[0]!! + a[1]!!) as int }
""", status=42)
    reject("""
fun main(): int { val a: int?[2] = {null,42}; return a[2] ?: 0 }
""", "outside the accessible range")
    run("""
struct Slot {val data: int?[2]}
fun main(): int { val s = Slot({42,null}); return s.data[0]!! }
""", status=42)
    run("""
using Callback = (int) -> int
var count = 0
fun tick(): int { count += 1; return 40 }
fun add(x: int): int = x + 2
fun add(x: double): int = 0
struct Table(val callback: Callback?)
fun apply(f: ((x: int) -> int)?): int {
    if (f == null) return 0
    return f(40)
}
fun main(): int {
    val empty = Table(null)
    if (empty.callback?.(tick()) != null || count != 0) return 1
    val f: Callback? = add
    if ((f?.(tick()) ?: 1) != 42 || count != 1) return 2
    val n = 2
    return apply({ x -> x + n })
}
""", status=42)
    run("""
using F = (int) -> int
fun select(n: int, input: F): F {
    val f: F = do {
        if (n == 0) return input
        { x -> x + n }
    }
    return f
}
fun make(n: int): object {
    val f: F = while (true) { break { x -> x + n } }
    return select(0, f)
}
fun main(): int {
    val item = make(2)
    val copy = item
    if (copy !is F || copy is F?) return 1
    val f = copy as? F
    val g = f ?: { x -> x }
    val callbacks: object[] = {g, select(1, g)}
    if (callbacks.length != 2) return 2
    return (callbacks[0] as F)(20) + (callbacks[1] as F)(19)
}
""", status=42)
    run("""
using F = (int) -> int
fun get(n: int): F? {
    if (n == 0) return null
    return { x -> x + n }
}
fun main(): int {
    val a = get(2)
    val o: object = a
    if (o !is F? || o is F) return 1
    val back = o as? F?
    return back!!?.(40) ?: 1
}
""", status=42)
    reject("""
using F = (int) -> int
fun invoke(f: F?): int = f(1)
""", "does not name a function")
    reject("""
using F = extern "C" (int) -> int
fun get(n: int): F? = { x -> x + n }
""", "native function pointer")
    run("""
fun main(): int {
    val a: int?[2]? = {42, null}
    val b: int[2]? = null
    if (b?.length != null || (try? b!!.length) != null) return 1
    if (a!!.length != 2 || a!![1] != null) return 2
    var pair: int[2]? = {10, 30}
    pair?[1] += 2
    val obj: object = pair
    if (obj is int?[2] || obj !is int[2]?) return 3
    val back = obj as? int[2]?
    return back!!!![0] + back!!!![1]
}
""", status=42)
    run("""
fun main(): int {
    val data: int[2] = {20, 22}
    val object: object = data
    if (object as? int[3] != null) return 1
    val pair = object as? int[2]
    return pair!![0] + (object as int[2])[1]
}
""", status=42)
    run("""
class Box(val n: int)
fun main(): int {
    val data: Box[2]? = {Box(20), Box(22)}
    return data!![0].n + data!![1].n
}
""", status=42)
    reject("""
fun bad(): int { val a: int[2]? = {40, 2}; return a!![2] }
""", "outside the accessible range")
    reject("""
struct Loop { val field: Loop[2]? }
""", "recursive field")
    reject("""
fun bad(): int* { var x: int[2]? = {20, 22}; return &x!![1] }
""", "outlive")
    run("""
using F = (int) -> int
fun plus(x: int): int = x + 2
fun main(): int {
    val n = 2
    val f: F = { x -> x + n }
    val left: object = f
    val g: F = plus
    val right: object = g
    if (g != plus) return 1
    return (left as F)(20) + (right as F)(18)
}
""", status=42)
    run("""
using F = (int) -> int
fun make(n: int?): F {
    val f: F? = { x -> x + (n ?: 1) }
    return { x -> f?.(x) ?: 0 }
}
fun main(): int = make(2)(40)
""", status=42)
    run("""
using Transform = (int?) -> int?
fun make(n: int): Transform = { x -> if (x != null) x + n else null }
fun apply(f: Transform?): int {
    if (f != null) return f(null) ?: f(40)!!
    return 0
}
fun main(): int = apply(make(2))
""", status=42)
    run("""
using F = (int) -> int
using Apply = (F?) -> int
fun main(): int {
    val n = 2
    val f: F = { x -> x + n }
    val g: Apply = { fn -> fn?.(40) ?: 1 }
    return g(f)
}
""", status=42)
    run("""
class A(val n: int)
using F = (A?) -> A?
fun main(): int {
    val f: F = { x -> x }
    return f(A(42))!!.n
}
""", status=42)
    run("""
using F = (int) -> int
fun main(): int {
    val array: F[2]? = {{ x -> x + 2 }, { x -> x - 2 }}
    return array!![0](40)
}
""", status=42)
    reject("""
using F = extern "C" (int?) -> int
""", "invalid function type")
    reject("""
using F = (int?) -> int
extern "C" fun call(f: F): int
""", "invalid function type")
    reject("""
using F = (int?) -> int
using Apply = (F) -> int
extern "C" fun call(f: Apply): int
""", "invalid function type")
    reject("""
using Transform = (int?) -> int
fun make(n: int): Transform = { x -> x + n }
""", "cannot be applied to int? and int")
