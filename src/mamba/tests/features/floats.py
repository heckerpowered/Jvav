"""Binary32, numeric promotion and saturating explicit conversions."""


def verify(run, reject):
    run("""
import std.math
fun choose(x: float): int = 1
fun choose(x: double): int = 2
fun main(): int {
    val f = -2.5f
    val large = 3.0e38f
    if (choose(abs(f)) != 1 || f.abs() != 2.5f) return 1
    if (choose(min(f, 1.0f)) != 1 || choose(max(1.0, f)) != 2) return 2
    if (choose(midpoint(f, 2.5f)) != 1 || midpoint(large, large) != large) return 3
    if (midpoint(-large, large) != 0.0f || midpoint(4, 7) != 5) return 4
    if (f.pow(2) != 6.25f || pow(0.5, 3) != 0.125 || pow(2, 3) != 8) return 5
    if (coerce_in(f, -1.0f..1.0f) != -1.0f) return 6
    return 0
}
""")
    run("""
struct Point {
    val x: float
    val y: float
}
fun scale(value: float, factor: int16): float = -value * factor + .5F
fun measure(value: float): double = value
fun sum(x: float, y: double): double = x + y
fun rounded(x: int): float = x as float
fun narrow(x: double): float = x as float
fun overload(x: double): int = 1
fun overload(x: float): int = 2
fun main(): int {
    if (sizeof(float) != 4 || sizeof(Point) != 8) return 1
    val point = Point(1.25f, 25e-1f)
    if (scale(point.x, 2) != -2.0f) return 2
    if (measure(point.y) != 2.5 || sum(point.y, 0.5) != 3.0) return 3
    if (overload(1.0f) != 2 || overload(1.0) != 1) return 4
    if (rounded(16777217) != 16777216.0f || narrow(16777217.0) != 16777216.0f) return 5
    constexpr val lost = (16777216.0f + 1.0f) - 16777216.0f
    if (lost != 0.0f) return 6
    return 0
}
""")
    run("""
fun signed(x: double): int8 = x as int8
fun unsigned(x: float): uint8 = x as uint8
fun large(x: double): uint64 = x as uint64
fun widen(x: uint64): double = x as double
fun truncate(x: float): int = x as int
fun ratio(x: float, y: float): float = x / y
fun main(): int {
    if (signed(-123.99) != -123 || truncate(1.99f) != 1) return 1
    if (signed(-1.0e100) != int8.min_value || signed(1.0e100) != int8.max_value) return 2
    if (unsigned(-1.0f) != 0 || unsigned(257.0f) != 255) return 3
    if (large(widen(uint64.max_value)) != uint64.max_value) return 4
    if (truncate(ratio(0.0f, 0.0f)) != 0) return 5
    if (truncate(ratio(1.0f, 0.0f)) != int.max_value) return 6
    if (truncate(ratio(-1.0f, 0.0f)) != int.min_value) return 7
    constexpr val clamped = 18446744073709551616.0 as uint64
    constexpr val negative = -12.99f as int
    if (clamped != uint64.max_value || negative != -12) return 8
    return 0
}
""")
    reject("fun narrow(x: double): float = x", "expected float")
    reject("fun truncate(x: float): int = x", "expected int")
    reject("fun lose(x: int): float = x", "expected float")
    reject("fun overflow(): float = 3.5e38f", "floating-point literal exceeds")
    reject("fun flag(x: bool): float = x as float", "cannot cast")
    run("""
fun mix(n: int, f: float): float requires n >= -40 requires n <= 40 {
    var total = f
    total += n
    return total
}
fun guarded(n: int, f: float): float {
    if (n < 0 || n > 42) return f
    val part = n + 1
    return part + f
}
fun mask(n: int): float = (n & 255) + 1.0f
fun scale(x: float): float = x
fun precise(n: int): float requires n == 16777218 = scale(n)
fun widen(n: uint64): double requires n <= 9007199254740992 = n
fun choices(flag: bool): float {
    val n = flag ? 16777216 : 16777218
    return n
}
fun main(): int {
    if (mix(-1, 43.0f) != 42.0f || guarded(40, 1.0f) != 42.0f) return 1
    if (precise(16777218) != choices(false) || mask(297) != 42.0f) return 2
    if (widen(9007199254740992) != 9007199254740992.0) return 3
    return (choices(false) - choices(true) + 40.0f) as int
}
""", status=42)
    reject("""
fun wide(n: uint64): double requires n <= 9007199254740993 = n
""", "exactly representable")
    reject("""
fun inexact(n: int): float requires n == 16777217 = n
""", "exactly representable")
    reject("""
fun lose(n: int): float = n + 1.0f
""", "exactly representable")
    reject("""
fun partial(n: int): float requires n >= 0 = n
""", "exactly representable")
    reject("""
fun bad(n: int): float requires n >= 0 requires n <= 40 = n + 16777217 + 0.0f
""", "exactly representable")
    reject("""
fun bad(n: int, f: float = n): float = f
""", "exactly representable")
    reject("""
fun bad(flag: bool): float { val n = flag ? 16777216 : 16777217; return n }
""", "exactly representable")
    reject("""
fun bad(n: int): float { var x = 0; while (x < n) { x++; if (x == 16777217) return x }; return 1.0f }
""", "exactly representable")

    run(r"""
import std.math
import std.memory

fun adjacent(value: double, toward: double): uint64 = bit_cast<uint64>(nextafter(value, toward))
fun modulus(value: double): uint64 = bit_cast<uint64>(fmod(value, -0.25))
fun nearest(value: double): uint64 = bit_cast<uint64>(remainder(value, 0.25))

fun main(): int {
    val above: uint64 = 0x3ff0000000000001
    val below: uint64 = 0x3fefffffffffffff
    val sign: uint64 = 0x8000000000000000
    if (adjacent(1.0, 2.0) != above || adjacent(1.0, -2.0) != below) return 1
    if (adjacent(-1.0, -2.0) != (above | sign) || adjacent(-1.0, 0.0) != (below | sign)) return 2
    if (adjacent(-1.0, -1.0) != bit_cast<uint64>(-1.0)) return 3
    if (adjacent(0.0, -0.0) != sign || adjacent(-0.0, 0.0) != 0) return 4
    if (adjacent(0.0, 1.0) != 1 || adjacent(-0.0, -1.0) != (sign | 1)) return 5
    val normal = bit_cast<double>(0x0010000000000000 as uint64)
    if (adjacent(normal, 0.0) != 0x000fffffffffffff) return 6
    val inf = bit_cast<double>(0x7ff0000000000000 as uint64)
    if (adjacent(1.0, inf) != above || adjacent(-inf, 1.0) != 0xffefffffffffffff) return 7
    val nan = bit_cast<double>(0x7ff8000000000001 as uint64)
    if (!is_nan(nextafter(nan, 1.0)) || !is_nan(nextafter(1.0, nan))) return 8
    if (modulus(-0.5) != sign || nearest(-0.5) != sign) return 9
    if (modulus(-0.0) != sign || nearest(-0.0) != sign) return 10
    if (modulus(0.375) != bit_cast<uint64>(0.125) || nearest(0.375) != bit_cast<uint64>(-0.125)) return 11
    if (modulus(-0.375) != bit_cast<uint64>(-0.125) || nearest(-0.375) != bit_cast<uint64>(0.125)) return 12
    if (nearest(0.625) != bit_cast<uint64>(0.125) || nearest(-0.625) != bit_cast<uint64>(-0.125)) return 13
    if (nearest(-0.125) != bit_cast<uint64>(-0.125) || modulus(-0.0625) != bit_cast<uint64>(-0.0625)) return 14
    if (fmod(5.75, 1.5) != 1.25 || remainder(5.75, 1.5) != -0.25) return 15
    return 0
}
""")
