"""Verify single-pass formatting, snapshots and string output."""


def verify(run, reject):
    run(r"""
import std.time
import std.io
import std.format.integer

fun main(): int {
    val text = format("{}", hex(42), -123, true)
    if (text != "{}2a-123true") return 1
    val buffer = string_buffer()
    buffer.reserve(64)
    if (!println(buffer, text)) return 2
    val snapshot = buffer.to_string()
    discard print(buffer, "abc")
    if (buffer.take() != snapshot + "abc" || buffer.size != 0) return 3
    val result = build_string {
        this.println(123)
        this.print("xyz")
    }
    if (result != format("123", '\n', "xyz")) return 4
    if (format(1.seconds) != "1s") return 5
    if (format(uint64.max_value) != "18446744073709551615") return 7
    val full = string_buffer()
    discard full.print("abc")
    val saved = full.view()
    full.clear()
    discard full.print("def")
    if (saved != "abc" || full.take() != "def") return 6
    return 0
}
""")

    run(r"""
import std.format
import std.format.integer
import std.io
import std.memory
constexpr {
    assert(format_int(-42, 2) == "-101010")
    assert(format_int(15, 16) == "f")
    assert(format_int(0, 10) == "0")
    assert(format_int(31, 1) == "")
}
fun check(value: int64, base: int, expected: string_view): bool {
    val item = integer_format(value, base)
    if (format_int(value, base) != expected || formatted_size(item) != expected.size()) return false
    if (format(item) != expected) return false
    var bytes: byte[65] = {}
    val digits = span<byte>(bytes)
    for (var i: usize = 0; i < expected.size(); i += 1) {
        if (!format_into(digits.subspan(i, 1), item, expected.size() - i - 1, i == 0)) return false
        if (digits[i] != expected[i]) return false
    }
    return true
}
fun main(): int {
    if (!check(int64.min_value, 10, "-9223372036854775808")) return 1
    if (!check(int64.max_value, 10, "9223372036854775807")) return 2
    if (!check(int64.min_value, 16, "-8000000000000000")) return 3
    if (!check(int64.min_value, 8, "-1000000000000000000000")) return 4
    if (!check(int64.min_value, 2, "-1000000000000000000000000000000000000000000000000000000000000000")) return 5
    if (!check(0, 4, "0") || !check(-255, 4, "-3333") || !check(35, 6, "55")) return 6
    if (!check(-42, 13, "-33") || !check(168, 13, "cc")) return 7
    if (!check(0, 17, "") || !check(7, 1, "")) return 8
    if (!check(0, 10, "0") || !check(-1, 10, "-1")) return 9
    var power: int64 = 10
    for (var digits = 1; digits <= 18; digits += 1) {
        if (formatted_size(dec(power - 1)) != digits as usize) return 10
        if (formatted_size(dec(power)) != (digits + 1) as usize) return 11
        if (formatted_size(dec(-power)) != (digits + 2) as usize) return 12
        if (digits < 18) power *= 10
    }
    return 0
}
""")

    run([r"""
namespace std.format
fun format_int(value: int64, base: int): string = "local"
""", r"""
import std.format
import std.io
import std.format.integer
fun main(): int = format_int(42, 10) == "local" && format(dec(42)) == "42" ? 0 : 1
"""])

    # Both the application and the private formatter instantiate
    # count_leading_zeros first, using unrelated widths.
    run(r"""
import std.math.bit
import std.format
fun digits(value: uint8): int = count_leading_zeros<uint8>(value)
fun show(value: int64): string = hexadecimal(value)
fun main(): int = digits(3) == 6 && show(4660) == "1234" ? 0 : 1
""")
