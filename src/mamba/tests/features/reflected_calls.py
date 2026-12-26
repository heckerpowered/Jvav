"""Top-level reflected aliases use the static type of an unevaluated call."""


def verify(run, reject):
    run("""
import std.type_traits
using result = typeof(get_value())
fun get_value(): int {
    var value: result = 41
    return value + 1
}
fun echo(value: result): result = value
fun main(): int {
    if (!is_same<result, int>()) return 1
    return echo(get_value()) - 42
}
""")
    run("""
import std.type_traits
fun get_value() = forward(42)
using result = typeof(get_value())
fun forward(value: int) = value
fun main(): int {
    if (!is_same<result, int>()) return 1
    return get_value() - 42
}
""")
    run("""
import std.type_traits
using result = typeof(pick(1))
using other = typeof(pick(false))
using pointed = typeof(address()).element_type
fun pick(x: bool): bool = x
fun pick(x: int): int = x
fun address(): int* = null
fun main(): int {
    if (!is_same<result, int>() || !is_same<other, bool>()) return 1
    if (!is_same<pointed, int>()) return 2
    if (pick(false)) return 3
    return pick(0)
}
""")
    run(["""
import std.type_traits
import hardware
using imported = typeof(read())
using qualified = typeof(hardware.read())
fun main(): int {
    if (!is_same<imported, page_id>() || !is_same<qualified, page_id>()) return 1
    return 0
}
""", """
namespace hardware
distinct page_id = uint32
fun read(): page_id = page_id(1)
"""])
    run("""
import std.type_traits
using result = typeof(outer(inner()))
using word = typeof(42)
fun inner(): word = 1
fun outer(n: word): bool = n > 0
fun main(): int {
    if (!is_same<result, bool>()) return 1
    return 0
}
""")
    run("""
import std.type_traits
using projected<T> = typeof(choose(*(null as T*)))
fun accept(a: projected<int>): int = a
fun choose(x: int): int = x
fun choose(x: bool): bool = x
fun main(): int {
    if (!is_same<projected<bool>, bool>()) return 1
    return accept(0)
}
""")
    run("""
import std.type_traits
using result = typeof(identity(42))
fun identity<T>(value: T): T = value
fun main(): int {
    if (!is_same<result, int>()) return 1
    return identity(0)
}
""")
    run("""
import std.io
using result = typeof(get_value())
fun get_value(): int {
    println("unexpected evaluation")
    return 0
}
fun main(): result = 0
""")
    run("""
fun unrelated(): int = later()
using result = typeof(get_value())
fun get_value() = 1
fun later(): result = 0
fun main(): int = unrelated()
""")
    run("""
import std.type_traits
using Result = typeof(get_value())
fun get_value(): Result = 42
using Indirect = typeof(first())
fun first(): Indirect = second()
fun second(): Indirect {
    val value = get_value()
    return value
}
fun main(): int {
    if (!is_same<Result, int>() || !is_same<Indirect, int>()) return 1
    return first() - 42
}
""")
    run("""
import std.type_traits
using Item = typeof(seed)
val seed: Item = 40
using Result = typeof(next())
fun next() {
    val local: Result = 2
    return local
}
fun main(): int {
    if (!is_same<Item, int>() || !is_same<Result, int>()) return 1
    return seed + next() - 42
}
""")
    run("""
import std.type_traits
distinct page_id = int
using Page = typeof(identity(page_id(42)))
fun identity<X>(x: X): Page = x
using Flag = typeof(explicit_id<bool>(true))
fun explicit_id<X>(x: X): Flag = x
fun main(): int {
    if (!is_same<Page, page_id>() || !is_same<Flag, bool>()) return 1
    return (identity(page_id(42)) as int) - 42
}
""")
    run("""
import std.type_traits
using Answer = typeof(pick(42))
fun pick(x: bool): bool = x
fun pick(x: int): Answer = x
using Left = typeof(left())
using Right = typeof(right())
fun left(): Right = 42
fun right(): Left = left()
fun main(): int {
    if (!is_same<Answer, int>() || !is_same<Right, Left>()) return 1
    return pick(42) - right()
}
""")
    run("""
import std.type_traits
using Result<X> = typeof(echo(*(null as X*)))
fun echo<Y>(x: Y): Result<Y> = x
fun main(): int {
    if (!is_same<Result<bool>, bool>() || !is_same<Result<int>, int>()) return 1
    if (!echo(true)) return 2
    return echo(0)
}
""")
    run("""
fun factorial(n: int) {
    if (n > 1) return n * factorial(n - 1)
    return 1
}
fun even(n: int) = n > 0 ? odd(n - 1) : true
fun odd(n: int) = n > 0 ? even(n - 1) : false
fun choose<T>(v: T, retry: bool) {
    if (retry) return choose(v, false)
    return v
}
fun main(): int {
    if (odd(4) || !choose(true, true)) return 1
    return choose(factorial(5), true) - 120
}
""")
    run("""
using Result = typeof(get_value())
fun get_value() = seed
constexpr val seed: Result = 42
fun main(): int = get_value() - 42
""")
    reject("val x = f()\nfun f() = x", "initializer cycle")
    reject("val x: int = f()\nfun f() = x", "initializer cycle")
    reject("using T = typeof(get_value())\nfun get_value(): T = get_value()", "cycle")
    reject("using T = typeof(f())\nfun f(): T = g()\nfun g(): T = f()\nfun unrelated(): T = 42", "cycle")
    reject("using T = typeof(f())\nfun f(): T = 42\nfun bad(): T = false", "expected int")
    reject("using T = typeof(f(true))\nfun f(x: int): T = x", "expected int")
    reject("using T = typeof(missing())", "undeclared function 'missing'")
    reject("using T = typeof(get_value(true))\nfun get_value(): int = 1", "wrong number of arguments")
    reject("using R = int[1..5]\nfun get_value(): R = 2\nusing T = typeof(get_value())\nfun bad(): T = 7", "range R")
    run("""
fun identity<T>(x: T) = x
using result = typeof(identity(7))
fun echo(x: result): int = x
fun main(): int = echo(0)
""")
    run("""
using result = typeof(get_value())
fun get_value() = answer
constexpr val answer = 42
fun main(): int {
    val v: result = get_value()
    return v - 42
}
""")
