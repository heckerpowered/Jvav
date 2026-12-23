"""Check the interactions between ownership, dispatch and value construction."""


def verify(run, reject):
    run("""
var released = 0
interface Reading { fun read(): float }
class Sample : Reading {
    private val data: float
    private val scale: float = 2.0f
    Sample(value: int = 3) { data = value as float }
    override fun read(): float = data * scale
    ~Sample() { released += 1 }
}
enum Packet { missing, sample(Reading) }
struct Total { val value: int = 0 }
operator +(a: Total, b: Sample): Total = Total(value: a.value + b.read() as int)
fun unpack(p: Packet): Sample? = match (p) {
    Packet.missing -> null
    val Packet.sample(reader) -> reader as? Sample
}
fun consume(): int {
    val result = unpack(Packet.sample(Sample(value: 21)))
    if (!result.has_value || released != 0) return 1
    var total = Total()
    total += result ?: Sample()
    if (released != 0 || unpack(Packet.missing).has_value) return 2
    return total.value
}
fun main(): int {
    if (consume() != 42) return 3
    if (released != 1) return 4
    return 0
}
""")
    run("""
var released = 0
enum Failure { failed }
class Item { ~Item() { released += 1 } }
fun fail(): int { throw Failure.failed }
class Container {
    val item: Item = Item()
    val result: int = fail()
    ~Container() { released += 100 }
}
fun main(): int {
    val missing = try? Container()
    if (missing.has_value || released != 1) return 1
    val present = Container(result: 4)
    return present.result
}
""", status=4)
    run("""
class Holder<T> {
    private val payload: T
    Holder(input: T) { payload = input }
    public fun read(): T = payload
}
fun main(): int = Holder<int>(input: 21).read()
""", status=21)
    reject("""
struct Amount { private val value: int = 0 }
operator +(a: Amount, b: int): int = a.value + b
""", "private")
