"""One user conversion per operand, including checked conversions."""


def verify(run, reject):
    run("""
struct Box<T>(val value: T) {
    operator(x: Box<T>): T = x.value
    operator(x: T): Box<T> = Box<T>(x)
}
fun take(x: int): int = x
fun main(): int {
    val a: Box<int> = 2
    val b: Box<double> = 3.5
    val c: Box<double> = 2
    if (c.value != 2.0) return 4
    if (b + 4 != 7.5 || take(a) != 2) return 1
    return a + Box<int>(40)
}
""", status=42)
    run("""
struct Meter(val x: double) {
    operator(x: double): Meter = Meter(x)
    explicit operator(x: Meter): double = x.x
}
fun consume(x: Meter): int = x.x as int
fun value(): Meter = 3.0
fun main(): int {
    var distance: Meter = 5
    if (consume(distance) != 5) return 1
    distance = 7.0
    if (consume(4.5) != 4) return 2
    if (value().x != 3.0 || distance as double != 7.0) return 3
    return (distance as? double ?: 0.0) as int
}
""", status=7)
    run("""
struct Number(val n: int) {
    operator(value: Number): int = value.n
}
fun read(n: int): int = n
fun run(n: Number): int = n
fun f(n: Number): int = 3
fun f(n: int): int = 4
fun main(): int {
    val a = Number(7)
    val b = Number(5)
    if (a + b != 12 || 2 * a != 14 || -b != -5) return 1
    if (a <= b || a == 5 || a != 7) return 2
    if (read(a) != 7 || run(a) != 7 || f(a) != 3) return 3
    return a * 6
}
""", status=42)
    run("""
enum Problem { read, convert }
var log = 0
struct Input(val n: int) {
    explicit operator(x: Input): int {
        log = log * 10 + 2
        if (x.n == 0) throw Problem.convert
        return x.n
    }
}
fun source(n: int): Input {
    log = log * 10 + 1
    if (n < 0) throw Problem.read
    return Input(n)
}
noexcept fun safe(x: Input): int? = x as? int
fun main(): int {
    if (safe(source(0)).has_value || log != 12) return 1
    if ((source(4) as? int ?: 0) != 4 || log != 1212) return 2
    try { val x = source(-1) as? int; return 3 }
    catch (Problem.read) { if (log != 12121) return 4 }
    try { return source(0) as int }
    catch (Problem.convert) { return 0 }
}
""")
    run("""
struct X(val n: int)
operator(x: X): int = x.n
struct Y(val n: int)
operator +(a: Y, b: int): int = a.n + b
fun main(): int = Y(3) + X(4)
""", status=7)
    reject("""
struct X(val n: int) { explicit operator(x: X): int = x.n }
fun get(x: X): int = x
""")
    reject("""
struct X(val n: int) { explicit operator(x: X): int = x.n }
fun get(x: X): int = x + 1
""")
    reject("""
struct X(val n: int)
struct Y(val n: int)
operator(x: X): Y = Y(x.n)
operator(y: Y): int = y.n
fun get(x: X): int = x
""")
    reject("struct X(val n: int)\nfun get(n: int): X = n")
    reject("""
struct X(val n: int)
operator(x: X): int = x.n
operator(x: X): float = x.n as float
fun get(x: X): double = x
""", "ambiguous conversion")
    reject("""
enum Fault { bad }
struct X(val n: int) { operator(x: X): int = x.n }
fun bad(): X { throw Fault.bad }
noexcept fun fail(): int? = bad() as? int
""", "noexcept")
    run("""
struct Number<T>(val n: T) {
    operator(x: Number<T>): T = x.n
    operator *(a: Number<T>, b: string): int = 3
}
fun main(): int {
    val a = Number<int>(6)
    if (a * "abc" != 3) return 1
    return a * 7
}
""", status=42)
    run("""
struct X<T>(val x: T) {
    operator(ref a: X<T>): T = a.x
    explicit operator(ref a: X<T>): string = "forty"
}
fun main(): int {
    val x = X<int>(40)
    if (x as string != "forty") return 1
    return x + 2
}
""", status=42)

    borrowed = """
var copies = 0
var drops = 0
enum Failure { conversion, copy }
struct Value(val n: int) {
    ~Value() { drops++ }
    Value(view other: Value) {
        copies++
        if (other.n == 0) throw Failure.copy
        n = other.n + 1
    }
}
struct Box(val item: Value)
operator(ref source: Box): ref Value {
    if (source.item.n < 0) throw Failure.conversion
    return ref source.item
}
noexcept fun read(ref source: Box): Value? = source as? Value
"""
    run(borrowed + """
fun use(): int {
    val input = Box(Value(41))
    val result = read(ref input)
    if (result == null || result.n != 42 || input.item.n != 41) return 1
    if (copies != 1 || drops != 0) return 2
    if (read(ref Box(Value(0))) != null) return 3
    if (read(ref Box(Value(-1))) != null) return 4
    if (copies != 2) return 5
    return 42
}
fun main(): int {
    val status = use()
    return drops == 4 ? status : 6
}
""", status=42)
    reject(borrowed.replace("Value(view other", "explicit Value(view other"), "cannot be copied")
    reject(borrowed.replace("Value(view other", "private Value(view other"), "private")
    run("""
struct Text(val s: string)
operator(ref input: Text): ref string { return ref input.s }
fun read(): string? {
    val input = Text("ok")
    return input as? string
}
fun main(): int = (read() ?: "") == "ok" ? 42 : 1
""", status=42)
