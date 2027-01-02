"""Object lifetime, transfers and construction failure."""


def verify(run, reject):
    resource = """
var events = 0
struct Resource(val id: int) {
    ~Resource() { events = events * 10 + id }
}
"""
    run(resource + """
fun scope() {
    val a = Resource(1)
    val b = move a
    val a = Resource(2)
    if (events != 0) events = 9
}
fun main(): int {
    scope()
    return events
}
""", status=21)
    run(resource + """
fun make(): Resource { return Resource(3) }
fun scope() {
    var a = Resource(1)
    a = Resource(2)
    val b = make()
}
fun main(): int {
    scope()
    return events
}
""", status=132)
    run(resource + """
struct Pair(val first: Resource, val last: Resource) {
    ~Pair() { events = events * 10 + 3 }
}
fun example() { val p = Pair(Resource(1), Resource(2)) }
fun main(): int {
    example()
    if (events != 321) return 1
    return 0
}
""")
    run(resource + """
enum Failed { here }
struct Pair {
    val first: Resource
    val last: Resource
    Pair(x: int) {
        first = Resource(4)
        if (x > 0) throw Failed.here
        last = Resource(5)
    }
    ~Pair() { events = 99 }
}
fun main(): int {
    try { val pair = Pair(1) } catch (Failed.here) { return events }
    return 1
}
""", status=4)
    run(resource + """
class Outer(val member: Resource) { ~Outer() { events = 1 } }
fun exercise() {
    val outer = Outer(Resource(2))
    val other = outer
}
fun main(): int {
    exercise()
    return events
}
""", status=12)
    run("""
var count = 0
struct Buffer {
    val id: int
    Buffer(n: int) { id = n }
    Buffer(view other: Buffer) { id = other.id + 1 }
    Buffer(move other: Buffer) { id = other.id + 2 }
    ~Buffer() { count = count * 10 + id }
}
fun exercise() {
    val a = Buffer(1)
    val b = a
    val c = move a
}
fun main(): int {
    exercise()
    return count
}
""", status=32)
    run("""
struct Buffer(val id: int) {
    explicit Buffer(view other: Buffer) { id = other.id + 1 }
}
fun main(): int { val a = Buffer(3); val b = Buffer(a); return b.id }
""", status=4)
    run("""
var count = 0
struct Buffer(val id: int) {
    Buffer(view other: Buffer) = default
    ~Buffer() { count += id }
}
fun exercise() { val a = Buffer(3); val b = a }
fun main(): int { exercise(); return count }
""", status=6)
    run("""
struct Fixed {
    Fixed() {}
    Fixed(view other: Fixed) = delete
    Fixed(move other: Fixed) = delete
}
fun make(): Fixed { return Fixed() }
fun main(): int { val fixed = make(); return 0 }
""")
    run("""
enum Failed { here }
struct Data(val id: int) {
    Data(view other: Data) {
        if (other.id == 2) throw Failed.here
        id = other.id
    }
}
fun main(): int {
    var original = Data(1)
    val bad = Data(2)
    try { original = bad } catch (Failed.here) { return original.id }
    return 9
}
""", status=1)
    run("""
var count = 0
class Child(val id: int) { ~Child() { count += id } }
struct Holder(val child: Child)
fun exercise() {
    var a = Holder(Child(1))
    val b = a
    a = Holder(Child(2))
    if (b.child.id != 1 || count != 0) count = 50
}
fun main(): int { exercise(); return count }
""", status=3)
    reject(resource + "fun test() { val a = Resource(1); val b = a }", "cannot be copied")
    reject(resource + "fun test() { var a = Resource(1); val b = move a; a = Resource(2) }", "after it was moved")
    reject(resource + "fun test(ok: bool): int { val a = Resource(1); if (ok) { val b = move a }; return a.id }", "after it was moved")
    reject("struct X(val n: int) { X(move other: X) = delete } fun test() { val a = X(1); val b = move a }", "cannot be moved")
    reject("struct X(val n: int) { explicit X(view other: X) { n = other.n } } fun test() { val a = X(1); val b = a }", "cannot be copied")
    reject("struct X(val n: int) { X(view other: X) = delete } fun test() { val a = X(1); val b = X(a) }", "cannot be copied")
    reject("enum E { bad } struct X(val n: int) { X(move other: X) { throw E.bad } }", "noexcept")
    run("""
var log = 0
enum Err { fail }
struct S(val id: int) {
    ~S() { log = log * 10 + id }
}
class C(val id: int) {
    ~C() { log = log * 10 + id }
}
fun fail(): int { throw Err.fail }
class X {
    val a: C
    val b: S
    val c: int
    X() { b = S(1); a = C(2); c = fail() }
    ~X() { log = 9 }
}
fun main(): int { try { val m = X() } catch (Err.fail) { return log }; return 0 }
""", status=21)
    run("""
var log = 0
enum Err { fail }
struct S(val id: int) {
    ~S() { log = log * 10 + id }
}
class C(val id: int) {
    ~C() { log = log * 10 + id }
}
fun fail(): int { throw Err.fail }
struct X {
    val a: S
    val b: S
    val c: int
    X(reverse: bool) {
        if (reverse) { b = S(1); a = S(2) }
        else { a = S(1); b = S(2) }
        c = fail()
    }
    ~X() { log = 9 }
}
fun main(): int {
    try { val m = X(false) } catch (Err.fail) { if (log != 21) return 91 }
    log = 0
    try { val m = X(true) } catch (Err.fail) { return log }
    return 0
}
""", status=21)
    run("""
var log = 0
enum Err { fail }
struct S(val id: int) {
    ~S() { log = log * 10 + id }
}
class C(val id: int) {
    ~C() { log = log * 10 + id }
}
fun fail(): int { throw Err.fail }
struct X {
    val a: S
    val b: S
    X(reverse: bool) {
        if (reverse) { b = S(1); a = S(2) }
        else { a = S(1); b = S(2) }
    }
}
fun go(reverse: bool) { val x = X(reverse); val y = move x }
fun main(): int {
    go(false)
    if (log != 21) return 91
    log = 0
    go(true)
    return log
}
""", status=21)
    run("""
var log = 0
enum Err { fail }
struct S(val id: int) {
    ~S() { log = log * 10 + id }
}
class C(val id: int) {
    ~C() { log = log * 10 + id }
}
fun fail(): int { throw Err.fail }
class X {
    val a: C
    val b: C
    X(reverse: bool) {
        if (reverse) { b = C(1); a = C(2) }
        else { a = C(1); b = C(2) }
    }
}
fun go(reverse: bool) { val x = X(reverse); val y = move x }
fun main(): int {
    go(false)
    if (log != 21) return 91
    log = 0
    go(true)
    return log
}
""", status=21)
    run("""
var log = 0
enum Err { fail }
struct S(val n: int) {
    S(view other: S) {
        if (other.n == 3) throw Err.fail
        n = other.n
        log = log * 10 + n
    }
    ~S() { log = log * 10 + n }
}
struct X {
    val a: S
    val b: S
    val c: S
    X(reverse: bool, last: int) {
        if (reverse) { b = S(1); a = S(2) }
        else { a = S(1); b = S(2) }
        c = S(last)
    }
}
fun exercise(flag: bool): int {
    val x = X(flag, 3)
    log = 0
    try { val y = x; return 2 }
    catch (Err.fail) { if (log != 1221) return 3 }
    return 0
}
fun main(): int {
    if (exercise(true) != 0 || log != 1221321) return 1
    if (exercise(false) != 0 || log != 1221321) return 2
    return 0
}
""")
    run("""
var log = 0
enum Err { fail }
struct S(val id: int) {
    ~S() { log = log * 10 + id }
}
class C(val id: int) {
    ~C() { log = log * 10 + id }
}
fun fail(): int { throw Err.fail }
struct X {
    var a: S
    var b: S
    X(flag: bool) {
        if (flag) a = S(1)
        b = S(2)
        a = S(3)
    }
}
fun run(flag: bool) { val x = X(flag) }
fun main(): int {
    run(false)
    if (log != 32) return 91
    log = 0
    run(true)
    return log
}
""", status=123)
    run("""
var log = 0
enum Err { fail }
struct S(val id: int) {
    ~S() { log = log * 10 + id }
}
class C(val id: int) {
    ~C() { log = log * 10 + id }
}
fun fail(): int { throw Err.fail }
struct X {
    val a: S
    val b: S
    X(i: int) { b = S(i); a = S(2) }
}
fun test(i: int){ val x = X(i) }
fun main(): int { test(1); if(sizeof(X) != sizeof(S)*2) return 2; return log }
""", status=21)
    run("""
var log = 0
enum Err { fail }
struct S(val id: int) {
    ~S() { log = log * 10 + id }
}
class C(val id: int) {
    ~C() { log = log * 10 + id }
}
fun fail(): int { throw Err.fail }
struct X {
    val a: S
    val b: S
    X(i: int) { b = S(i); a = S(2) }
    X() { a = S(1); b = S(2) }
}
fun test(i: int){ val x = X(i); val y = X() }
fun main(): int { test(1); return log == 2121 ? 0 : 1 }
""")
    fixed = """
struct Fixed {
    var address: usize = 0
    Fixed() { unsafe { address = ((&this as usize) % 18446744073709551615) } }
    Fixed(view other: Fixed) = delete
    Fixed(move other: Fixed) = delete
    fun same(): bool { unsafe { return address == ((&this as usize) % 18446744073709551615) } }
}

"""
    run(fixed + """
fun valid(f: Fixed): bool { unsafe { return f.address == ((&f as usize) % 18446744073709551615) } }
fun held(view f: Fixed): bool { unsafe { return f.address == ((&f as usize) % 18446744073709551615) } }
fun make(): Fixed { val x = Fixed(); return x }
fun optional(ok: bool): Fixed? { return while (ok) { break make() } }
class Base(var f: Fixed)
class Derived(var g: Fixed) : Base(make())
struct Box<T>(var item: T)
enum E { Full(item: Fixed), Empty }
fun main(): int {
    var a = Box<Fixed>(make())
    if (!a.item.same()) return 1
    val b = Derived(Fixed())
    if (!b.f.same() || !b.g.same()) return 2
    var p = optional(true)
    if (!p!!.same()) return 3
    mut ref f = Fixed()
    if (!f.same()) return 4
    if (!valid(Fixed()) || !held(make())) return 5
    val e: E = E.Full(make())
    return match(e) {
        E.Full -> held(item) ? 0 : 6
        E.Empty -> 7
    }
}
""")
    reject(fixed + "fun bad() { var f = Fixed(); f = Fixed() }", "cannot be moved")
    reject(fixed + "fun bad() { var f: Fixed? = null; f = Fixed() }", "cannot be moved")
    run("""
var log = 0
struct S(val id: int) { ~S() { log = log * 10 + id } }
struct X {
    var a: S
    var b: S
    X(flag: bool) {
        if (flag) { b = S(1); a = S(2) } else { b = S(3); a = S(4) }
    }
}
fun use(flag: bool) { val x = X(flag) }
fun main(): int {
    if (sizeof(X) != sizeof(S) * 2) return 1
    use(true)
    val first = log
    log = 0
    use(false)
    return first == 21 && log == 43 ? 0 : 2
}
""")
    run("""
var log = 0
struct S(val id: int) { ~S() { log = log * 10 + id } }
struct X {
    var a: S
    var b: S
    X(flag: bool) {
        if (flag) { b = S(1) } else { b = S(2) }
        a = S(3)
        if (flag) b = S(4)
    }
}
fun use(flag: bool) { val x = X(flag) }
fun main(): int {
    if (sizeof(X) != sizeof(S) * 2) return 1
    use(true)
    val first = log
    log = 0
    use(false)
    return first == 134 && log == 32 ? 0 : 2
}
""")
    run("""
var log = 0
struct S(val id: int) { ~S() { log = log * 10 + id } }
struct X {
    var a: S
    var b: S
    X(flag: bool) {
        if (flag) { a = S(1) } else { b = S(2) }
        a = S(3)
        b = S(4)
    }
}
fun use(flag: bool) { val x = X(flag) }
fun main(): int {
    use(true)
    val first = log
    log = 0
    use(false)
    return first == 143 && log == 234 ? 0 : 2
}
""")
    run("""
var events = 0
struct S(val id: int) {
    S(view src: S) { id = src.id; events = events * 10 + id }
    S(move src: S) { id = src.id; events = events * 10 + id }
}
struct X {
    val a: S
    val b: S
    X(flag: bool) {
        if (flag) { b = S(1); a = S(2) }
        else { a = S(3); b = S(4) }
    }
}
fun use(flag: bool) {
    val item = X(flag)
    val other = item
    val next = move item
}
fun main(): int {
    use(true)
    use(false)
    return events == 12123434 ? 0 : 1
}
""")
    run("""
import std.collections
var broken = 0
var moves = 0
var copies = 0
var drops = 0
struct Item {
    var address: usize = 0
    val n: int
    Item(n: int) {
        this.n = n
        unsafe { address = ((&this as usize) % 18446744073709551615) }
    }
    Item(view x: Item) {
        n = x.n
        copies += 1
        unsafe { address = ((&this as usize) % 18446744073709551615) }
    }
    Item(move x: Item) {
        n = x.n
        moves += 1
        unsafe { address = ((&this as usize) % 18446744073709551615) }
    }
    ~Item() {
        unsafe { if (address != ((&this as usize) % 18446744073709551615)) broken += 1 }
        drops += 1
    }
}
fun test(): int {
    val items = vector<Item>()
    val one = Item(1)
    items.push_back(move one)
    if (moves != 1) return 1
    items.reserve(16)
    items.push_back(items[0])
    if (copies != 1 || drops != 0) return 2
    items[0] = Item(2)
    if (drops != 1) return 3
    val old = items.pop_back()
    if (old.n != 1) return 4
    items.clear()
    if (drops != 2) return 5
    var slot = Item(3)
    slot = Item(4)
    Item(5)
    if (drops != 4 || slot.n != 4) return 6
    return 0
}
fun main(): int {
    val result = test()
    if (result != 0) return result
    if (drops != 6 || broken != 0) return 7
    return 0
}
""")

    guarded = """
var events = 0
enum Failure { before, after }
struct Part(val n: int) { ~Part() { events = events * 10 + n } }
fun check(fail: bool) { if (fail) throw Failure.before }
"""
    run(guarded + """
class Pair {
    val a: Part
    val b: Part
    Pair(reverse: bool) {
        try { check(reverse); a = Part(1); b = Part(2) }
        catch (Failure.before) { b = Part(1); a = Part(2); return this }
    }
}
fun test(reverse: bool) { val pair = Pair(reverse) }
fun main(): int {
    test(true)
    if (events != 21) return 1
    events = 0
    test(false)
    return events
}
""", status=21)
    run(guarded + """
struct Pair {
    val a: Part
    val b: Part
    Pair(reverse: bool) {
        try {
            if (reverse) throw Failure.before
            a = Part(1)
            throw Failure.after
        }
        catch (Failure.before) { b = Part(1); a = Part(2) }
        catch (Failure.after) { b = Part(2) }
    }
}
fun test(reverse: bool) { val pair = Pair(reverse) }
fun main(): int {
    test(true)
    if (events != 21) return 1
    events = 0
    test(false)
    return events
}
""", status=21)
    run(guarded + """
struct Pair {
    val a: Part
    val b: Part
    Pair(reverse: bool) {
        for (var i = 0; i < 1; i += 1) {
            if (reverse) { b = Part(1); a = Part(2); return }
        }
        a = Part(1)
        b = Part(2)
    }
}
fun test(reverse: bool) { val pair = Pair(reverse) }
fun main(): int {
    test(true)
    if (events != 21) return 1
    events = 0
    test(false)
    return events
}
""", status=21)
    reject(guarded + """
struct Pair {
    val a: Part
    val b: Part
    Pair(fail: bool) {
        try { a = Part(1); check(fail); b = Part(2) }
        catch (Failure.before) { a = Part(1); b = Part(2) }
    }
}
""", "already initialized")
    reject(guarded + """
struct Pair {
    val a: Part
    val b: Part
    Pair(fail: bool) {
        try { check(fail); a = Part(1); b = Part(2) }
        catch (Failure.before) { b = Part(2) }
    }
}
""", "every normal exit")
    reject("class X(val n: int) { X(n: int, other: X) : this(n) { if (n > 0) return other } }", "object being initialized")
    reject("class X { val n: int; X(skip: bool) { if (skip) return; n = 42 } }", "every normal exit")
    run(fixed + """
class Basket { val items: Fixed[2] }
struct Box { val items: Fixed[2] }
fun wrap_fixed(): Fixed? = Fixed()
fun held(view f: Fixed): bool { unsafe { return f.address == ((&f as usize) % 18446744073709551615) } }
fun main(): int {
    val a: Fixed[2] = {Fixed(), Fixed()}
    val b = {Fixed(), Fixed()}
    val c = {wrap_fixed(), wrap_fixed()}
    val d = Box({Fixed(), Fixed()})
    val e = Basket({Fixed(), Fixed()})
    if (!held(a[1]) || !held(b[0]) || !held(c[1]!!)) return 1
    if (!held(d.items[1]) || !held(e.items[1])) return 2
    return 42
}
""", status=42)
    prefix = resource + """
enum Failure { stopped }
fun load(x: int): Resource {
    if (x == 9) throw Failure.stopped
    return Resource(x)
}
fun wrap(x: int): Resource? = load(x)
fun test(stop: bool) {
    %s
}
fun main(): int {
    try { test(true) } catch { return events }
    return events
}
"""
    for body in (
        "val a: Resource[3] = { Resource(1), Resource(2), load(9) }",
        "val a = { Resource(1), Resource(2), load(9) }",
        "val a = { wrap(1), wrap(2), wrap(9) }",
        "val a: Resource[3] = { Resource(1), Resource(2), stop ? return : Resource(3) }",
        "val a = { wrap(1), wrap(2), stop ? return : wrap(3) }",
        "val a = { wrap(1), try { wrap(9) } catch { wrap(2) } }",
        "val a: Resource[2] = { Resource(1), while (true) { break Resource(2) } }",
        "val a = { Resource(1), Resource(2) }; ref r = a[1]; if (r.id != 2) events = 1",
        "ref r = { Resource(1), Resource(2) }[1]; if (r.id != 2 || events != 0) events = 1",
    ):
        run(prefix % body, status=21)
    run(prefix % "while (stop) { val a = { wrap(1), stop ? break : wrap(2) } }", status=1)
    reject(prefix % "val a = { Resource(1), Resource(2) }; val r = a[1]", "cannot be copied")
    run("""
var events = 0
struct Item(val id: int) {
    Item(view other: Item) : this(other.id) {}
    ~Item() { events = events * 10 + id }
}
fun test() {
    val a = { Item(1), Item(2) }
    val r = a[1]
}
fun main(): int { test(); return events }
""", status=221)
    run(resource + """
enum Entry { Full(item: Resource), Empty }
fun read(view e: Entry): int = match(e) {
    Entry.Full -> item.id
    Entry.Empty -> 0
}
fun test() {
    val a = { Entry.Full(Resource(1)), Entry.Empty, Entry.Full(Resource(2)) }
    if (read(a[2]) != 2 || read(a[1]) != 0) events = 1
}
fun main(): int { test(); return events }
""", status=21)

    # A handler observes the state at the throwing operand. Named arguments
    # can place that operand on either side of a destructive move.
    throwing = resource + """
enum Err { early, late }
fun before(yes: bool): int { if (yes) throw Err.early; return 0 }
fun after(yes: bool) { if (yes) throw Err.late }
fun take(x: Resource, flag: int): int = x.id + flag
fun test(yes: bool): int {
    val x = Resource(4)
    %s
}
fun main(): int {
    val r = test(true)
    return events * 10 + r
}
"""
    for body in (
        "try { before(yes); val a = move x; after(yes) } catch (Err.early) { return x.id } catch (Err.late) { return 0 }; return 1",
        "try { take(flag: before(yes), x: move x) } catch (Err.early) { return x.id }; return 1",
        "return try { take(flag: before(yes), x: move x) } catch (Err.early) { x.id }",
        "val a = false && take(move x, 0) == 0; val b = true || take(move x, 0) == 0; return x.id",
        "val a: int? = 1; val b = a ?: take(move x, 0); return x.id",
    ):
        run(throwing % body, status=44)
    for body in (
        "try { val a = move x; before(yes) } catch (Err.early) { return x.id }; return 1",
        "try { take(move x, before(yes)) } catch (Err.early) { return x.id }; return 1",
        "return try { take(move x, before(yes)) } catch (Err.early) { x.id }",
        "val a = yes && take(move x, 0) == 0; return x.id",
        "val a: int? = null; val b = a ?: take(move x, 0); return x.id",
    ):
        reject(throwing % body, "after it was moved")
    run("""
var drops = 0
struct R(val n: int) { ~R() { drops += n } }
fun main(): int { { val a: R?[3] = {R(20), null, R(22)}; if (a[0]!!.n != 20 || a[1].has_value) return 1 }; return drops }
""", status=42)
    run("""
var drops = 0
class User(val i: int) { ~User() { drops = drops * 10 + i } }
fun main(): int {
  {
    var users: User?[2] = {User(4), null}
    users[1] = users[0]
    users[0] = User(2)
    if (drops != 0 || users[1]!!.i != 4) return 1
    users[1] = null
    if (drops != 4) return 2
  }
  return drops
}
""", status=42)
    run("""
var drops = 0
struct R(val i: int) { ~R() { drops = drops * 10 + i } }
fun main(): int {
    {
        var a: R?[2] = {R(4), null}
        a[0] = null
        if (drops != 4) return 1
        a[1] = R(2)
    }
    return drops
}
""", status=42)
    run("""
var drops = 0
struct R { ~R() { drops++ } }
fun main(): int { if(drops != 0) return 2; { val x=R() }; if (drops != 1) return 1; return 42 }
""", status=42)
    reject("""
var drops = 0
struct R { ~R() { drops++ } }
pure fun bad(): int { val r = R(); return 42 }
""", "pure functions cannot")
    reject("""
var drops = 0
struct R { ~R() { drops++ } }
pure fun bad(): int { R(); return 42 }
""", "pure functions cannot")
    reject("""
var drops = 0
struct R { ~R() { drops++ } }
struct Pair { val a:R }
pure fun bad(): int { val p = Pair(R()); return 42 }
""", "pure functions cannot")
    run("""
var drops = 0
struct R { ~R() { drops++ } }
fun main(): int { if(drops != 0) return 2; val x=do {val y=R(); 2}; if (drops != 1) return 1; return 40 + x }
""", status=42)
    run("""
var drops = 0
struct R { ~R() { drops++ } }
pure fun make(): R = R()
fun main(): int { { val r = make() }; return 41 + drops }
""", status=42)
    run("""
var count = 0
class Box(val n: int) { ~Box() {count += n} }
fun make(n: int): Box = Box(n)
fun main(): int {
    var i = 0
    while (i < 6) {
        val x = make(i)
        i += 1
    }
    return count
}
""", status=15)
    run("""
var count = 0
enum Failure { here }
class Box(val n: int) { init { if (n < 0) throw Failure.here } ~Box() { count += n } }
fun main(): int {
    try {
        val x = Box(42)
        val z = Box(-1)
        return 1
    }
    catch (Failure.here) {return count}
}
""", status=42)
    run("""
var count = 0
class Box(val n: int) { ~Box() { count += n } }
var saved: Box? = null
fun take(x: Box) { saved = x }
fun main(): int {
    { val x = Box(42); take(x) }
    if (count != 0) return 1
    saved = null
    return count
}
""", status=42)
    run("""
var count = 0
class Box(val n: int) { ~Box() {count = count*10+n} }
fun main(): int {
    {
        val a = Box(2)
        val b = Box(4)
        val c = a
    }
    return count
}
""", status=42)
    reject("""
var events = 0
struct Resource(val n: int) {
    ~Resource() { events = events * 10 + n }
}
fun bad(x: int?): int {
    val r = Resource(8)
    val out = while (true) { val a = x ?: break move r; break Resource(1) }
    return r.n
}
""", "after it was moved")
    reject("""
var events = 0
struct Resource(val n: int) {
    ~Resource() { events = events * 10 + n }
}
fun f(yes: bool): int {
    val r = Resource(8)
    val out = while (true) {
        val a = do { val copy = move r; if (yes) break 42; 0 }
        break 0
    }
    return r.n
}
""", "after it was moved")
    run("""
var events = 0
struct Resource(val n: int) {
    ~Resource() { events = events * 10 + n }
}
fun main(): int {
    {
        val r = Resource(2)
        val out = while (true) { val x = Resource(4); val a = true ? break move r : 0 }
        if(events != 4 || out.n != 2) return 1
    }
    return events
}
""", status=42)
    run("""
var events = 0
struct Resource(val n: int) {
    ~Resource() { events = events * 10 + n }
}
fun main(): int {
    {
        val out = while (true) {
            val r = Resource(2)
            val x = Resource(4)
            val y = do { val v=if(true) {break move r} else 3; v }
        }
        if(events != 4 || out.n != 2) return 1
    }
    return events
}
""", status=42)
    run("""
var count = 0
struct R(val n: int) {~R() {count = count * 10 + n}}
fun main(): int { val r = while(true) { val x = R(4); val v = true ? break 2 : 0 }; return count*10+r }
""", status=42)
    run("""
var count = 0
struct R(val n: int) {~R() {count = count * 10 + n}}
fun main(): int { val r = while(true) {val x = R(2); val v = do {val y=R(4); val z = true ? break 10 : 0; z} }; return count }
""", status=42)
    run("""
var count = 0
struct R(val n: int) {~R() {count = count * 10 + n}}
fun main(): int { for(i in 0..<2) { val x=R(i==0 ? 4 : 2); val n = true ? continue : 1 }; return count }
""", status=42)
    run("""
var log = 0
enum Failure { stopped }
struct Item {
    var address: usize = 0
    val n: int
    Item(n: int) {
        this.n = n
        unsafe { address = (&this as usize) % 18446744073709551615 }
    }
    Item(view other: Item) = delete
    Item(move other: Item) = delete
    ~Item() { log = log * 10 + n }
}
fun held(view item: Item): bool {
    unsafe { return item.address == ((&item as usize) % 18446744073709551615) }
}
fun fail(): Item { throw Failure.stopped }
class Row(val cells: Item[2] = {Item(1), Item(2)}, val last: Item = Item(3))
struct Table {
    val cells: Item[2] = {Item(1), Item(2)}
    val last: Item = fail()
}
fun check(): int {
    val row = Row()
    if (log != 0 || !held(row.cells[0]) || !held(row.cells[1])) return 1
    return 0
}
fun partial() { val row = Row(last: Item(1), cells: {Item(2), fail()}) }
fun later() { val table = Table() }
fun main(): int {
    if (check() != 0 || log != 321) return 1
    log = 0
    try { partial() } catch { if (log != 21) return 2 }
    log = 0
    try { later() } catch { if (log != 21) return 3 }
    return 42
}
""", status=42)

    pool = """
import std.collections
import std.memory.allocator
var log = 0
var broken = 0
enum Failure { early }
struct Pool {
    val id: int
    var position: usize = 0
    Pool(number: int) {
        if (number == -1) throw Failure.early
        id = number
        unsafe { position = (&this as usize) % 18446744073709551615 }
    }
    Pool(move p: Pool) {
        id = p.id
        unsafe { position = (&this as usize) % 18446744073709551615 }
    }
    Pool(view p: Pool) {
        if (p.id == 3) throw Failure.early
        id = p.id
        unsafe { position = (&this as usize) % 18446744073709551615 }
    }
    noexcept fun allocate(n: usize): int* {
        unsafe { if (position != (&this as usize) % 18446744073709551615) broken += 1 }
        return allocator<int>().allocate(n)
    }
    unsafe noexcept fun deallocate(ptr: int*, n: usize) {
        log = log * 10 + 4
        unsafe {
            if (position != (&this as usize) % 18446744073709551615) broken += 1
            allocator<int>().deallocate(ptr, n)
        }
    }
    ~Pool() {
        unsafe { if (position != (&this as usize) % 18446744073709551615) broken += 1 }
        log = log * 10 + id
    }
}
"""
    run(pool + """
fun make(): vector<int, Pool> {
    val items = vector<int, Pool>(Pool(2))
    items.push_back(42)
    return items
}
fun consume() {
    val items = make()
    val alias = items
    if (alias[0] != 42 || log != 0) broken += 1
    items.reserve(8)
    if (log != 4) broken += 1
}
fun main(): int {
    consume()
    if (broken != 0 || log != 442) return 1
    return 42
}
""", status=42)

    run(pool + """
fun consume() {
    val local = Pool(2)
    val items = vector<int, Pool>(move local)
    items.push_back(1)
}
fun fail() {
    val local = Pool(3)
    try { val items = vector<int, Pool>(local); broken += 1 } catch(e: Failure) {}
    try { val items = vector<int, Pool>(Pool(-1)); broken += 1 } catch(e: Failure) {}
    if (log != 0) broken += 1
}
fun main(): int {
    fail()
    if (log != 3) return 1
    log = 0
    consume()
    if (broken != 0) return 2
    return log
}
""", status=42)

    allocator = """
import std.collections
import std.memory.allocator
var events = 0
struct Pool {
    noexcept fun allocate(n: usize): int* = allocator<int>().allocate(n)
    unsafe noexcept fun deallocate(p: int*, n: usize) {
        unsafe { allocator<int>().deallocate(p, n) }
    }
"""
    run(allocator + """
    Pool(n: int = 4) { events = events * 10 + n }
    ~Pool() { events = events * 10 + 2 }
}
fun consume() {
    val items = vector<int, Pool>()
    items.push_back(1)
}
fun main(): int {
    consume()
    return events
}
""", status=42)
    run(allocator + """
    val backing: Resource
}
class Resource() { ~Resource() { events += 42 } }
fun consume() {
    val pool = Pool(Resource())
    val items = vector<int, Pool>(pool)
    items.push_back(1)
}
fun main(): int {
    consume()
    return events
}
""", status=42)
    reject(allocator + """
    ref borrowed: int
}
fun leak(): vector<int, Pool> {
    val local = 42
    return vector<int, Pool>(Pool(ref local))
}
""", "cannot contain non-owning reference fields")
    run("""
var total = 0
var copies = 0
struct Item(val n: int) {
    Item(view old: Item) { n = old.n; copies += 1 }
    ~Item() { total += n }
}
fun check() {
    val original: Item[2]? = {Item(1), Item(2)}
    val erased: object = original
    val copy = erased as? Item[2]?
    val moved = move copy
}
fun main(): int {
    check()
    if (copies != 4 || total != 9) return 1
    return 42
}
""", status=42)

    run(r"""
var drops = 0
class payload(val number: int) {
    ~payload() { drops += 1 }
}
struct pair(val left: payload, val right: payload, val level: int)
class source {
    mut var item = pair(payload(17), payload(23), 2)
}
fun change(input: source) { input.item = pair(payload(28), payload(34), 1) }
forceinline fun inspect(value: pair, threshold: int, input: source): int {
    val score = value.level > 1 ? value.level + 1 : value.level
    if (score < threshold) return 0
    change(input)
    return value.left.number + value.right.number
}
fun replace(input: source): bool {
    input.item = pair(payload(4), payload(5), 3)
    return drops != 2
}
forceinline fun guarded(value: pair, input: source): int {
    if (replace(input)) return -1
    return value.left.number + value.right.number
}
fun exercise(): int {
    val input = source()
    for (var i = 0; i < 128; i += 1) {
        if (inspect(input.item, 4, input) != 0 || drops != 0) return 1
    }
    if (inspect(input.item, 3, input) != 40 || drops != 2) return 2
    if (guarded(input.item, input) != 62 || drops != 4) return 3
    return 0
}
fun main(): int {
    val status = exercise()
    if (status != 0) return status
    return drops == 6 ? 0 : 4
}
""")

    run(r"""
var disposed = 0
var closed = 0
enum Exit { failure }
class Owner(val id: int) {
    fun open(fail: bool): Handle {
        if (fail) throw Exit.failure
        return Handle(this)
    }
    ~Owner() { disposed += id }
}

struct Handle(val owner: Owner) {
    Handle(view other: Handle) = delete
    ~Handle() { closed += owner.id }
}

fun escape(stop: int): Handle {
    val owner = Owner(5)
    for (var i = 0; i < 2; i += 1) {
        val handle = owner.open(false)
        if (i == stop) return move handle
    }
    throw Exit.failure
}

fun local(): int {
    val owner = Owner(3)
    for (var i = 0; i < 6; i += 1) {
        try {
            val handle = owner.open(i == 2)
            if (i == 3) throw Exit.failure
            if (i == 1) continue
            if (handle.owner.id != 3) return 1
        } catch (Exit.failure) {}
        if (disposed != 0) return 2
    }
    return 0
}

fun transfer(): int {
    val handle = escape(1)
    if (disposed != 3 || closed != 20 || handle.owner.id != 5) return 4
    return 0
}

fun main(): int {
    if (local() != 0 || closed != 15 || disposed != 3) return 3
    if (transfer() != 0 || closed != 25 || disposed != 8) return 5
    return 0
}
""")

    run(r"""
enum failure { early }

var drops = 0
class part(val value: int) {
    ~part() { drops += 1 }
}

class parts(val first: part, val last: part, val mark: uint64) {
    fun total(early: bool): int {
        if (early) throw failure.early
        if (this.mark != 0x123456789abcdef0) return -1
        return this.first.value + this.last.value
    }
}

fun make(i: int): parts = parts(part(i), part(i + 1), 0x123456789abcdef0)
fun borrow(items: parts, early: bool): int = items.total(early)

fun exercise(i: int): int {
    val items = make(i)
    val result = borrow(items, i % 4 == 1)
    if (drops != i * 2) return -2
    return result
}

fun main(): int {
    for (var i = 0; i < 100; i += 1) {
        try {
            if (exercise(i) != 2 * i + 1 || i % 4 == 1) return 1
        } catch {
            if (i % 4 != 1) return 2
        }
        if (drops != i * 2 + 2) return 3
    }
    return 0
}
""")
