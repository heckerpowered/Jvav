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
    run(["""
namespace handles
enum failure { other, missing }
var destroyed = 0
fun drops(): int = destroyed
class Box {
    val n: int
    ~Box() { destroyed += 1 }
}
fun make(ok: bool): Box {
    if (!ok) throw failure.missing
    return Box(42)
}
fun maybe(ok: bool): Box? {
    if (!ok) throw failure.missing
    return null
}
fun text(ok: bool): string {
    if (!ok) throw failure.missing
    return ""
}
fun items(ok: bool): int[] {
    if (!ok) throw failure.missing
    val empty: int[][1] = {}
    return empty[0]
}
""", """
import handles
fun outer(ok: bool): Box = make(ok)
fun check(): int {
    val b = try? outer(true)
    if ((b?.n ?: 0) != 42) return 1
    if ((try? outer(false)).has_value) return 2
    val empty = try? maybe(true)
    if (!empty.has_value || empty!! != null || (try? maybe(false)).has_value) return 3
    if ((try? text(true) ?: "missing") != "" || (try? text(false)).has_value) return 4
    if ((try? items(true) ?: {1}).length != 0 || (try? items(false)).has_value) return 5
    try { discard outer(false); return 6 } catch (failure.missing) {}
    return 0
}
fun main(): int {
    val result = check()
    if (result != 0) return result
    return drops() - 1
}
"""])
    run("""
enum failure { missing, invalid }
var value = 42
fun nullable(ok: bool): int* {
    if (!ok) throw failure.invalid
    return null
}
fun checked(p: int*): int* {
    if (p == null) throw failure.missing
    return p
}
fun lookup(ok: bool): ref int {
    if (!ok) throw failure.missing
    return ref value
}
class Item(val n: int)
fun choose(n: int): Item {
    if (n == 1) throw failure.missing
    if (n == 2) throw failure.invalid
    return Item(n)
}
fun main(): int {
    val p = try? nullable(true)
    if (!p.has_value || (try? nullable(false)).has_value) return 1
    if ((try? checked(null)).has_value || checked(&value) != &value) return 2
    if (lookup(true) != 42) return 3
    try { discard lookup(false); return 4 } catch (failure.missing) {}
    try { discard choose(1); return 5 } catch (failure.missing) {}
    try { discard choose(2); return 6 } catch (failure.invalid) {}
    return choose(0).n
}
""")
