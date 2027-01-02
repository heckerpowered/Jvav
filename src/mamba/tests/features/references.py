"""Reference identity, mutability, provenance and lifetime extension."""


def verify(run, reject):
    run("""
class Item(var value: int)
class Child(n: int) : Item(n)
struct Slot(val item: Item)
fun add(item: mut Item) { item.value += 2 }
fun main(): int {
    val item = Child(5)
    val slot = Slot(item)
    add(item)
    add(slot.item)
    return item.value
}
""", status=9)
    reject("class Item(var value: int)\nfun bad(item: mut Item) { item = Item(1) }")
    reject("class Item(var value: int)\nfun put(item: mut Item) { item.value = 1 }\nfun bad(item: view Item) { put(item) }")
    reject("class Item(var value: int)\nfun put(mut ref item: Item) { item = Item(1) }\nfun bad() { val item = Item(0); put(ref item) }")
    run("""
fun replace<T>(mut ref target: T, value: T) { target = value }
fun read(ref value: int): int { return value }
fun main(): int {
    var x = 1
    ref a = x
    mut ref b = x
    replace(ref b, 4)
    b += 1
    return read(ref a)
}
""", status=5)
    run("""
struct Point(var x: int, var y: int)
fun first(mut ref p: Point): mut ref int ensures result from p {
    return ref p.x
}
fun main(): int {
    var p = Point(1, 2)
    ref saved = p.x
    mut ref r = first(ref p)
    r += 3
    first(ref p) = 5
    return saved
}
""", status=5)
    run("""
class User(val id: int, var n: int)
fun swap(mut ref a: User, mut ref b: User) {
    val old = a
    a = b
    b = old
}
fun main(): int {
    var a = User(1, 10)
    var b = User(2, 20)
    val saved = a
    mut ref right = b
    swap(ref a, ref b)
    saved.n = 7
    if (a.id != 2 || b.id != 1 || right.n != 7) return 1
    right = User(3, 30)
    return b.n
}
""", status=30)
    run("""
fun select<T>(ref a: T, ref b: T, flag: bool): ref T
    ensures result from (flag ? a : b)
{
    if (flag) return ref a
    return ref b
}
fun main(): int {
    var x = 2
    var y = 3
    ref z = select(ref x, ref y, true)
    x = 7
    return z
}
""", status=7)
    run("""
struct Counter(mut ref value: int)
fun main(): int {
    var n = 0
    var a = Counter(ref n)
    var b = a
    a.value++
    b.value++
    var c = move a
    c.value++
    return n
}
""", status=3)
    run("""
var drops = 0
struct Guard(val value: int) { ~Guard() { drops += value } }
fun get(ref p: Guard): ref int { return ref p.value }
fun main(): int {
    {
        ref a = Guard(2)
        ref b = get(ref Guard(3))
        if (drops != 0 || a.value != 2 || b != 3) return 9
    }
    return drops
}
""", status=5)
    run("""
struct Point(var n: int)
fun main(): int {
    var p = Point(1)
    val b = p
    ref a = p
    p.n = 9
    return b.n + a.n
}
""", status=10)
    run("""
struct Point(var n: int) { mut var reads = 0 }
fun read(p: view Point): int { p.reads++; return p.n }
fun main(): int { val p = Point(4); return read(p) + p.reads }
""", status=5)
    run("""
fun ref(x: int): int = x
fun move(x: int): int = x
fun main(): int {
    val ref = 2
    val move = 3
    return ref + move
}
""", status=5)
    reject("fun bad(): ref int { var n = 1; return ref n }", "local storage")
    reject("fun bad(): ref int { ref x = 1; return ref x }", "local storage")
    reject("fun bad(ref n: int): ref int { return n }", "return ref")
    reject("fun bad(ref n: int): mut ref int { return ref n }", "return ref")
    reject("""
fun forward(ref x: int): ref int { return ref lookup(ref x) }
fun bad(): ref int {
    val local = 1
    return ref forward(ref local)
}
extern "C" fun lookup(ref x: int): ref int ensures result from x
""", "cannot depend on local storage")

    reject("""
var global = 1
fun locate(): ref int { return ref global }
fun bad(): int {
    val fn: () -> int = locate
    return fn()
}
""", "cannot use 'locate' as a function value")
    foreign = """
struct Record(val value: int)
extern "C" fun locate(ref data: Record): ref Record
"""
    reject(foreign + "fun read(ref r: Record): int = locate(ref r).value", "external function does not specify the source of the returned reference")
    reject(foreign + """
fun bad(): ref Record {
    val local = Record(42)
    unsafe { return ref locate(ref local) }
}
""", "cannot depend on local storage")
    for suffix in ("", "    ensures result from data\n"):
        reject(foreign + suffix + """
fun bad(): int {
    var local = Record(42)
    unsafe {
        ref r = locate(ref local)
        val other = move local
        return r.value
    }
}
""", "after it was moved")
    for signature in ("ref data: int): mut ref int", "data: int): ref int"):
        reject('extern "C" fun locate(' + signature + ' ensures result from data', "invalid reference source")

    reject("fun invalid(ref a: int, ref b: int): ref int ensures result from a { return ref b }", "declared source")
    reject("fun invalid(ref a: int, ref b: int, f: bool): ref int ensures result from (f ? a : b) { return ref a }", "declared source")
    reject("fun bad() { var n = 1; ref r = n; r = 2 }")
    reject("fun bad() { val n = 1; mut ref r = n; r = 2 }")
    reject("fun bad() { var n = 1; mut ref r = n; r = ref n }", "ref")
    reject("fun f(ref n: int) {} fun bad() { var n = 1; f(n) }", "ref")
    reject("fun f(n: int) {} fun bad() { var n = 1; f(ref n) }", "ref")
    reject("fun bad() { var n = 1; val& r = n }")
    reject("class User(var n: int)\nfun bad(u: view User) { val v = u; v.n = 2 }")
    reject("class User(var n: int)\nfun bad(u: view User): User { val v = u; return v }", "escape")
    reject("struct C(mut ref value: int)\nfun bad(): C { var n = 0; return C(ref n) }", "local storage")
    reject("struct C(mut ref value: int)\nfun bad(c: view C) { c.value = 8 }")
    reject("""
struct Guard(val n: int)
fun bad(): int {
    val x = Guard(3)
    ref r = x.n
    val other = move x
    return r
}
""", "moved")
    run("""
struct Point(var x: int)
fun choose(ref a: Point, ref b: Point, flag: bool): ref int ensures result from (flag ? a : b) {
    if (flag) return ref a.x
    return ref b.x
}
fun main(): int {
    var a = Point(1)
    var b = Point(2)
    ref r = choose(ref a, ref b, true)
    val c = move b
    a.x = 8
    return r
}
""", status=8)
    run("""
import std.collections
fun main(): int {
    val items = vector<int>()
    items.push_back(1)
    mut ref first = items[0]
    first += 4
    return items[0]
}
""", status=5)
    reject("""
import std.collections
fun main(): int {
    val items = vector<int>()
    items.push_back(1)
    ref r = items[0]
    items.reserve(100)
    return r
}
""", "replaced")
    run("""
fun main(): int {
    var a = 3
    mut ref b = a
    val x = b++
    val y = ++b
    return 10 * x + y
}
""", status=35)
    reject("""
class Item(var value: int)
fun foo(): int {
    var p = Item(3)
    ref n = p.value
    p = Item(42)
    return n
}
""", "replaced")
    reject("""
fun main(): int {
    var x: int? = 3
    ref r = x!!
    x = null
    return r
}
""", "replaced")

    vectors = """
import std.collections
fun reserve(items: mut vector<int>): int { items.reserve(64); return 42 }
fun forward(items: mut vector<int>): int {
    val alias = items
    return reserve(alias)
}
fun read(ref x: int, other: int): int = x + other
fun first(ref items: vector<int>): ref int = ref items[0]
fun add(mut ref x: int) { x += 1 }
fun main(): int {
    val items = vector<int>()
    items.push_back(1)
"""
    run(vectors + """
    add(ref items[0])
    return read(ref items[0], 40)
}
""", status=42)
    run(vectors + """
    ref r = items[0]
    var other = items
    other = vector<int>()
    other.reserve(42)
    items[0] = 42
    return r
}
""", status=42)
    run(vectors + """
    val alias = items
    ref r = first(ref items)
    alias[0] = 42
    val copy = r
    alias.clear()
    return copy
}
""", status=42)
    reject(vectors + "val alias = items; ref r = alias[0]; forward(items); return r }", "replaced")
    reject(vectors + "val alias = items; ref r = first(ref items); alias.clear(); return r }", "replaced")
    reject(vectors + "var other = vector<int>(); ref r = items[0]; if (items.size() > 0) other = items; other.clear(); return r }", "replaced")
    reject(vectors + "ref r = items[0]; return read(ref r, reserve(items)) }", "replaced")
    reject(vectors + "return read(ref items[0], reserve(items)) }", "invalidated")
    reject(vectors + "return read(ref first(ref items), forward(items)) }", "invalidated")
    run("""
struct Base(val n: int) { virtual fun read(): int = n }
struct Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
fun base(ref d: Derived): ref Base { return ref d }
fun main(): int {
    val d = Derived(41)
    ref b = base(ref d)
    return b.read()
}
""", status=42)
    run("""
class Base(val n: int) { virtual fun read(): int = n }
class Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
fun base(ref d: Derived): ref Base { return ref d }
fun main(): int {
    val d = Derived(41)
    ref b = base(ref d)
    return b.read()
}
""", status=42)
    reject("""
struct Base(val n: int) { virtual fun read(): int = n }
struct Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
fun base(mut ref d: Derived): mut ref Base { return ref d }
fun main(): int {
    var d = Derived(41)
    ref b = base(ref d)
    return b.read()
}
""", "a returned reference")
    reject("""
class Base(val n: int) { virtual fun read(): int = n }
class Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
fun base(mut ref d: Derived): mut ref Base { return ref d }
fun main(): int {
    var d = Derived(41)
    ref b = base(ref d)
    return b.read()
}
""", "a returned reference")
    run("""
struct Base(val n: int) { virtual fun read(): int = n }
struct Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
fun base(ref d: Derived): ref Base { return ref d }
fun main(): int {
    ref b = base(ref Derived(41))
    return b.read()
}
""", status=42)
    run("""
struct Base(val n: int) { virtual fun read(): int = n }
struct Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
fun base(ref d: Derived): ref Base { return ref d }
fun main(): int {
    val d = Derived(41)
    ref b = base(ref d)
    val o: object = b; return (o as Derived).read()
}
""", status=42)
    reject("""
struct Base(val n: int) { virtual fun read(): int = n }
struct Derived(n: int) : Base(n) { override fun read(): int = n + 1 }
fun base(ref d: Derived): ref object { return ref d }
fun main(): int {
    val d = Derived(41)
    ref b = base(ref d)
    return (b as Derived).read()
}
""", "a returned reference")
    reject("""
fun optional_ref(x: view int?): ref int? { return ref x }
fun bad(ref n: int): ref int? { return ref optional_ref(n) }
""", "local storage")
    run("""
fun optional_ref(x: view int?): ref int? { return ref x }
fun main(): int { val n = 42; ref r = optional_ref(n); return r ?: 1 }
""", status=42)
    reject("""
struct S(val n: int)
fun opt(x: view S?): ref S { return ref x!! }
fun bad(ref n: S): ref S { return ref opt(n) }
""", "local storage")
    reject("""
enum Msg { Data(n: int), Quit }
fun base(x: view Msg): ref Msg { return ref x }
fun bad(ref x: Msg.Data): ref Msg { return ref base(x) }
""", "local storage")
    reject("""
class User(var n: int)
fun bad(x: view User, flag: bool): User { val b = if (flag) x else User(1); return b }
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User?): User { val b = x ?: User(1); return b }
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User): User = do { val n = 1; x }
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User): User = try { x } catch { User(1) }
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User): User { ref a = alias(ref x); return a }
fun alias(ref x: User): ref User { return ref x }
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User): User { val a = x as User; return a }
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view Holder): User = x.value
struct Holder(val value: User)
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User[]): User { if(x.length == 0) return User(0); return x[0] }
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User, flag: bool) { val b = flag ? x : User(1); b.n = 5 }
""", "read-only")
    reject("""
class User(var n: int)
fun bad(x: view User?) { val b = x ?: User(1); b.n = 5 }
""", "read-only")
    reject("""
class User(var n: int)
fun indirect(ref y: User): User = y
fun forward(ref x: User): User = indirect(ref x)
fun bad(x: view User): User = forward(ref x)
""", "a view cannot escape")
    reject("""
class User(var n: int)
class Data(val u: User) { fun expose(): User = u }
fun bad(d: view Data): User = d.expose()
""", "a view cannot escape")
    reject("""
class User(var n: int)
class Data(val u: User) { view fun expose(): User = u }
""", "a view cannot escape")
    reject("""
class User(var n: int)
struct Data(val u: User)
fun bad(d: view Data?): User? = d?.u
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User): User = ((x as object) as User)
""", "a view cannot escape")
    reject("""
class User(var n: int)
fun bad(x: view User) { val y: object = x; (y as User).n++ }
""", "read-only")
    run("""
class User(var n: int)
fun read(ref x: User): int = x.n
fun get(x: view User): int = read(ref x)
fun main(): int = get(User(42))
""", status=42)
    run("""
class User(var n: int)
fun pick(ref a: User, ref b: User, flag: bool): ref User ensures result from (flag ? a : b) { if (flag) return ref a; return ref b }
fun get(x: view User, y: User): User = pick(ref x, ref y, false)
fun main(): int = get(User(1),User(42)).n
""", status=42)
    run("""
class User(var n: int)
fun get(x: view User): User = if (x.n == 0) User(42) else User(x.n + 1)
fun main(): int = get(User(41)).n
""", status=42)
    run("""
class User(var n: int)
fun get(x: view User?): int { val y = x ?: User(1); return y.n }
fun main(): int = get(User(42))
""", status=42)
    run("""
var drops = 0
struct Guard(val n: int) { Guard(view other: Guard) = default; ~Guard() { drops += 1 } }
fun opt(g: view Guard?): ref Guard { return ref g!! }
fun main(): int { { val g = Guard(40); ref s = opt(g); if (drops != 0 || s.n != 40) return 1 }; return 40 + drops }
""", status=42)
    run("""
var drops = 0
struct Guard(val n: int) { ~Guard() { drops += 1 } }
fun opt(g: view Guard?): ref Guard { return ref g!! }
fun main(): int { { ref s = opt(Guard(40)); if (drops != 0 || s.n != 40) return 1 }; return 41 + drops }
""", status=42)
    reject("""
fun bad(ref x: int, flag: bool): ref int { val y = 2; val b = do { if (flag) return ref y; 1 }; return ref x }
""", "local storage")
    reject("""
fun bad(ref x: int, flag: bool): ref int { val y = 2; val b = flag ? 1 : return ref y; return ref x }
""", "local storage")
    reject("""
fun bad(ref x: int, ref y: int, flag: bool): ref int ensures result from x { val b = do { if (flag) return ref y; 1 }; return ref x }
""", "declared source")
    reject("""
fun bad(ref x: int, ref y: int, flag: bool): ref int ensures result from x { val b = flag ? 1 : return ref y; return ref x }
""", "declared source")
    run("""
fun pick(ref x: int, ref y: int, flag: bool): ref int ensures result from (flag ? y : x) { val b = do { if (flag) return ref y; 1 }; return ref x }
fun main(): int { val a=40; val b=2; return pick(ref a,ref b,true) + pick(ref a,ref b,false) }
""", status=42)
    run("""
fun pick(ref x: int, ref y: int, flag: bool): ref int ensures result from (flag ? y : x) { val b = !flag ? 1 : return ref y; return ref x }
fun main(): int { val a=40; val b=2; return pick(ref a,ref b,true) + pick(ref a,ref b,false) }
""", status=42)
    reject("""
fun pick(ref x: int, ref y: int, flag: bool): ref int ensures result from (flag ? y : x) { val b = do { if (!flag) return ref y; 1 }; return ref x }
fun main(): int { val a=40; val b=2; return pick(ref a,ref b,true) + pick(ref a,ref b,false) }
""", "declared source")
    reject("""
fun pick(ref x: int, ref y: int, flag: bool): ref int { val b = flag ? 1 : return ref y; return ref x }
fun bad(ref n: int, flag: bool): ref int { val local = 1; return ref pick(ref n,ref local,flag) }
""", "local storage")
    run("""
fun get(ref p: int): ref int ensures result from p {
    while(true) {val t = true ? break : 0}
    return ref p
}
fun main(): int { var x=42; return get(ref x) }
""", status=42)
    reject("""
fun bad(ref p: int): ref int ensures result from p {
    val x = 1
    while(true) {val t = true ? break : 0}
    return ref x
}
""", "cannot depend on local storage")
    run("""
fun id(s: string_view): string_view = while (true) { break s }
fun main(): int { val a = "hello"; val v = id(a); return v == "hello" ? 42 : 1 }
""", status=42)
    run("""
fun id(s: string_view): string_view = while (true) { val x = true ? break s : 0 }
fun main(): int { val a = "hello"; val v = id(a); return v == "hello" ? 42 : 1 }
""", status=42)
    run("""
fun id(s: string_view): string_view = do { val t = s; t }
fun main(): int { val a = "hello"; val v = id(a); return v == "hello" ? 42 : 1 }
""", status=42)
    run("""
fun pass(ref str: string): ref string ensures result from str {return ref str}
fun main(): int { var a = "hello"; val v: string_view = pass(ref a); return v == "hello" ? 42 : 1 }
""", status=42)
    run("""
fun ok(s: string_view): string_view = try { val v: string_view = s; v } catch { string_view("") }
fun main(): int = ok("hello") == "hello" ? 42 : 1
""", status=42)
    # Local scatter arrays preserve the storage dependencies of every stored element. A span
    # created before filling the array cannot account for later references.
    scatter = "import std.io\nimport std.memory\n"
    reject(scatter + """
fun bad(input: string) {
    var parts: io_scatter[2] = {}
    {
        val text = input + "!"
        parts[0] = io_scatter(string_view(text).as_bytes())
    }
}
""", "string view may outlive")
    reject(scatter + """
fun bad(input: string, other: string): usize {
    var owner = input
    var parts: io_scatter[2] = {}
    parts[0] = io_scatter(string_view(owner).as_bytes())
    parts[1] = io_scatter(string_view(other).as_bytes())
    owner = "changed"
    return parts[0].bytes.length
}
""", "may have been reassigned")
    reject(scatter + """
fun bad(input: string): usize {
    var owner = input
    var parts: io_scatter[1] = {}
    val earlier = span<view io_scatter>(parts)
    parts[0] = io_scatter(string_view(owner).as_bytes())
    owner = "changed"
    return earlier[0].bytes.length
}
""", "string view may outlive")
    reject(scatter + """
fun bad(input: string, storage: span<io_scatter>) {
    if (storage.length > 0) storage[0] = io_scatter(string_view(input).as_bytes())
}
""", "string view may outlive")
    reject("""
fun change(mut ref str: string) { str = "bye" }
fun main(): int { var a = "hello"; val v: string_view = a; change(ref a); return v == "hello" ? 42 : 1 }
""", "may have been reassigned")
    reject("""
class Box(var x: string)
fun main(): int { var b = Box("hello"); val v: string_view = b.x; b.x = "bye"; return v == "hello" ? 42 : 1 }
""", "may have been reassigned")
    reject("""
fun main(): int { var a = "hello"; val v: string_view = a; val b = move a; return v == "hello" ? 42 : 1 }
""", "may have been reassigned")
    reject("""
fun main(): int { var a = "hello"; val v: string_view? = string_view(a); a = "bye"; return v!! == "hello" ? 42 : 1 }
""", "may have been reassigned")
    reject("""
fun main(): int { var a = "hello"; val v: string_view = a; val y = try { a = "bye"; 1 } catch { 0 }; return v == "hello" ? 42 : 1 }
""", "may have been reassigned")
    reject("""
fun test(s: string): int {
   var tmp = s
   val v: string_view = tmp
   val x = do { tmp = "!"; 1 }
   return v == "!" ? 1 : 0
}
""", "may have been reassigned")
    reject("""
fun bad(s: string): string_view = do { val v: string_view = s; v }
""", "string view may outlive")
    reject("""
fun bad(s: string, flag: bool): string_view = if (flag) { val v: string_view = s; v } else string_view("")
""", "string view may outlive")
    reject("""
fun bad(s: string): string_view = while (true) { val v: string_view = s; break v }
""", "string view may outlive")
    reject("""
fun bad(s: string, flag: bool): string_view { val v: string_view = s; return if (flag) { return v } else string_view("") }
""", "string view may outlive")
    reject("""
fun pass(s: string_view): string_view = do { val v = s; v }
fun bad(s: string): string_view = pass(s)
""", "string view may outlive")
    reject("""
fun bad(s: string): string_view = while (true) { val a: string_view = s; val n = true ? break a : 1; break "" }
""", "string view may outlive")
    reject("""
fun bad(s: string): string_view { val a: string_view = s; val n = true ? return a : 1; return "" }
""", "string view may outlive")
    reject("""
fun bad(s: string): string_view { val a = do { val tmp = s+"!"; string_view(tmp) }; return a }
""", "string view may outlive")
    reject("""
struct Box(val x: string)
fun bad(a: string): string_view { val box = Box(a); return box.x }
""", "string view may outlive")
    reject("""
class A { virtual fun get(s: string_view): string_view = "" }
class B : A() { override fun get(s: string_view): string_view = s }
fun bad(x: A, s: string): string_view = x.get(s)
""", "string view may outlive")
    reject("""
fun bad<T>(a: T): string_view = do {val s: string_view = a; s}
fun main(): int { val a: string_view=bad("hello"); return 1 }
""", "string view may outlive")
    reject("""
fun bad(a: string): string_view = try { val s = a + "!"; string_view(s) } catch { string_view("") }
""", "string view may outlive")
    reject("""
fun bad(a: string): string_view = match (true) { true -> { val v: string_view = a; v }; else -> string_view("") }
""", "string view may outlive")
    reject("""
class Box(var name: string) { var n=1; fun change(text: string) {name = text} }
fun f(): int {val b=Box("hi");val v: string_view = b.name; val c = b; c.name = "bye"; return v=="x" ? 1 : 2}
""", "may have been reassigned")
    reject("""
class Box(var name: string) { var n=1; fun change(text: string) {name = text} }
fun f(): int {val b=Box("hi");val v: string_view = b.name; val c = b; c.change("bye"); return v=="x" ? 1 : 2}
""", "may have been reassigned")
    reject("""
class Box(var name: string) { var n=1; fun change(text: string) {name = text} }
fun change(b:mut Box) {b.name="bye"}
fun f(): int {val b=Box("hi");val v: string_view = b.name; change(b); return v=="x" ? 1 : 2}
""", "may have been reassigned")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view){dst=src}
fun f(s:string): int {var v:string_view="x"; var t=s; redirect(ref v,t); t="y"; return v=="x" ? 1:2}
""", "may have been reassigned")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view) { if (src=="new") dst = src }
fun use(s: string): int {
    var t = s
    var v: string_view = t
    redirect(ref v, "new")
    t = "other"
    return v == "new" ? 42 : 1
}
fun main(): int = use("old")
""", "may have been reassigned")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view) { dst = src }
fun wrap(mut ref x: string_view, y: string_view) { redirect(ref x, y) }
fun use(s: string): int {
    var t = s
    var v: string_view = "hello"
    wrap(ref v, t)
    t = "other"
    return v == "new" ? 42 : 1
}
fun main(): int = use("old")
""", "may have been reassigned")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view) { dst = src }
fun relay(mut ref x: string_view, y:string_view) { if (y=="x") return; redirect(ref x,"new") }
fun use(s: string): int {
    var t = s
    var v: string_view = t
    relay(ref v,"x")
    t = "other"
    return v == "new" ? 42 : 1
}
fun main(): int = use("old")
""", "may have been reassigned")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view){ dst=src }
fun f(s: string): string_view {var v: string_view = "x"; redirect(ref v,s); return v}
""", "string view may outlive")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view){ dst=src }
fun f(s: string): int {var v: string_view = "x"; {val tmp=s+"!"; redirect(ref v,tmp)}; return v=="x" ? 1:2}
""", "string view may outlive")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view){ dst=src }
fun f(s:string): int {var v:string_view="x"; redirect(ref v,s+"!"); return v=="x" ? 1:2}
""", "string view may outlive")
    reject("""
