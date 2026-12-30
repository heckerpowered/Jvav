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

    run(r"""
import std.format
import std.format.integer
import std.memory

fun write_slice(value: int64, length: usize, trailing: usize, first: bool): bool {
    var storage: byte[80] = {}
    val bytes = span<byte>(storage)
    bytes[0] = '#'
    bytes[length + 1] = '#'
    if (!format_into(bytes.subspan(1, length), integer_format(value, 2), trailing, first)) return false
    if (bytes[0] != '#' || bytes[length + 1] != '#') return false
    val begin: usize = first && value < 0 ? 1 : 0
    if (begin != 0 && bytes[1] != '-') return false
    val bits = value == int64.min_value ? (1 as uint64) << 63 : value as uint64
    for (var i = begin; i < length; i += 1) {
        val shift = length - 1 - i + trailing
        val on = shift < 64 && ((bits >> (shift as int)) & 1) != 0
        if (bytes[i + 1] != (on ? '1' : '0')) return false
    }
    return true
}

fun main(): int {
    for (var n: usize = 1; n <= 73; n += 1) {
        if (!write_slice(0x6b7f8421e053daa5, n, 0, false)) return 1
        if (!write_slice(0x6b7f8421e053daa5, n, 7, true)) return 2
        if (!write_slice(int64.min_value, n, 0, true)) return 3
        if (!write_slice(int64.min_value, n, 63, false)) return 4
        if (!write_slice(int64.min_value, n, 64, false)) return 5
    }
    return 0
}
""")

    run(r"""
import std.format.integer
import std.memory

fun check_slice(value: int64, base: int, length: usize, trailing: usize, first: bool): bool {
    var storage: byte[80] = {}
    val bytes = span<byte>(storage)
    bytes[0] = '#'
    bytes[length + 1] = '#'
    if (!format_into(bytes.subspan(1, length), integer_format(value, base), trailing, first)) return false
    if (bytes[0] != '#' || bytes[length + 1] != '#') return false
    val begin: usize = first && value < 0 ? 1 : 0
    if (begin != 0 && bytes[1] != '-') return false
    val alphabet: string_view = "0123456789abcdef"
    val radix = base as uint64
    var remaining = value < 0 ? (0 as uint64) - (value as uint64) : value as uint64
    for (var n: usize = 0; n < trailing && remaining != 0; n += 1) remaining /= radix
    for (var i = length; i > begin; i -= 1) {
        val digit = (remaining % radix) as usize
        if (digit >= alphabet.size() || bytes[i] != alphabet[digit]) return false
        remaining /= radix
    }
    return true
}

fun main(): int {
    for (var base = 2; base <= 16; base *= 2) {
        for (var n: usize = 1; n <= 73; n += 1) {
            if (!check_slice(0x6b7f8421e053daa5, base, n, 0, false)) return 1
            if (!check_slice(-0x1f0977237a8bfcde, base, n, 3, true)) return 2
            if (!check_slice(int64.min_value, base, n, 0, true)) return 3
            if (!check_slice(int64.min_value, base, n, 63, false)) return 4
            if (!check_slice(int64.min_value, base, n, usize.max_value, false)) return 5
        }
    }
    for (var trailing: usize = 0; trailing <= 21; trailing += 1) {
        if (!check_slice(int64.min_value, 10, 22, trailing, true)) return 6
        if (!check_slice(1234567890123456789, 10, 7, trailing, false)) return 7
    }
    if (!check_slice(-99999, 10, 13, usize.max_value, true)) return 8
    return 0
}
""")

    run(r"""
import std.io
import std.text
import std.format.integer

fun main(): int {
    for (var n: usize = 0; n <= 65; n += 1) {
        val pad = "a".repeat(n)
        if (format(pad, "") != pad) return 1
        if (format(pad, 23, ":", hex(31)) != pad + "23:1f") return 2
        for (var i: usize = 0; i <= n; i += 1) {
            val left = "a".repeat(i)
            val right = "b".repeat(n - i)
            if (format(left, "猫", right) != left + "猫" + right) return 3
            // The two bytes of a scalar can arrive from separate items.
            if (format(left, 0xc3 as char8, 0xa9 as char8, right) != left + "é" + right) return 4
            val text = format(left, 0 as char8, right)
            if (text.size() != n + 1 || i >= text.size()) return 5
            if (text[i] != 0) return 6
        }
    }
    return 0
}
""")

    run(r"""
import std.io
import std.text
import std.format.integer

private fun escaped(n: usize): string_buffer {
    val b = string_buffer()
    val s = "y".repeat(n)
    discard b.print(s)
    return b
}

fun main(): int {
    for (var n: usize = 0; n <= 84; n += 1) {
        val b = string_buffer()
        if (b.size != 0 || b.capacity != 0) return 1
        val alias = b
        val x = "x".repeat(n)
        if (!b.print(x) || alias.capacity != n || b.size != n) return 2
        val old = b.view()
        val another = alias.view()
        if (!b.print("α") || b.to_string() != x + "α") return 3
        if (old != x || another != x || b.size != n + 2) return 4
        alias.reserve(256)
        val frozen = b.view()
        b.clear()
        if (b.capacity != 256 || b.size != 0) return 5
        if (!alias.print("new") || b.take() != "new" || b.capacity != 256) return 6
        if (old != x || frozen != x + "α") return 7

        val second = escaped(n)
        val y = "y".repeat(n)
        val snapshot = second.view()
        second.clear()
        if (second.capacity != 0 || !second.print(x) || second.take() != x) return 8
        if (second.capacity != 0 || snapshot != y) return 9
        if (!second.print(x) || second.take() != x || second.capacity != 0) return 10
        second.reserve(n + 1)
        if (!second.print(x)) return 11
        val taken = second.take()
        if (taken != x || second.capacity != n + 1 || second.size != 0) return 12
        if (!second.print("z") || taken != x) return 13
        val grown = string_buffer()
        for (var k: usize = 0; k < n; k += 1) {
            if (!grown.print('x')) return 14
            if (grown.view().size() != k + 1) return 15
        }
        if (grown.take() != x) return 16
        val built = build_string {
            this.print(x, "😀")
            this.print(17, hex(255))
        }
        if (built != x + "😀17ff") return 17
        if (!grown.print("ok")) return 18
        if (grown.print('\xc3') || grown.to_string() != "ok") return 19
        if (!grown.print('\xc3', '\xa9') || grown.take() != "oké") return 20
    }
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.text
import std.memory
import std.memory.buffer

fun main(): int {
    for (var n: usize = 0; n <= 67; n += 1) {
        val name = "A".repeat(n) + "\0" + "字💎"
        val tail = string_view(name)
        val expected = "v=" + name + "\n"
        for (var cap: usize = 0; cap <= expected.size() + 1; cap += 1) {
            val out = memory_buffer(cap)
            val alias = out
            if (!out.print("")) return 1
            if (out.println("v=", tail) != (cap >= expected.size())) return 2
            if (alias.size != (cap >= expected.size() ? expected.size() : 0)) return 3
            for (var i: usize = 0; i < cap && i < expected.size(); i += 1) {
                if (i >= alias.bytes.length || alias.bytes[i] != expected[i]) return 4
            }
            alias.clear()
            if (print(out, "9") != (cap > 0)) return 5
            val prior = out.size
            val fits = prior + tail.size() <= cap
            if (print(alias, tail) != fits) return 6
            if (out.size != (fits ? prior + tail.size() : prior)) return 7
            if (cap > 0 && (out.bytes.length == 0 || out.bytes[0] != 57)) return 8
            if (!alias.print(string_view(""))) return 9
        }
        val data = byte[](name.size() + 4)
        val bytes = data.writable
        for (var cap: usize = 0; cap < bytes.length; cap += 1) {
            bytes[cap] = 77
            var output = memory_print_buffer(bytes.data, cap, 0)
            unsafe {
                if (print_value_nolock(&output, tail) != (name.size() <= cap)) return 10
            }
            if (output.used != (name.size() <= cap ? name.size() : cap) || bytes[cap] != 77) return 11
            for (var i: usize = 0; i < output.used; i += 1) {
                if (i >= bytes.length || i >= name.size() || bytes[i] != name[i]) return 12
            }
        }
    }
    return 0
}
""")
