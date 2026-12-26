"""Type constraints across declarations, call sites and contextual expressions."""


def verify(run, reject):
    run("""
import std.collections
fun empty_list(): vector<int> = vector()
fun main(): int {
    val xs: vector<int> = vector()
    xs.push_back(42)
    return (xs.size() as int) + (empty_list().size() as int) - 1
}
""")
    run("""
struct Box<T>(val item: T)
fun zero<T>(): T = 0
fun take(x: Box<int>): int = x.item
fun make<T>(): Box<T> = Box(42)
fun main(): int {
    var b: Box<int> = make()
    val inferred = Box(42)
    if (b.item != inferred.item) return 1
    b = Box(zero())
    return b.item + take(Box(42)) - 42
}
""")
    run("""
fun zero<T>(): T = 0
fun pass<T>(x: T): T = x
fun main(): int = pass(pass(zero()))
""")
    run("""
fun zero<T>(): T = 0
fun pass<T>(x: T): T = x
fun second<T>(x: T, y: T): T = y
fun use(x: int, y: bool): int = x
fun main(): int {
    val a = second(zero(), 42)
    val b = second(42, zero())
    val d = second(zero(), pass(pass(42)))
    val e = second(zero(), 20 + 22)
    val c = use(y: true, x: zero())
    return a + b + c + d + e - 126
}
""")
    run("""
fun zero<T>(): T = 0
fun values(flag: bool): int {
    val a = flag ? zero() : 1
    val b = flag ? 1 : zero()
    val arr: int[] = {zero(), a, b}
    return arr[0] + arr[1] + arr[2]
}
fun main(): int = values(true) + values(false) - 2
""")
    run("""
fun run<T>(block: (T) -> T): T = block(42)
fun take<T>(block: (T) -> int, x: T): int = block(x)
fun from_result(): int = run { it - 42 }
fun main(): int = take({ n -> n - 42 }, 42) + from_result()
""")
    run("""
fun zero<T>(): T = 0
fun run<T>(block: () -> T): T = block()
fun nested(): int = run { zero() }
fun increment(): (int) -> int = { it + 1 }
fun main(): int {
    val transform: (int) -> int = { it + 1 }
    val f = increment()
    return transform(f(40)) + nested() - 42
}
""")
    run("""
using Result = typeof(pick(x: 42))
fun pick(x: int64, extra: int = 0): Result = (x as int) + extra
fun pick(x: bool): bool = x
fun main(): int = pick(42) - 42
""")
    run("""
using Result = typeof(first())
fun first(): Result = second()
fun second(): Result = third()
fun third(): Result = 42
fun main(): int = first() - 42
""")
    run("""
fun zero<T>(): T = 0
fun flag<T>(): T = false
fun main(): int {
    val transform: (int) -> int = { x -> zero() + x }
    if (flag()) return 1
    return transform(42) - zero() - 42
}
""")
    run("""
fun zero<T>(): T = 0
fun choose(x: int, tag: bool): int = x
fun choose(x: bool, tag: int): bool = x
fun main(): int = choose(zero(), true)
""")
    run("""
struct Pair<T>(val first: T, val second: T = first)
struct Box<T>(val item: T)
fun zero<T>(): T = 0
fun main(): int {
    val b = Box<int>(zero())
    val pair = Pair(first: b.item)
    return pair.second
}
""")
    run("""
import std.collections
fun zero<T>(): T = 0
fun main(): int {
    val xs = vector<int>()
    xs.push_back(zero())
    return xs[0]
}
""")
    reject("fun zero<T>(): T = 0\nfun f() = zero()", "cannot infer")
    reject("fun zero<T>(): T = 0\nfun use(x: int): int = x\nfun use(x: bool): bool = x\nfun f(): int = use(zero())", "cannot infer")
    reject("struct Box<T>(val item: T)\nfun f(): Box<bool> = Box(42)", "expected bool")
    reject("struct Box<T>(val item: T)\nfun f(): Box<bool> = Box<int>(42)", "expected Box<bool>")
    reject("fun id<T>(x: T): T = x\nfun f(): bool = id(42)", "expected bool")
    reject("using A = typeof(f())\nusing B = typeof(g())\nfun f(): B = g()\nfun g(): A = f()", "cycle")