fun redirect(mut ref dst: string_view, src: string){ dst=src }
""", "string view may outlive")
    reject("""
fun redirect(mut ref dst: string_view, src: string_view) { dst = src }
fun f(flag:bool,s:string):string_view { val t= s+"!";var v: string_view="new"; if(flag) redirect(ref v,t); return v }
""", "string view may outlive")
    run("""
fun redirect(mut ref dst: string_view, src: string_view) { dst = src }
fun use(s: string): int {
    var t = s
    var v: string_view = t
    redirect(ref v, "new")
    t = "other"
    return v == "new" ? 42 : 1
}
fun main(): int = use("old")
""", status=42)
    run("""
fun redirect(mut ref dst: string_view, src: string_view) { dst = src }
fun wrap(mut ref x: string_view, y: string_view) { redirect(ref x, y) }
fun use(s: string): int {
    var t = s
    var v: string_view = t
    wrap(ref v, "new")
    t = "other"
    return v == "new" ? 42 : 1
}
fun main(): int = use("old")
""", status=42)
    run("""
fun redirect(mut ref dst: string_view, src: string_view) { dst = src }
fun f(s: string): string_view { var v: string_view=s; redirect(ref v,"xyz"); return v }
fun main(): int = f("old")=="xyz" ? 42 : 1
""", status=42)
    run("""
