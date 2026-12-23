def verify(run, reject):
    run("""
class Secret {
    friend(read(Secret), Key, Inspector.peek) private val data = 42
    friend(create) private Secret() {}
}
fun create(): Secret = Secret()
fun read(input: Secret): int = input.data
class Key { fun get(input: Secret): int = input.data }
class Inspector { fun peek(input: Secret): int = input.data }
fun main(): int {
    val value = create()
    if (read(value) != 42 || Key().get(value) != 42 || Inspector().peek(value) != 42) return 1
    return 0
}
""")
    run(["""
namespace model
class Base(private val x: int) {
    protected val shared = 40
    internal fun data(): int = x
}
""", """
import model
class Derived() : Base(2) { fun read(): int = shared + data() }
fun main(): int = Derived().read()
"""], status=42)
    reject("class A { friend(read) val x = 1 }", "explicit access modifier")
    reject("class A { private val n = 1 } fun fail(x: A): int = x.n", "private")
    reject("""
class A { friend(read(A)) private val n = 1 }
fun read(x: A): int = x.n
fun read(x: A, n: int): int = x.n + n
""", "private")
    reject("""
class A { protected val n = 1 }
class B : A() { fun read(other: A): int = other.n }
""", "protected")
    reject("""
class A { friend(B) private val n = 1 }
class B {}
class C : B() { fun read(other: A): int = other.n }
""", "private")
    reject("""
struct Base(val n: int) { private Base(view other: Base) { n = other.n } }
struct D(x: int): Base(x)
fun main(): int { val d = Base(42); val b = d; return b.n }
""", "private")
    reject("""
struct Base(val n: int) { private Base(view other: Base) { n = other.n } }
struct D(x: int): Base(x)
fun main(): int { val d = D(42); val b = Base(d); return b.n }
""", "private")
    reject("""
struct Base(val n: int) { private ~Base() {} }
struct D(x: int): Base(x)
fun main(): int { val d = Base(42); return d.n }
""", "private")
    reject("""
struct Base(val n: int) { private Base(move other: Base) { n = other.n } }
struct D(x: int): Base(x)
fun main(): int { val d = Base(42); val b = move d; return b.n }
""", "private")
    reject("""
struct Base(val n: int) { private Base(view other: Base) = default }
struct D(x: int): Base(x)
fun main(): int { val d = Base(42); val b = d; return b.n }
""", "private")
    run("""
struct Secret<T>(val n: T) {
    friend(clone) private Secret(view x: Secret<T>) = default
}
fun clone(view s: Secret<int>): Secret<int> = s
fun main(): int {
    val s = Secret<int>(42)
    return clone(s).n
}
""", status=42)
    reject("""
struct Base(val n: int) { friend(main(int)) private Base(view other: Base) { n = other.n } }
struct D(x: int): Base(x)
fun main(): int { val d = Base(42); val b = d; return b.n }
""", "private")
    reject("""
struct Base(val n: int) { private Base(view other: Base) { n = other.n } }
struct D(x: int): Base(x)
fun clone(ref o: object): object = o
fun main(): int { val d = Base(42); val b = clone(ref d); return 42 }
""", "private")
    run("""
struct Base(val n: int) { friend(main) private Base(view other: Base) { n = other.n } }
struct D(x: int): Base(x)
fun clone(ref o: object): object = o
fun main(): int { val d = Base(42); val b = clone(ref d); return 42 }
""", status=42)
    reject("""
struct Base(val n: int) { private Base(view old: Base) = default }
struct Derived(n: int, val y: int) : Base(n)
fun main(): int { val d = Derived(20,22); val b = d; return b.n+b.y }
""", "private")
    run("""
struct Base(val n: int) { protected Base(view old: Base) = default }
struct Derived(n: int, val y: int) : Base(n)
fun main(): int { val d = Derived(20,22); val b = d; return b.n+b.y }
""", status=42)
    reject("""
struct Base(val n: int) { friend(main) private Base(view old: Base) = default }
struct Outer(val item: Base)
fun main(): int { val a = Outer(Base(42)); val b = a; return b.item.n }
""", "private")
    run("""
struct Base(val n: int) { friend(Outer) private Base(view old: Base) = default }
struct Outer<T>(val item: T)
fun main(): int { val a = Outer<Base>(Base(42)); val b = a; return b.item.n }
""", status=42)
    run("""
struct Base(val n: int) { private Base(view other: Base) { n = other.n } }
struct D(x: int): Base(x)
fun clone(ref o: object): bool = o is Base
fun main(): int { val d = Base(42); if (clone(ref d)) return 42; return 0 }
""", status=42)
