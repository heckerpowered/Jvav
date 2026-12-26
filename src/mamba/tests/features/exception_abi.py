"""Exercise native status returns across source files and suspension points."""


def verify(run, reject):
    provider = """
namespace calculations
enum failure { invalid, missing }
fun require_value(n: int) {
    if (n == 0) throw failure.missing
}
fun answer(n: int): int {
    require_value(n)
    if (n < 0) throw failure.invalid
    return n * 2
}
fun check(n: int): bool = answer(n) == 42
fun fraction(n: int): double = answer(n) as double / 2.0
fun label(n: int): string {
    require_value(n)
    return "ok"
}
"""
    run([provider, """
import calculations
var count = 0
struct guard {
    ~guard() { count += 1 }
}
fun outer(n: int): int {
    val g = guard()
    return answer(n)
}
fun main(): int {
    if (outer(21) != 42 || !check(21) || fraction(10) != 10.0 || label(1) != "ok") return 1
    try { discard outer(-1); return 2 } catch (failure.invalid) {}
    try { discard outer(0); return 3 } catch (failure.missing) {}
    if (count != 3) return 4
    if ((try? check(0)) != null || (try? fraction(-1)) != null || (try? label(0)) != null) return 5
    return 0
}
"""])
    run([provider, """
import calculations
import std.concurrency.async
async fun later(n: int): awaitable<int> {
    await yield_now()
    return answer(n)
}
async fun main(): awaitable<int> {
    try { discard await later(0); return 1 } catch (failure.missing) {}
    return await later(21) - 42
}
"""])
    run("""
struct plain(val n: int)
struct book(val title: string)
struct cleanup { ~cleanup() {} }
fun main(): int {
    if (!typeof(plain).is_trivially_destructible) return 1
    if (typeof(book).is_trivially_destructible || typeof(cleanup).is_trivially_destructible) return 2
    return 0
}
""")