fun reset(mut ref dst: string_view) { dst = "new" }
fun use(s: string): int {
    var t = s
    var v: string_view = t
    reset(ref v)
    t = "other"
    return v == "new" ? 42 : 1
}
fun main(): int = use("old")
""", status=42)
    run("""
fun redirect(mut ref dst: string_view, src: string_view) { dst = src }
fun relay(mut ref x: string_view, y:string_view) { if (y=="x") redirect(ref x,y); else redirect(ref x,"new") }
fun use(s: string): int {
    var t = s
    var v: string_view = t
    relay(ref v,"x")
    t = "other"
    return v == "x" ? 42 : 1
}
fun main(): int = use("old")
""", status=42)
    run("""
class Box(var name: string) { var n=1; fun change(text: string) {name = text} }
fun f(): int {val b=Box("x");val v: string_view=b.name; b.n+=1; return v=="x" ? 1:2}
fun main(): int = f()+41
""", status=42)
    run("""
class Box(var name: string) { var n=1; fun change(text: string) {name = text} }
fun f(): int {val b=Box("x"); val c=Box("y"); val v: string_view=b.name; c.name="bye"; return v=="x" ? 1:2}
fun main(): int = f()+41
""", status=42)
    run("""
struct S(mut var n:int)
pure fun f(s:S):int { s.n++; return s.n }
fun main():int { val s=S(41); val n=f(s); if (s.n!=41) return 1; return n }
""", status=42)
    reject("""
