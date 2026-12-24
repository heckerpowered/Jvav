"""Read-only extension getters share extension lookup and ordinary property access."""


def verify(run, reject):
    record = "namespace model\nstruct Value { val n: int }\n"
    getter = "namespace extras\nimport model\nval Value.twice: int = this.n * 2;\n"
    run(["import model\nimport extras\nfun main(): int = Value(7).twice", record, getter], status=14)
    run("""
var calls = 0
struct Item { val n: int }
fun next(): Item { calls += 1; return Item(calls) }
val Item.n: int = 99
val Item.number: int get() = this.n
val int.twice: int get { return this * 2 }
fun main(): int {
    val result = next().number.twice
    if (calls != 1) return 1
    return result
}
""", status=2)
    run("""
val ordinary = 41
private val int.following: int = this + 1
fun main(): int = ordinary.following
""", status=42)
    run("""
class Box { val value: int }
val Box.twice: int = this.value * 2
fun Box.twice(): int = this.value + 1
fun main(): int {
    val box = Box(3)
    return box.twice + box.twice()
}
""", status=10)
    reject(["import model\nfun main(): int = Value(7).twice", record, getter], "twice")
    reject(["import model\nimport extras\nfun main() { var x = Value(7); x.twice = 2 }", record, getter], "twice")
    reject(["import model\nimport extras\nimport other\nfun main(): int = Value(7).twice", record, getter, getter.replace("extras", "other")], "ambiguous")
    reject(["import model\nimport extras\nfun main(): int = Value(7).twice", record, getter.replace("val Value", "private val Value")], "twice")
    run("""
struct Holder<T> { val item: T }
fun read(h: Holder<int>): int = h.value
val Holder<T>.value<T>: T = this.item
fun main(): int = read(Holder<int>(5))
""", status=5)
