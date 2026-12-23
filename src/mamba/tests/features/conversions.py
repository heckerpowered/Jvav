"""Lossless tests must agree in constant evaluation and at runtime."""


def verify(run, reject):
    run("""
fun small(x: int): uint8? = x as? uint8
fun signed(x: uint64): int64? = x as? int64
fun precise(x: int): float? = x as? float
fun narrow(x: double): float? = x as? float
fun integral(x: double): int? = x as? int
fun unsigned(x: double): uint64? = x as? uint64
fun wide(x: uint64): double? = x as? double
fun div(a: double, b: double): double = a / b
fun reduce(a: float): float = a + 16777218
fun main(): int {
    constexpr val a = 300 as? uint8
    constexpr val b = 16777217 as? float
    constexpr val c = 16777218 as? float
    constexpr val d = 3.75 as? int
    if (a.has_value || b.has_value || !c.has_value || d.has_value) return 1
    if (small(300) != null || null != small(-1) || small(255)!! != 255) return 2
    if (signed(uint64.max_value) != null || signed(5)!! != 5) return 3
    if (precise(16777217) != null || precise(16777218)!! != reduce(0.0f)) return 4
    if (integral(3.75) != null || integral(42.0)!! != 42 || integral(-0.0)!! != 0) return 5
    if (wide(uint64.max_value) != null || unsigned(18446744073709551616.0) != null) return 6
    val inf = div(1.0, 0.0)
    val nan = div(0.0, 0.0)
    if (integral(inf) != null || integral(-inf) != null || integral(nan) != null) return 7
    if (narrow(inf) == null || narrow(nan) == null || narrow(0.1) != null) return 8
    if (3.75 as int * 2 != 6 || -3.75 as int != -3) return 9
    return 0
}
""")
    run("""
var effects = 0
fun mark(x: int): int {
    effects += 1
    return x
}
fun pick(x: bool): int = x ? mark(1) : mark(2)
fun load(x: int?): int = x!!
fun get(x: int?): int = try { x!! } catch { 7 }
fun main(): int {
    val x = pick(true) + pick(false)
    val y = if (x == 3) { mark(4) } else { mark(0) }
    val z = 5 as? uint8 ?: 0
    if (x != 3 || y != 4 || z != 5 || effects != 3) return 1
    if ((try? load(null) ?: 8) != 8 || get(null) != 7 || get(3) != 3) return 2
    val a: int*? = null
    val b: int*? = null as int*
    if (a != null || b == null || b!! != null) return 3
    val blank: string? = ""
    val nothing: string? = null
    val nested: string?? = nothing
    if (blank == null || nothing != null || nested == null || nested!! != null) return 4
    return 0
}
""")
    reject("fun lossy(a: float): float = a + 16777217", "operator")
    reject("fun wrong(x: int?): int = x + 1", "operator")
    reject("fun wrong(x: int): int = x!!", "operator")
    reject("noexcept fun bad(x: int?): int = x!!", "noexcept")
    reject("fun old(n: int): double = (double)n")
    reject("fun old(x: int?): int = x ?? 1")
    reject("fun old(): void* = nullptr")
    run("""
fun main(): int {
    val nullptr = 42
    val as = 1
    val empty: int?? = null
    if (empty != null) return 1
    return nullptr - 41 - as
}
""")
    run("""
struct Pair(val a: int, val b: int)
struct Row {
    var pad = 3
    var cells: int[2] = {10, 32}
}
class Table {
    var cells: int[2] = {1, 2}
}
var evaluations = 0
fun pick(i: usize): usize {
    evaluations += 1
    return i
}
fun fits(i: usize): bool requires i <= 1 {
    var row = Row()
    var table = Table()
    val a = &row.cells[pick(i)]
    val b = &table.cells[pick(i)]
    val first = unsafe (a as? Pair*)
    val second = unsafe (b as? Pair*)
    return (first != null) == (i == 0) && (second != null) == (i == 0)
}
unsafe fun fits(p: int*, n: usize, i: usize): bool requires i <= n unsafe requires __readable(p, n) {
    val raw = (p + i) as void*
    return unsafe (raw as? Pair*) != null
}
unsafe fun read(p: uint8*, n: usize): int unsafe requires __readable(p, n) {
    val q = unsafe (p as? Pair*)
    if (q == null) return -1
    return q!!.a + q!!.b
}
fun main(): int {
    if (!fits(0) || !fits(1) || evaluations != 4) return 1
    var cells: int[2] = {10, 32}
    var pair = Pair(10, 32)
    unsafe {
        val p = &cells[0]
        if (!fits(p, 2, 0) || fits(p, 2, 1) || fits(p, 2, 2)) return 2
        val bytes = &pair as uint8*
        if (read(bytes, 7) != -1 || read(bytes, 8) != 42) return 3
        if ((bytes + 1) as? int* != null || (bytes + 8) as? uint8* != null) return 4
    }
    return 42
}
""", status=42)
    reject("""
fun leak(): int*? { var x = 42; return unsafe (&x as? int*) }
""", "outlive")
    reject("""
fun read(): int { var x = 42; val p = unsafe (&x as void* as uint64*); return *p as int }
""", "outside")
    reject("""
fun write(p: view int*): uint32*? = unsafe (p as? uint32*)
""", "cannot cast")
    run("""
struct Pair(val a: int, val b: int)
fun fits(items: int[], i: int): bool {
    if (i < 0 || i >= items.length) return false
    val p = &items[i]
    return unsafe (p as? view Pair*) != null
}
fun main(): int {
    if (!fits({10, 32}, 0) || fits({10, 32}, 1) || fits({1}, 0)) return 1
    var items = {42}
    val p = &items[0]
    items = {1, 2}
    if (unsafe (p as? view Pair*) != null) return 2
    return *p
}
""", status=42)
    reject("""
class Row { val cells: int[2] = {1, 2} }
fun leak(): view int* { val row = Row(); return &row.cells[0] }
""", "outlive")
    reject("""
fun leak(): view int*? { val a = {42}; return unsafe (&a[0] as? view int*) }
""", "outlive")
