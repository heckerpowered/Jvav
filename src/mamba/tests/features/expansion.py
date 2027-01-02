"""Compile-time iteration, run-time effects and instantiation boundaries."""


def verify(run, reject):
    run("""
private forceinline fun scale<val W: int>(x: int): int {
    return x * W
}
private fun row<val W: int>(x: int): int {
    return scale<W>(x)
}
fun main(): int = row<4>(3) + row<5>(6)
""", status=42)
    reject("""
forceinline fun recursive(n: int): int {
    if (n == 0) return 0
    return recursive(n - 1)
}
""", "recursive forceinline")
    run("""
fun prefix(n: int): int {
    var total = 0
    for constexpr (i in 0..<10) {
        if constexpr (i == 4) break
        if constexpr (i == 6) missing()
        if (i >= n) break
        if (i == 1) continue
        total += i
    }
    return total
}
fun main(): int {
    if (prefix(2) != 0 || prefix(3) != 2 || prefix(10) != 5) return 1
    return 0
}
""")
    run("""
fun main(): int {
    var result = 0
    constexpr val stop = 3
    for constexpr (i in -1..stop) {
        if constexpr (i == 1) continue
        if constexpr (i == 1) invalid()
        result += i
    }
    for constexpr (i in 2..<2) missing()
    if constexpr (false) missing()
    return result - 4
}
""")
    run("""
fun main(): int {
    var result = 0
    for constexpr (i in 0..<4) {
        for constexpr (j in 0..<8) {
            if constexpr (i == j) break
            result += j
        }
    }
    return result - 4
}
""")
    run("""
fun sum<T...>(args: T...): int {
    var total = 0
    for (x in args) {
        if (x == 7) continue
        if (x < 0) break
        total += x
    }
    return total
}
fun main(): int = sum(1, 7, 4, -1, 9) - 5
""")
    run("""
fun find(x: int): int? = for constexpr (i in 0..3) {
    if (i == x) break i * 10
}
fun main(): int {
    if (find(8) != null) return 1
    return find(2)!! - 20
}
""")
    run("""
fun main(): int {
    val result = for constexpr (i in 0..4) {
        if constexpr (i == 3) break i
    }
    return result - 3
}
""")
    reject("""
fun invalid(n: int) {
    for constexpr (i in 0..<n) {}
}
""", "for constexpr requires")
    reject("""
fun invalid(n: int) {
    for constexpr (i in 0..<8) {
        if (n > 0) { if constexpr (i == 3) break }
        if constexpr (i == 4) missing()
    }
}
""", "missing")
