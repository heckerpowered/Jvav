def verify(run, reject):
    run("""
struct Box<T>(var value: T)
struct Scale<T, val Factor: int>(val value: T)
enum Result<T> { Ok(T), Error(code: int) }
enum Nested<T> { Value(Box<T>), Empty }
fun read<T>(ref box: Box<T>): ref T ensures result from box { return ref box.value }
fun rank<T>(r: Result<T>): int = match (r) {
    Result.Ok -> it as int
    Result.Error -> this.code
}
fun unbox<T>(value: Box<Box<T>>): T = value.value.value
fun scale<T, val Factor: int>(item: Scale<T, Factor>): int = item.value * Factor
fun main(): int {
    val x = Box<int>(7)
    val y: Result<int> = Result.Ok(11)
    val n = Nested.Value(x)
    if (n.it.value != 7 || unbox(Box<Box<int>>(x)) != 7) return 1
    return read(ref x) + rank(y) + scale(Scale<int, 3>(8))
}
""", status=42)
    reject("""
struct Pair<A, B>(val a: A, val b: B)
fun first<T>(pair: Pair<T, T>): T = pair.a
fun bad(): int = first(Pair<int, bool>(1, true))
""")

    run("""
import std.memory
enum List<T> { end, cons(head: T, tail: indirect<List<T>>) }
fun sum(items: view List<int>): int = match (items) {
    List.end -> 0
    List.cons -> head + sum(*tail)
}
fun main(): int {
    val end: List<int> = List.end
    val first = List.cons(12, indirect<List<int>>(end))
    return sum(List.cons(30, indirect<List<int>>(first)))
}
""", status=42)
    run("""
enum Msg { empty, data(int), pair(x: int, y: int) }
fun foo(a: Msg, b: Msg): int = match (a) {
    Msg.data -> {
        ref outer = this
        val it = 2
        match (b) {
            Msg.pair -> outer.it + x + this.y + it
            else -> it
        }
    }
    else -> 0
}
fun main(): int = foo(Msg.data(30), Msg.pair(4, 6))
""", status=42)
    run("""
enum Result<T, E> {
    ok(T) {
        fun get(): T = it
        fun another(): T = get()
    },
    err(E)
}
fun score(r: Result<int, string>): int = match (r) {
    Result.ok if get() > 0 -> another()
    Result.ok -> 0
    Result.err -> 1
}
fun main(): int {
    val a = Result.ok(42)
    val b: Result<int, string> = a
    if (a.get() != 42 || b !is Result.ok) return 1
    return score(b)
}
""", status=42)
    run("""
var copies = 0
var drops = 0
struct Token(val n: int) {
    Token(view other: Token) { n = other.n; copies += 1 }
    ~Token() { drops += n }
}
enum Event { idle, value(Token), pair(x: Token, y: Token) }
fun read(e: view Event): int = match (e) {
    Event.idle -> 0
    Event.value if it.n == 0 -> 0
    val Event.value(v) -> v.n
    Event.pair -> x.n + y.n
}
fun test(): int {
    var e: Event = Event.value(Token(1))
    if (read(e) != 1 || copies != 0 || drops != 0) return 1
    val z = e
    if (copies != 1 || read(z) != 1) return 2
    e = Event.pair(Token(3), Token(4))
    if (drops != 1 || read(e) != 7) return 3
    val moved = move e
    if (read(moved) != 7 || copies != 1) return 4
    return 0
}
fun main(): int {
    val answer = test()
    if (answer != 0) return answer
    return drops
}
""", status=9)
    run("""
enum Msg {
    done,
    num(int) {
        fun double_it(): int = it * 2
    },
    pair(a: int, b: int)
}
fun inspect(m: Msg): int {
    if (m is Msg.num && m.it > 1) return m.double_it()
    if (m !is Msg.pair) return 0
    return m.a + m.b
}
fun main(): int {
    val b: Msg = Msg.num(21)
    if (b !is Msg.num || b is Msg.done || inspect(b) != 42) return 1
    if ((b as? Msg.done).has_value) return 2
    val n: Msg.num = b as Msg.num
    if (n.it != (b as? Msg.num)!!.it) return 3
    try { val q = b as Msg.pair; return 4 } catch {}
    return inspect(Msg.pair(b: 2, a: 40))
}
""", status=42)
    run("""
enum Result<T, E> { ok(T), err(E) }
fun score(value: Result<int, string>): int = match (value) {
    Result.ok -> it
    Result.err if this.it == "no" -> 1
    Result.err -> 2
}
fun read(flag: bool): int {
    val ok = Result.ok(40)
    val err = Result.err("no")
    val a: Result<int, string> = ok
    val b: Result<int, string> = err
    val c = flag ? ok : err
    return score(a) + score(b) + score(c)
}
fun main(): int = read(false)
""", status=42)
    run("""
enum Message {
    quit,
    write(string),
    move(x: int, y: int) {
        fun sum(): int = x + this.y
    }
}
fun handle(msg: Message): int = match (msg) {
    Message.quit -> 0
    Message.write if it == "abc" -> 1
    val Message.write(txt) -> 2
    Message.move -> sum()
}
fun main(): int {
    if (handle(Message.write("abc")) != 1 || handle(Message.quit) != 0) return 3
    val p = Message.move(20, 22)
    if (p.sum() != 42 || p.x != 20) return 4
    return handle(p)
}
""", status=42)
    run("""
enum Event { idle, data(size: int, content: string), tick(int), closed }
var reads = 0
fun next(): Event {
    reads += 1
    return Event.data(17, "abc")
}
fun score(e: Event): int = match (e) {
    Event.idle, Event.closed -> 0
    val Event.data(n, s) if s == "abc" -> n
    val Event.data(_, _) -> -1
    val Event.tick(n) -> n + 1
}
fun main(): int {
    val result = match (next()) {
        val Event.data(_, text) if text != "abc" -> "wrong"
        val Event.data(_, text) -> text
        else -> "absent"
    }
    if (result != "abc" || reads != 1) return 1
    if (score(Event.idle) != 0 || score(Event.closed) != 0) return 2
    if (score(Event.tick(8)) != 9 || score(next()) != 17) return 3
    if (score(Event.data(5, "other")) != -1 || reads != 2) return 4
    var current: Event = Event.tick(5)
    val previous = match (current) {
        val Event.tick(_) if score((current = Event.idle)) != 0 -> 0
        val Event.tick(n) -> n
        else -> -1
    }
    if (previous != -1 || score(current) != 0) return 5
    return 0
}
""")
    run("""
import std.memory
enum List { end, cons(head: int, tail: indirect<List>) }
fun sum(items: view List): int = match (items) {
    List.end -> 0
    List.cons -> head + sum(*tail)
}
fun main(): int {
    val empty: List = List.end
    val one = List.cons(12, indirect<List>(empty))
    return sum(List.cons(30, indirect<List>(one)))
}
""", status=42)
    run(["""
namespace packets
struct Point { val x: int, val y: int }
enum Packet { none, position(Point), text(string) }
fun create(p: Point): Packet? = Packet.position(p)
""", """
import packets
fun main(): int {
    val payload = create(Point(20, 22)) ?: Packet.none
    return match (payload) {
        val Packet.position(p) -> p.x + p.y
        Packet.none -> 0
        val Packet.text(_) -> 1
    }
}
"""], status=42)
    run("""
var released = 0
class Token {
    val code: int
    ~Token() { released += code }
}
enum Value { empty, item(Token), pair(first: Token, second: Token) }
enum Failure { stopped }
fun fail(): Token { throw Failure.stopped }
fun consume(): int {
    val v = Value.item(Token(7))
    return match (v) {
        val Value.item(token) -> token.code
        else -> 0
    }
}
fun main(): int {
    if (consume() != 7) return 1
    if (released != 7) return 2
    try {
        val partial = Value.pair(Token(11), fail())
        return 3
    } catch (Failure.stopped) {
        if (released != 18) return 4
    }
    return 0
}
""")
    event = "enum Event { idle, data(size: int, content: string) }\n"
    reject(event + "fun f(e: Event): int = match (e) { Event.idle -> 0 }", "does not cover 'Event.data'")
    reject(event + """fun f(e: Event): int = match (e) {
    val Event.data(n, _) if n > 0 -> n
    Event.idle -> 0
}""", "does not cover 'Event.data'")
    reject(event + """fun f(e: Event): int = match (e) {
    val Event.data(n, _) -> n
    val Event.data(_, _) -> -1
    Event.idle -> 0
}""", "already covers")
    reject(event + "fun f(e: Event): int = match (e) { val Event.data(x) -> x; else -> 0 }", "expected 2, got 1")
    reject(event + "fun f(): Event = Event.data(1)", "expected 2, got 1")
    reject(event + "fun f(): Event = Event.data(1, true)", "expected string")
    reject(event + "fun f(): Event = Event.data", "expected 2, got 0")
    reject(event + "fun f(): Event = Event()", "through one of its enum cases")
    reject(event + "fun f(e: Event): bool = e == Event.idle", "use match")
    reject(event + "fun f(e: Event): int = match (e) { Event.data(1, \"x\") -> 1; else -> 2 }", "data enum case")
    reject("enum E { item(int), item }", "duplicate declaration")
    reject("enum E { pair(int, string) }", "name every payload")
    reject("enum List { end, cons(value: int, next: List) }", "no finite layout")
    reject("enum List { end, cons(value: int, next: List?) }", "no finite layout")
    reject(event + "fun f() { var e = Event.data(1, \"ok\"); e = Event.idle }")
    reject("enum List<T> { end, cons(value: T, next: List<T>?) } fun f(list: List<int>) {}", "no finite layout")
    run("""
enum Msg { old(int), now(int) }
fun set(mut ref m: Msg, value: int): bool { m = Msg.now(value); return false }
fun main(): int {
    var m: Msg = Msg.old(42)
    return match(m) {
        Msg.old if set(ref m, it) -> 1
        Msg.old -> 2
        Msg.now -> it
    }
}
""", status=42)
    run("""
enum Msg { old(int), now(int) }
struct Box(var one: Msg, var two: Msg)
fun main(): int {
    var box = Box(Msg.old(42), Msg.old(1))
    return match(box.one) {
        Msg.old -> { box.two = Msg.now(2); it }
        Msg.now -> 0
    }
}
""", status=42)
    reject("""
enum Msg { old(int), now(int) }
fun change(mut ref m: Msg): bool { m = Msg.now(42); return true }
fun main(): int {
    var m: Msg = Msg.old(1)
    return match (m) {
        Msg.old if change(ref m) -> it
        Msg.old -> 2
        Msg.now -> 3
    }
}
""", "replaced")
    reject("""
enum Msg { old(int), now(int) }
fun main(): int {
    var m: Msg = Msg.old(1)
    mut ref n = m
    match(m) {
        val Msg.old(v) -> {
            n = Msg.now(42)
            return v
        }
        Msg.now -> return 2
    }
}
""", "replaced")
    run("""
enum Msg { old(int), now(int) }
fun clear(mut ref x: Msg) { x = Msg.now(42) }
fun main(): int {
    var x: Msg = Msg.old(1)
    if (x is Msg.old) {
        clear(ref x)
        if (x is Msg.now) return x.it
    }
    return 0
}
""", status=42)
    run("""
enum Msg { old(int), now(int) }
fun main(): int {
    var m: Msg = Msg.old(42)
    if (m is Msg.old) {
        ref y = m
        return y.it
    }
    return 0
}
""", status=42)
