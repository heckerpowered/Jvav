"""Nominal identity across storage, calls and type deduction."""


def verify(run, reject):
    ports = """
distinct port<T> = uint16
using serial = port<uint8>
using word = port<uint32>
"""
    run(ports + """
struct uart(var data: serial)
class device(var current: serial)
fun port<T>.number<T>(): uint16 = this as uint16
fun port<uint8>.width(): int = 8
fun port<uint32>.width(): int = 32
fun set(x: mut serial, value: serial) { x = value }
fun read(x: view serial): uint16 = x.number()
fun forward<T>(p: port<T>*): port<T>* = p
fun width(p: serial*): int = 8
fun width(p: word*): int = 32
fun main(): int {
    var a = uart(serial(3))
    var b = device(serial(7))
    var fixed: serial[2] = {a.data, b.current}
    val dynamic: serial[] = {a.data, b.current}
    if (sizeof(uart) != sizeof(uint16) || alignof(uart) != alignof(uint16) || sizeof(fixed) != 4) return 1
    set(a.data, fixed[1])
    set(b.current, dynamic[0])
    if (read(a.data) != 7 || read(b.current) != 3) return 2
    var p: serial* = &fixed[0]
    val q: serial** = &p
    **q = serial(65535)
    if (fixed[0].number() != 65535 || fixed[1] != a.data) return 3
    var other = word(4)
    val first: serial* = null
    val second: word* = null
    if (width(forward(first)) != fixed[0].width() || width(forward(second)) != other.width()) return 4
    if (typeof(*p) != typeof(serial) || typeof(p) == typeof(&other)) return 5
    return 0
}
""")
    run(ports + """
using op = (port<uint8>) -> port<uint8>
fun call(f: (port<uint8>) -> port<uint8>, arg: serial): serial = f(arg)
fun identity<T>(x: T): T = x
fun pass(x: serial): serial = x
fun capture(x: serial): () -> serial = { -> x }
fun pick(x: serial?): serial = x ?: serial(4)
fun main(): int {
    val x = serial(8)
    val f: op = pass
    if (call(f, identity(x)) != x || capture(x)() != x) return 1
    if (pick(null) != serial(4) || pick(x) != x) return 2
    return 0
}
""")
    run("""
import std.collections
distinct amount = double
fun amount.raw(): double = this as double
fun same(x: amount, y: amount): bool = x == y
fun main(): int {
    val values = vector<amount>()
    values.push_back(amount(0.5))
    values.push_back(amount(2.5))
    if (values.pop_back().raw() != 2.5 || !same(values[0], amount(0.5))) return 1
    return 0
}
""")
    run(["namespace hardware\n" + ports + """
struct registers<T> { var data: port<T> }
fun port<T>.number<T>(): uint16 = this as uint16
constexpr fun make(n: uint16): serial = serial(n)
constexpr fun project(x: serial): uint16 = x as uint16
""", """
import hardware
fun load<T>(r: registers<T>): port<T> = r.data
fun select<val N: serial>(): serial = N
fun main(): int {
    constexpr val n = project(make(41))
    val r = registers<uint8>(select<serial(41)>())
    if (typeof(load(r)) != typeof(serial)) return 1
    if (load(r).number() != n) return 2
    return 0
}
"""])
    for case in (
        "fun bad(p: serial*): word* = p",
        "fun bad(p: serial*): uint16* = p",
        "fun bad(a: serial[]): word[] = a",
        "fun bad(f: (serial) -> serial): (word) -> word = f",
        "fun bad(p: serial): word? = p",
        "fun bad(p: serial) = p + p",
        "fun bad(p: serial) = p == word(3)",
        "fun bad(p: serial): word = p as word",
        "fun bad(p: serial): uint16 = p",
        "fun bad() { var a: serial[1] = {word(3)} }",
        "fun take(x: mut serial) {}\nfun bad() { var x = word(3); take(x) }",
        "struct uart(var data: serial)\nfun bad(x: mut uart) { x.data = word(3) }",
    ):
        reject(ports + case)
