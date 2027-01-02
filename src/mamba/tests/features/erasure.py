def verify(run, reject):
    run("""
struct Point(val x: int, val y: int)
struct Big(val a: Point, val b: Point)
class X(val n: int)
fun inspect(view o: object): int {
    if (o is int) return o as int
    if (o is X) return (o as X).n
    if (o is Big) return (o as Big).b.y
    return 0
}
fun main(): int {
    val one: object = 42
    if (one !is int || one is X || inspect(one) != 42) return 1
    val two = object(X(19))
    if (inspect(two) != 19 || ((two as? X)?.n ?: 0) != 19) return 2
    val big = Big(Point(0, 1), Point(2, 3))
    val three: object = big
    val four = three
    if (inspect(three) != 3 || inspect(four) != 3 || inspect(big) != 3) return 3
    if (inspect(17) != 17) return 4
    if (sizeof(object) != sizeof(void*) * 2) return 5
    return 0
}
""")
    run("""
var released = 0
var copied = 0
struct Resource(val n: int) {
    Resource(view other: Resource) { n = other.n; copied += 1 }
    ~Resource() { released += 1 }
}
fun count(view r: object): bool = r is Resource
fun use(): int {
    val res = Resource(7)
    if (!count(res) || copied != 0) return 1
    val obj: object = res
    if (!count(obj) || copied != 1) return 2
    val another = obj
    if (copied != 2) return 3
    if ((another as Resource).n != 7) return 4
    if (copied != 3 || released != 1) return 5
    return 0
}
fun main(): int {
    val test = use()
    if (test != 0) return test
    if (released != 4) return 6
    return 0
}
""")
    run("""
fun main(): int {
    var value: object = 42
    val p: object* = &value
    unsafe {
        val raw = p as void*
        val restored = raw as object*
        if ((*restored) !is int) return 1
        if ((*restored) as int != 42) return 2
    }
    return 0
}
""")
    reject("fun bad(a: object, b: object): bool = a == b")
    reject("fun bad(p: object*): void* = p as void*", "unsafe")
    reject("fun bad(p: void*): object* = p as object*", "unsafe")
    reject("""
struct Unique(val n: int) { Unique(view other: Unique) = delete }
fun bad(): object { val x = Unique(1); return move x }
""", "copyable")
    run("""
struct Unique(val n: int) { Unique(view other: Unique) = delete }
fun inspect(view o: object): bool = o is Unique
fun main(): int {
    val x = Unique(1)
    ref o: object = x
    if (inspect(x) && o is Unique) return 0
    return 1
}
""")
    run("""
import std.collections
var log = 0
class X(val n: int) { ~X() { log = log * 10 + n } }
struct Triple(val a: int, val b: int, val c: int)
fun test(): int {
    val v = vector<object>()
    v.push_back(42)
    v.push_back(X(1))
    val object: object = Triple(1, 2, 3)
    v.push_back(object)
    v.push_back(X(2))
    v.reserve(30)
    if (v[0] as int != 42 || (v[1] as X).n != 1 || (v[2] as Triple).c != 3) return 1
    if ((object as Triple).b != 2) return 2
    v[1] = X(3)
    if (log != 1) return 3
    v.clear()
    if (log != 123) return 4
    v.push_back(X(4))
    return 0
}
fun main(): int {
    val n = test()
    if (n != 0) return n
    if (log != 1234) return 5
    return 0
}
""")
    run("""
struct U(val n: int) { U(view other: U) = delete }
fun read(view x: object): bool = x is U
fun copy(view x: object): int { val y = x; return y as int }
fun set(mut ref o: object) { o = 42 }
fun main(): int {
    val u = U(1)
    ref borrowed: object = u
    if (!read(borrowed) || copy(17) != 17) return 1
    var o: object = 3
    set(ref o)
    return o as int
}
""", status=42)
    run("""
var copies = 0
var drops = 0
struct Packet<T>(val data: T) {
    Packet(view other: Packet<T>) { data = other.data; copies += 1 }
    ~Packet() { drops += 1 }
}
fun clone(ref item: object): object = item
fun test() {
    val x = Packet<int>(42)
    ref view_of_x: object = x
    val copy = clone(ref view_of_x)
}
fun main(): int {
    test()
    if (copies != 1 || drops != 2) return 1
    return 0
}
""")
    run("""
enum Failure { copy, source }
var drops = 0
var copies = 0
struct Resource(val n: int) {
    Resource(view other: Resource) {
        n = other.n
        copies += 1
        if (n == 7) throw Failure.copy
    }
    ~Resource() { drops += 1 }
}
fun clone(ref obj: object): object = obj
noexcept fun checked(ref obj: object): Resource? = obj as? Resource
fun source(): object { throw Failure.source }
fun test(): int {
    val r = Resource(7)
    try { val copy = clone(ref r); return 1 }
    catch (Failure.copy) {}
    if (checked(ref r).has_value) return 2
    try { val other = r as object; return 3 }
    catch (Failure.copy) {}
    if ((r as? object).has_value) return 4
    try { val obj = source() as? Resource; return 5 }
    catch (Failure.source) {}
    if (copies != 4 || drops != 0) return 6
    return 0
}
fun main(): int {
    val result = test()
    if (result != 0) return result
    if (drops != 1) return 7
    return 0
}
""")
    run("""
var broken = 0
var drops = 0
var copies = 0
struct Fixed {
    var address: usize = 0
    Fixed() { unsafe { address = ((&this as usize) % 18446744073709551615) } }
    Fixed(view other: Fixed) { unsafe { address = ((&this as usize) % 18446744073709551615) }; copies += 1 }
    Fixed(move other: Fixed) = delete
    fun same(): bool { unsafe { return address == ((&this as usize) % 18446744073709551615) } }
    ~Fixed() { if (!same()) broken += 1; drops += 1 }
}
fun make():Fixed = Fixed()
struct Source(val n: int) {
    explicit operator(value: Source): Fixed = Fixed()
}
fun test() {
    val a: object = make()
    val b = a
    val c = b as Fixed
    val d = a as? Fixed
    val e = Fixed() as object
    val f = Source(0) as? Fixed
}
fun main(): int {
    test()
    if (broken != 0 || copies != 4 || drops != 7) return 1
    return 0
}
""")
    run("""
struct Point(val x: int, val y: int)
noalloc fun pack(p: Point): object = p
noalloc fun pack_int(i: int): object = i as object
fun main(): int {
    val p = pack(Point(20,22)) as Point
    return pack_int(p.x + p.y) as int
}
""", status=42)
    reject("""
struct Big(val a: int, val b: int, val c: int)
noalloc fun box(x: Big): object = x
""", "noalloc")
    reject("""
struct Big(val a: int, val b: int, val c: int)
noalloc fun box(x: Big): object = x as object
""", "noalloc")
    reject("""
noalloc fun clone(ref x: object): object = x
""", "noalloc")
    reject("""
struct Unique(val id: int) { Unique(view source: Unique) = delete }
fun invalid() { val a = Unique(1); ref b: object = a; val c = b }
""", "copyable")
    reject("""
struct Unique(val id: int) { Unique(view source: Unique) = delete }
fun read(view x: object) { val copy = x }
fun forward(view x: object) { read(x) }
fun invalid() { val a = Unique(1); forward(a) }
""", "copyable")
    reject("""
struct Unique(val id: int) { Unique(view source: Unique) = delete }
fun select(ref x: object): ref object = ref x
fun invalid() { val a = Unique(1); ref b = select(ref a); val c = b }
""", "copyable")
    reject("""
struct Unique(val id: int) { Unique(view source: Unique) = delete }
struct Box(ref item: object)
fun invalid() { val a = Unique(1); val b = Box(ref a); val c = b.item }
""", "copyable")
    reject("""
struct Unique(val id: int) { Unique(view source: Unique) = delete }
interface Reader { fun read(view x: object): int }
class A() : Reader { override fun read(view x: object): int { val copy = x; return 1 } }
fun invalid(r: Reader): int { val a = Unique(1); return r.read(a) }
fun main(): int = invalid(A())
""", "copyable")
    reject("""
fun replace(mut ref x: object) { x = 42 }
fun invalid() { var x = 17; replace(ref x) }
""", "direct binding requires")
    run("""
var drops = 0
var copies = 0
enum Failure { denied }
struct Base(val n: int) { virtual fun read(): int = n }
struct Item<T> : Base {
    val extra: T
    Item(n: int, extra: T) : super(n) { this.extra = extra }
    Item(view old: Item<T>) : super(old.n) {
        extra = old.extra
        copies += 1
        if (n == 7) throw Failure.denied
    }
    override fun read(): int = n + extra
    ~Item() { drops += 1 }
}
fun clone(ref o: object): object = o
fun clone_base(view b: Base): object = clone(ref b)
fun own(view b: Base): object = (b)
fun checked(view b: Base): object? = b as? object
fun exercise(): int {
    val item = Item<int>(20, 22)
    ref b: Base = item
    ref o: object = (b)
    if (o !is Item<int>) return 1
    val a = clone_base(item)
    val c = own(b)
    val d = checked(b)!!
    if (a !is Item<int> || c !is Item<int> || d !is Item<int>) return 2
    if (copies != 3 || drops != 0) return 3
    val bad = Item<int>(7, 2)
    if (checked(bad).has_value) return 4
    try { val e = own(bad); return 5 }
    catch (Failure.denied) {}
    try { val f = clone_base(bad); return 6 }
    catch (Failure.denied) {}
    if (copies != 6 || drops != 0) return 7
    return 0
}
fun main(): int {
    val e = exercise()
    if (e != 0) return e
    if (drops != 5) return 10 + drops
    return 42
}
""", status=42)
    run("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    Derived(view other: Derived) = delete
    override fun get(): int = x + y
}
fun inspect(view o: object): bool = o is Derived
fun via_base(view b: Base): bool = inspect(b)
fun clone(ref o: object): object = o
fun main(): int {
    val item = Derived(1,41)
    if (!via_base(item)) return 1
    val i = 42
    return clone(ref i) as int
}
""", status=42)
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    Derived(view other: Derived) = delete
    override fun get(): int = x + y
}
fun clone(ref a: object): object = a
fun identity(ref x: Base): ref Base = ref x
fun copy(view b: Base): object = clone(ref identity(ref b))
fun main(): int {
    val item = Derived(1,41)
    val c = copy(item)
    if (c !is Derived) return 1
    return 42
}
""", "copyable")
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    Derived(view other: Derived) = delete
    override fun get(): int = x + y
}
fun clone(ref a: object): object = a
fun copy(view b: Base): object = b as object
fun main(): int {
    val item = Derived(1,41)
    val c = copy(item)
    if (c !is Derived) return 1
    return 42
}
""", "copyable")
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    Derived(view other: Derived) = delete
    override fun get(): int = x + y
}
fun clone(ref a: object): object = a
fun copy(view b: Base): object = clone(ref b)
fun main(): int {
    val item = Derived(1,41)
    ref o: object = (item)
    val c = clone(ref o)
    if (c !is Derived) return 1
    return 42
}
""", "copyable")
    run("""
struct Token<val V: double>(val n: int)
fun main(): int {
    val t = Token<1.0000001>(42)
    val o: object = t
    if (o is Token<1.0000002>) return 1
    if (o !is Token<1.0000001>) return 2
    return (o as Token<1.0000001>).n
}
""", status=42)
    run("""
struct Token<val V: float>(val n: int)
fun main(): int {
    val t = Token<1.0000001f>(42)
    val o: object = t
    if (o is Token<1.0000002f>) return 1
    if (o !is Token<1.0000001f>) return 2
    return (o as Token<1.0000001f>).n
}
""", status=42)
    run("""
struct Token<val V: double>(val n: int)
fun main(): int {
    val t = Token<0.0>(42)
    val o: object = t
    if (o is Token<-0.0>) return 1
    if (o !is Token<0.0>) return 2
    return (o as Token<0.0>).n
}
""", status=42)
    run("""
struct Token<val V: string>(val n: int)
fun main(): int {
    val t = Token<"str\\0abc">(42)
    val o: object = t
    if (o is Token<"str\\0bcd">) return 1
    if (o !is Token<"str\\0abc">) return 2
    return (o as Token<"str\\0abc">).n
}
""", status=42)
    run("""
struct Tag<T>(val n: int)
struct Pair<T, V>(val x: T, val y: V)
fun main(): int {
    val o: object = Tag<Pair<int, int>>(42)
    if (o is Tag<Pair<int, float>>) return 1
    return (o as Tag<Pair<int, int>>).n
}
""", status=42)
    run("""
struct Token<val S: string, val T: string>(val n: int)
fun main(): int {
    val token: object = Token<"x\\", \\"y", "z">(42)
    if (token is Token<"x", "y\\", \\"z">) return 1
    return (token as Token<"x\\", \\"y", "z">).n
}
""", status=42)
    run("""
struct X<val N: int>(val x: int)
fun main(): int {
    val values = {X<1>(42)}
    val storage: object = values
    if (storage is X<2>[]) return 1
    if (storage !is X<1>[]) return 2
    val back = (storage as X<1>[])
    if (back.length == 0) return 2
    return back[0].x
}
""", status=42)
    run("""
fun main(): int {
    val c: int?[] = {42 as? int, 300 as? int}
    val d: int?[]? = c
    val o: object = d
    if (o !is int?[]? || o is int?[] || o is int[]?) return 1
    val back = (o as int?[]?)!!
    if (back.length == 0) return 2
    return back[0]!!
}
""", status=42)
    run("""
fun main(): int {
    var object: object = 42
    var small = 42
    val empty = null as int*
    unsafe {
        val raw = &object as void*
        val recovered = raw as? object*
        if (recovered == null || (*recovered!!) as int != 42) return 1
        val short: void* = &small
        if (short as? object* != null || &small as? object* != null) return 2
        val present = empty as? object*
        if (present == null || present!! != null) return 3
    }
    return 42
}
""", status=42)
    reject("""
fun leak(p: object*): void* = p
""", "expected void*")
    reject("""
fun leak(p: object*): void*? = p as? void*
""", "unsafe")
    reject("""
fun recover(p: void*): object*? = p as? object*
""", "unsafe")
    reject("""
fun bad(p: view object*): void* = unsafe (p as void*)
""", "cannot cast")
