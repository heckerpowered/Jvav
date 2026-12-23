"""Operator syntax shares direct-call binding, effects and argument order."""


def verify(run, reject):
    run("""
struct Number { val n: int }
fun compute(a: Number, b: Number): Number = -a + b * 3
operator -(a: Number): Number = Number(-a.n)
operator +(a: Number, b: Number): Number = Number(a.n + b.n)
operator *(a: Number, b: int): Number = Number(a.n * b)
operator *(a: int, b: Number): Number = Number(a * b.n + 1)
operator ==(a: Number, b: int): bool = a.n == b
operator !(a: Number): bool = a.n == 0
fun main(): int {
    var x = compute(Number(5), Number(4))
    x += 2 * Number(3)
    if (!(x == 14)) return 1
    if (!x) return 2
    return x.n
}
""", status=14)
    run("""
var order = 0
fun index(): int ensures result == 0 { order = order * 10 + 1; return 0 }
fun amount(): int { order = order * 10 + 2; return 3 }
struct Cell { val n: int }
operator +(a: Cell, b: int): Cell = Cell(a.n + b)
fun main(): int {
    var cells: Cell[1] = {Cell(7)}
    cells[index()] += amount()
    if (order != 12) return 1
    return cells[0].n
}
""", status=10)
    run("""
class Box { val n: int }
operator +(a: Box, b: int): Box = Box(a.n + b)
operator ==(a: Box, b: Box): bool = a.n == b.n
fun main(): int {
    var a = Box(2)
    var alias = a
    a += 3
    if (!(a == Box(5))) return 1
    return alias.n
}
""", status=2)
    run("""
struct Bits { val value: int }
operator ~(x: Bits): Bits = Bits(~x.value)
operator &(x: Bits, mask: int): Bits = Bits(x.value & mask)
operator <<(x: Bits, shift: int): Bits = Bits(x.value << shift)
operator >=(x: Bits, y: Bits): bool = x.value >= y.value
fun twice<T>(x: T): T = x << 1
fun main(): int {
    var bits = ~Bits(4)
    bits &= 7
    val result = twice<Bits>(bits)
    if (result >= Bits(7)) return 1
    return result.value
}
""", status=6)
    run("""
struct Amount { val value: int }
constexpr operator +(x: Amount, y: Amount): Amount = Amount(x.value + y.value)
fun main(): int {
    constexpr val total = Amount(5) + Amount(7)
    return total.value
}
""", status=12)
    record = "namespace values\nstruct Item { val n: int }\n"
    impl = "operator +(a: Item, b: int): int = a.n + b\n"
    run(["import values\nimport ops\nfun main(): int = Item(6) + 2",
         record, "namespace ops\nimport values\n" + impl], status=8)
    reject(["import values\nfun f(a: Item): int = a + 2", record + "private " + impl],
           "operator '+' cannot be applied")
    reject(["import values\nimport one\nimport two\nfun f(a: Item): int = a + 2", record,
            "namespace one\nimport values\n" + impl, "namespace two\nimport values\n" + impl],
           "ambiguous name '+'")
    reject(record + impl + "using Alias = Item\noperator +(x: Alias, y: int): int = 0",
           "duplicate declaration")
    reject(record + impl + "fun f(a: Item, b: int64): int = a + b", "operator '+' cannot be applied")
    reject(record + impl + "fun f(a: Item) { var x = a; x += 2 }", "cannot be applied")
    reject("operator +(a: int, b: int): int = a + b", "struct or class")
    reject(record + "operator <(a: Item, b: Item): int = 1", "return bool")
    reject(record + "operator +(a: Item, b: int = 2): int = 1", "operator function")
    reject(record + "operator &&(a: Item, b: Item): bool = true", "operator function")
    reject(record + "operator +(a: Item, b: int): int requires b > 0 = a.n + b\n"
           "fun f(a: Item): int = a + 0", "cannot prove precondition")
    reject(record + impl + "constant_time fun f(a: Item): int = a + 1", "constant_time permits")
