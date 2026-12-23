def verify(run, reject):
    run("""
interface Shape {
    fun area(): int
    fun resize(amount: int)
}
class Square : Shape {
    var side: int
    override fun area(): int = side * side
    override fun resize(amount: int) { side += amount }
}
class Strip : Shape {
    var width: int
    override fun area(): int = width
    override fun resize(amount: int) { width += amount }
}
fun use(s: mut Shape): int {
    s.resize(1)
    return s.area()
}
fun make(n: int): Shape {
    val local = Strip(n)
    return local
}
fun main(): int {
    var square = Square(2)
    var shape: Shape = square
    if (shape !is Square) return 7
    if (use(shape) != 9 || square.side != 3) return 1
    if (use(square) != 16 || square.side != 4) return 2
    if (shape !is Square || shape is Strip) return 3
    val same = shape as? Square
    if ((shape as? Strip).has_value) return 4
    shape = make(7)
    if (use(shape) != 8 || shape !is Strip) return 5
    if ((same ?: Square(0)) != square) return 6
    return Shape(Strip(0)).area()
}
""")
    run("""
var released = 0
interface Counter { fun count(): int }
class Owned : Counter {
    val n: int
    override fun count(): int = n
    ~Owned() { released += 1 }
}
fun original(): Owned? = Counter(Owned(11)) as? Owned
fun consume(): int {
    val item = original()
    if (released != 0 || !item.has_value) return 1
    val handle: Counter = item ?: Owned(0)
    if (handle.count() != 11) return 2
    return 0
}
fun main(): int {
    if (consume() != 0) return 3
    if (released != 1) return 4
    return 0
}
""")
    run(["""
namespace sample
interface Reader { fun read(): int }
fun read_one(r: Reader): int = r.read()
""", """
import sample
enum Failure { invalid }
class Broken : Reader { override fun read(): int { throw Failure.invalid } }
class File : Reader { override fun read(): int = 42 }
fun main(): int {
    if (read_one(File()) != 42) return 1
    try { return read_one(Broken()) }
    catch (Failure.invalid) { return 0 }
}
"""])
    reject("""
interface Reader { fun read(): int }
class Bad : Reader { override fun read(): bool = false }
""", "incompatible signature")
    reject("""
interface Reader { fun read(): int }
class Bad : Reader { private override fun read(): int = 0 }
""", "incompatible signature")
    reject("""
interface Reader { fun read(): int }
class Unrelated {}
fun bad(r: Reader): bool = r is Unrelated
""", "cast")
    reject("""
interface Reader { fun read(): int }
class Bad { fun read(): int = 0 }
fun as_reader(b: Bad): Reader = b
""")