struct S(mut var n:int) { pure fun change() { mut ref x=this.n; x=2 } }
""", "pure functions cannot")
    run("""
struct B(var n: int) { pure fun test(): int { if(false) n+=1; return 42 } }
fun main(): int = B(0).test()
""", status=42)

    run("""
import std.collections
import std.text
import std.io

private fun clear(slots: mut vector<string>, key: string): int {
    slots.clear()
    slots.push_back("b".repeat(96))
    return key.size() as int
}

private fun changed(slots: mut vector<string>, index: int): int {
    val key = slots[0]
    val nonempty = key.size() != 0
    for (var i = 0; i < 6; i += 1) {
        if (i == index) {
            slots[0] = "y".repeat(96)
            slots.push_back("x".repeat(96))
        }
        if (nonempty && key != "a".repeat(96)) return 1
    }
    if (clear(slots, key) != 96 || key != "a".repeat(96)) return 2
    return 0
}

fun main(): int {
    val slots = vector<string>()
    for (var i = 0; i < 7; i += 1) {
        slots.clear()
        slots.push_back("a".repeat(96))
        val status = changed(slots, i)
        if (status != 0) return status
    }
    val items = hash_map<string, int>()
    slots.clear()
    for (var i = 0; i < 48; i += 1) {
        slots.push_back(format("item-", i))
        if ((i & 1) == 0) discard items.put(format("item-", i), i + 1)
    }
    var total = 0
    for (var i: usize = 0; i < slots.size(); i += 1) {
        val key = slots[i]
        var value = 0
        if (items.try_get(key, value)) total += value
    }
    return total == 576 ? 0 : 3
}
""")

    run(r"""
var drops = 0
class child(val value: int) { ~child() { drops += 1 } }
class holder(val item: child, val name: string)
fun item_of(owner: holder): child {
    ref alias = owner.item
    return alias
}
fun name_of(owner: holder): string {
    ref alias = owner.name
    return alias
}
fun local_name(name: string): string {
    if (name == "") return ""
    val result = name + name
    return result
}

fun main(): int {
    {
        val owner = holder(child(42), local_name("name"))
        {
            val item = item_of(owner)
            if (item.value != 42 || name_of(owner) != "namename") return 1
        }
        // Returning by value must leave both fields owned by the holder.
        if (drops != 0 || owner.name != "namename") return 2
        if (owner.item.value != 42 || local_name("") != "") return 3
    }
    return drops == 1 ? 0 : 4
}
""")
