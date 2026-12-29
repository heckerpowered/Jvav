"""Lazy choices, value blocks, bottom expressions and loop result inference."""


def verify(run, reject):
    run("""
fun choose(limit: uint64, ok: bool): uint64 = ok ? 0 : limit == 0 ? 1 : limit
fun count(n: uint32): uint32 = if (n == 0) 1 else n
fun main(): int {
    if (count(0) != 1 || count(12) != 12) return 1
    if (choose(99, true) != 0 || choose(0, false) != 1) return 2
    if (choose(99, false) != 99) return 3
    return 0
}
""")
    run("""
fun positive(n: int?): int {
    val x = n ?: return 8
    return x + 1
}
fun clamped(n: int): int {
    val x = n > 0 ? n : return -1
    return x
}
fun main(): int {
    val a = do {
        val first = 1
        val second = 2
        first + second
    }
    val b = if (a > 1) {
        val n = a + 1
        n * 2
    } else { 0 }
    val c = match (a) {
        3 -> { val y = b + 2; y }
        else -> 0
    }
    if (a != 3 || b != 8 || c != 10) return 1
    if (positive(null) != 8 || positive(1) != 2) return 2
    if (clamped(-2) != -1 || clamped(2) != 2) return 3
    return 0
}
""")
    run("""
fun find(n: int): int? = for (i in 0..<n) {
    if (i < 3) continue
    if (i == 4) break i
}
fun take(n: int): int = while (true) {
    if (n < 0) break 0
    break n
}
fun next(n: int): int? = do {
    if (n > 0) break n + 1
} while (false)
fun main(): int {
    if (find(2) != null || find(8)!! != 4) return 1
    if (take(5) != 5 || take(-3) != 0) return 2
    if (next(0) != null || next(5)!! != 6) return 3
    var n = 0
    val outer = while (true) {
        val inner = while (true) { break n + 1 }
        n = inner
        if (n == 3) break n
    }
    return outer - 3
}
""")
    run("""
enum Failed { missing }
fun unwrap(n: int?): int = n ?: throw Failed.missing
fun pick(n: int?): int {
    val x = try {
        val y = unwrap(n)
        y + 1
    } catch {
        val fallback = 3
        fallback + 1
    }
    return x
}
fun main(): int {
    if (pick(null) != 4 || pick(5) != 6) return 1
    return 0
}
""")
    reject("fun bad(x: bool): int = while (x) { break 3 }", "expected int")
    reject("fun bad(): int = do { val n = 0 }", "expected int")

    run("""
fun consume(value: int?): int = value ?: 1
fun optional(ok: bool) = if (ok) 42 else null
fun main(): int {
    var value: int? = if (true) 5 else null
    value = false ? 5 : null
    if (value.has_value || optional(false).has_value) return 1
    if (optional(true) != null && consume(if (false) null else 41) != 41) return 2
    val numbers: int?[] = {null, 41}
    return consume(numbers[0]) + numbers[1]!!
}
""", status=42)
    run("""
fun present(yes: bool): bool {
    val p: int* = null
    val choice: int*? = if (yes) p else null
    return choice.has_value
}
fun main(): int {
    if (!present(true) || present(false)) return 1
    return 0
}
""")
    run("""
class Base(val n: int)
class One() : Base(1)
class Two() : Base(2)
fun get(yes: bool): int {
    val x: Base = if (yes) One() else Two()
    val y: Base? = if (yes) { val a = 42; Base(a) } else null
    return x.n + (y?.n ?: 0)
}
fun main(): int = get(true) - get(false)
""", status=41)
    reject("fun bad(yes: bool, x: int?): int { val r: int = if (yes) x else 0; return r }", "expected int")
    reject("""
fun bad(): int { val a: int[2] = {0, 2}; return do { a[2] } }
""", "outside the accessible range")
    reject("""
fun bad(): int { val a: int[2] = {0, 2}; return while (true) { break a[2] } }
""", "outside the accessible range")
    reject("""
fun bad(): int { val a: int[2] = {0,42}; var i = 1; val y = do { i = 2; 1 }; return a[i] + y }
""", "outside the accessible range")
    reject("""
fun bad(): int* = do { var x = 1; &x }
""", "may outlive")
    reject("""
fun bad(): int = do { val n = 0; 42/n }
""", "zero divisor")
    run("""
fun main(): int { val a: int[2] = {0,42}; val i = do { val n = 1; n }; return a[i] }
""", status=42)
    reject("""
fun bad(n: int?): int { val a:int[2] = {1,2}; val i = n ?: return a[2]; return i }
""", "outside the accessible range")
    run("""
fun main(): int { val a:int[2] = {1,2}; val n: int? = 42; return n ?: a[2] }
""", status=42)
    reject("""
fun bad(): int { val a:int[2] = {1,2}; val n: int? = null; return n ?: a[2] }
""", "outside the accessible range")
    run("""
fun main(): int { val a:int[2] = {1,42}; val i: int? = null; return a[i ?: 1] }
""", status=42)
    run("""
fun main(): int { val a:int[2] = {1,42}; val i: int? = 1; return a[i ?: 0] }
""", status=42)
    run("""
fun main(): int { val a:int[2] = {1,42}; val i = while(true) {break 1}; return a[i] }
""", status=42)
    run("""
fun main(): int { val a:int[2] = {1,42}; val i = try { 1 } catch { 0 }; return a[i] }
""", status=42)
    run("""
fun main(): int { val a:int[2] = {1,42}; val i = do { var j = 0; while(j < 1) j++; j }; return a[i] }
""", status=42)
    run("""
fun good(flag: bool): int { val a:int[2] = {1,42}; val i = if(flag) 1 else return 42; return a[i] }
fun main(): int = good(false) + good(true) - 42
""", status=42)
    run("""
fun good(flag: bool): int { val a:int[2] = {1,42}; val i = if(flag) {val n=1;n} else {return 42}; return a[i] }
fun main(): int = good(false) + good(true) - 42
""", status=42)
    reject("""
fun bad(): int* { var n = 42; val m:int? = null; val i = m ?: return &n; return null }
""", "may outlive")
    reject("""
fun bad(n:int?): int { val a:int[2] = {1,42}; val i = while(true) { val j = n ?: break a[2]; break j }; return i }
""", "outside the accessible range")
    run("""
fun foo(n: int?): int { val a:int[2] = {1,2}; val v = while(true) { val j = n ?: break 1; break 0 }; return a[v] }
fun main(): int = foo(null) + 40
""", status=42)
    run("""
fun main(): int { var n = 0; val v = for(i in 0..<3) { val x = i==1 ? break 42 : 1; n+=1 }; if(n!=1) return 0; return v ?: 1 }
""", status=42)
    run("""
fun guess(flag: bool): int? = while(true) { val n = flag ? break 42 : 1; break }
fun main(): int {if(guess(false)!=null) return 1; return guess(true)!! }
""", status=42)
    run("""
fun guess(flag: bool): double = while(true) { val n = flag ? break 42 : 1; break 0.5 }
fun main(): int { if(guess(false)!=0.5) return 1; return guess(true) as int }
""", status=42)
    run("""
fun main(): int { var i=0; do {i+=1; val x = i<2 ? continue : 0} while(i<2); return i+40 }
""", status=42)
    run("""
fun main(): int { val n = do { while(true) { val x = true ? break 1 : 0 }; 42 }; return n }
""", status=42)
    run("""
constexpr fun value(flag: bool): int = while(true) { val n = flag ? break 42 : 0; break 1 }
fun main(): int { constexpr val x = value(true); return x }
""", status=42)
    run("""
fun guess(n: int?): int { while(true) { val x = n ?: return 42 } }
fun main(): int = guess(null)
""", status=42)
    run("""
fun main(): int { val x = while(true) { val y = if(true) {break 42} else {break 43} }; return x }
""", status=42)
    run("""
fun main(): int { val y:int = if(true) return 42 else return 1 }
""", status=42)
    run("""
fun main(): int {
    val n = while (true) {
        val inner = while(true) { val y = true ? break 22 : 0 }
        val outer = true ? break inner + 20 : 0
    }
    return n
}
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val k = try { break 42 } catch { break 2 } }
    return n
}
""", status=42)
    reject("""
fun choose(flag: bool): int {
    val x = while (true) { val y: int = if (flag) { break 42 } else { break "bad" } }
    return x
}
""", "cannot deduce a common return type")
    run("""
fun main(): int {
    val n = while (true) { val x = true ? break 42 : 0; break }
    return n
}
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val x = if (false) break else 41; break x + 1 }
    return n
}
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val x = false ? break "a" : break 42; break }
    return n
}
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val x = false ? do { break } : 41; break x + 1 }
    return n
}
""", status=42)
    run("""
var g = 0
fun save(): int { g += 1; return 0 }
pure fun choose(): int { val x = true ? 42 : save(); return x }
fun main(): int = choose()
""", status=42)
    run("""
fun test(v: bool): int? {
    val n = while (true) { val x = v ? break 42 : 0; break }
    return n
}
fun main(): int { if (test(false) != null) return 1; return test(true)!! }
""", status=42)
    run("""
constexpr fun test(): int {
    val n = while (true) { val x = true ? break 42 : 0; break }
    return n
}
fun main(): int { constexpr val n = test(); return n }
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val x = false && (do { break; true }); break 42 }
    return n
}
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val x = false || (do { break 42 }); break }
    return n
}
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val x = true && (do { break 42 }); break }
    return n
}
""", status=42)
    run("""
fun main(): int {
    val n = while (true) { val x = match { true -> break 42; false -> 41; else -> break }; break }
    return n
}
""", status=42)
    run("""
fun get(i: int): int = do {
    if (i > 0) { val x = 42; x } else if (i < 0) 1 else 0
}
fun main(): int {
    if (get(-1) != 1 || get(0) != 0) return 1
    return get(1)
}
""", status=42)
    run("""
using F = (int) -> int?
fun main(): int {
    val f: F = { x -> if (x > 0) return x else null }
    return f(0) ?: f(42)!!
}
""", status=42)

    run(r"""
class Limit(mut var value: int)

var observed = 0
fun consume(limit: Limit, i: int) {
    observed += 1
    if (i == 3) limit.value = 0
}

fun gated(limit: Limit) {
    for (var i = 0; i < 64; i += 1) {
        if (limit.value > 0) consume(limit, i)
    }
}

fun varying(limit: Limit) {
    for (var i = 0; i < 64; i += 1) {
        if (i > limit.value) observed += i
    }
}

fun main(): int {
    val limit = Limit(0)
    gated(limit)
    if (observed != 0) return 1
    limit.value = 2
    gated(limit)
    if (observed != 4 || limit.value != 0) return 2
    limit.value = 60
    varying(limit)
    if (observed != 190) return 3
    var count = 0
    for (var i = 0; i < 64; i += 1) {
        if (limit.value == 0) observed = 0
        count += 1
    }
    if (count != 64 || observed != 190) return 4
    return 0
}
""")

    # Constant evaluation must check a promised fact before using it.
    reject("""
constexpr fun trusted(x: int): int {
    unsafe { __assume(x > 0) }
    return x
}

constexpr val invalid = trusted(0)
fun main(): int = invalid
""", "invalid operation during constant evaluation")

    run(r"""
import std.math.bit

fun bits32(seed: uint32): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 2051; i += 1) total += popcount(seed ^ (i as uint32)) as uint64
    return total
}

fun flags(seed: int): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 512; i += 1) total += (((seed + i) & 1) == 0 ? 19 : 13) as uint64
    return total
}

// The first sum can reach UINT32_MAX exactly. The second exceeds it.
fun full(mask: uint32): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 65537; i += 1) total += (((i as uint32) | mask) & 0xffff) as uint64
    return total
}

fun wide(mask: uint32): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 65538; i += 1) total += (((i as uint32) | mask) & 0xffff) as uint64
    return total
}

fun partial(seed: int, stop: int): uint64 {
    var total: uint64 = uint32.max_value as uint64
    for (var i = 0; i < 256; i += 1) {
        total += ((i + seed) & 3) as uint64
        if (i == stop) return total
    }
    return total
}

fun main(): int {
    val limit = uint32.max_value as uint64
    if (full(65535) != limit || wide(65535) != limit + 65535) return 1
    if (flags(9) != 8192 || flags(-8) != 8192) return 2
    if (partial(0, 1) != limit + 1 || partial(2, 511) != limit + 384) return 3
    if (bits32(0) != 11269 || bits32(uint32.max_value) != 54363) return 4
    return 0
}
""")
