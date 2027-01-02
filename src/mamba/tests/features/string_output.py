"""Verify single-pass formatting, snapshots and string output."""


def verify(run, reject):
    run(r"""
import std.io
import std.io.buffer
import std.memory
import std.memory.buffer

struct point(val x: int, val y: int)
fun print_to<Output: output_buffer>(out: Output, p: view point) {
    out.print("(", p.x, ", ", p.y, ")")
}
struct row(val label: string, val start: point, val end: point) : formattable {
    view fun format_to<Output: output_buffer>(out: Output) {
        out.print(this.label, "=", this.start)
        out.print("->", this.end)
    }
}

var visits = 0
fun next(): int {
    visits += 1
    return visits
}
struct counted(val base: int) : formattable {
    val current: int get() = this.base + next()
    view fun format_to<Output: output_buffer>(out: Output) {
        out.print(this.current)
    }
}
struct wrapper(val child: counted) : formattable {
    view fun format_to<Output: output_buffer>(out: Output) {
        out.print("[", this.child, "]")
    }
}

fun main(): int {
    val data = row("猫", point(-4, 807), point(int.min_value, 0))
    val expected = "猫=(-4, 807)->(-2147483648, 0)"
    if (format(data) != expected) return 1
    val out = string_buffer()
    out.reserve(128)
    if (!out.println(":", data) || out.take() != ":" + expected + "\n") return 2
    val fixed = memory_buffer(byte[](expected.size()))
    if (fixed.print(data) != expected.size()) return 3
    for (var i: usize = 0; i < expected.size(); i += 1) {
        if (fixed.bytes[i] != expected[i]) return 4
    }
    if (!out.print(wrapper(counted(10))) || visits != 1 || out.take() != "[11]") return 5
    if (format(wrapper(counted(10))) != "[12]" || visits != 2) return 6
    println(data)
    return 0
}
""", output="猫=(-4, 807)->(-2147483648, 0)\n")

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

fun link(speed: uint64?): string = speed?.bit_rate(precision: 2, trim: false) ?: "Unknown"

fun main(): int {
    if (link(null) != "Unknown" || link(2500000000) != "2.50 Gbps") return 1
    if (bit_rate(2500000000) != "2.5 Gbps" || byte_rate(125000000) != "125 MB/s") return 2
    if (byte_size(1536000) != "1.536 MB" || binary_size(1536000) != "1.46 MiB") return 3
    val n: uint64 = 2500000000
    if (n.bit_rate(unit: data_unit.mega, precision: 1, trim: false) != "2500.0 Mbps") return 4
    if (n.byte_rate(separator: "", decimal_point: ",") != "2,5GB/s") return 5
    if (n.byte_size(unit: data_unit.base) != "2500000000 B") return 6
    val bytes = 1536
    if (bytes.binary_size(precision: 0) != "2 KiB") return 7
    if (byte_rate(bytes, unit: data_unit.automatic_binary) != "1.5 KiB/s") return 8
    if (bit_rate(0) != "0 bps" || bit_rate(1000) != "1 kbps" || byte_size(-1) != "") return 9
    if (byte_size(999995, precision: 2) != "1 MB") return 10
    if (byte_size(999995, precision: 2, unit: data_unit.kilo, trim: false) != "1000.00 kB") return 11
    if (byte_size(999995, precision: 2, rounding: data_rounding.down) != "999.99 kB") return 12
    if (binary_size(1048575, trim: false) != "1.00 MiB") return 13
    if (bit_rate(1, unit: data_unit.giga, rounding: data_rounding.up) != "0.01 Gbps") return 14
    if (binary_size(1, precision: 10, unit: data_unit.kibi) != "0.0009765625 KiB") return 15
    if (byte_size(uint64.max_value, unit: data_unit.base) != "18446744073709551615 B") return 16
    if (byte_size(uint64.max_value, precision: 18) != "18.446744073709551615 EB") return 17
    if (binary_size(uint64.max_value, precision: 18) != "15.999999999999999999 EiB") return 18
    return 0
}
""")
    reject("import std.format\nfun bad(): string = bit_rate(100, precision: 19)", "data_precision")
    reject("import std.format\nfun bad(): string = binary_size(1, precision: -1)", "data_precision")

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
    assert(binary(-42) == "-101010" && octal(-42) == "-52")
    assert(decimal(-42) == "-42" && hexadecimal(-42) == "-2a")
}
fun check(value: int64, base: int, expected: string_view): bool {
    val item = integer_format(value, base)
    if (format_int(value, base) != expected || formatted_size(item) != expected.size()) return false
    if (format(item) != expected) return false
    if (base == 2 && value.binary() != expected) return false
    if (base == 8 && value.octal() != expected) return false
    if (base == 10 && value.decimal() != expected) return false
    if (base == 16 && value.hexadecimal() != expected) return false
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
            if (!out.println("v=", tail)) return 2
            if (alias.size != expected.size() || alias.bytes.length < alias.size) return 3
            for (var i: usize = 0; i < expected.size(); i += 1) {
                if (i >= alias.bytes.length || alias.bytes[i] != expected[i]) return 4
            }
            alias.clear()
            if (!print(out, "9") || !print(alias, tail)) return 5
            if (out.size != 1 + tail.size() || !alias.print(string_view(""))) return 6
            if (out.bytes.length == 0 || out.bytes[0] != 57) return 7

            // A buffer backed by caller storage cannot grow. The whole record, including
            // the final newline, must fit before the first byte changes.
            val storage = byte[](cap + 1)
            val dst = storage.writable
            for (var i: usize = 0; i < dst.length; i += 1) dst[i] = 77
            val fixed = memory_buffer(dst.subspan(0, cap))
            val other = fixed
            if (fixed.print("") != 0) return 8
            try {
                if (fixed.println("v=", tail) != expected.size() || cap < expected.size()) return 9
            } catch (buffer_error.overflow) {
                if (cap >= expected.size()) return 10
            }
            if (other.size != (cap >= expected.size() ? expected.size() : 0)) return 11
            for (var i: usize = 0; i < dst.length; i += 1) {
                if (i < other.size) {
                    if (i >= expected.size() || dst[i] != expected[i]) return 12
                } else if (dst[i] != 77) return 13
            }
            other.clear()
            if (cap != 0 && print(fixed, "9") != 1) return 14
            val prior = fixed.size
            val fits = tail.size() <= cap - prior
            try {
                if (print(other, tail) != tail.size() || !fits) return 15
            } catch (buffer_error.overflow) {
                if (fits) return 16
            }
            if (fixed.size != (fits ? prior + tail.size() : prior)) return 17
            if (cap != 0 && (dst.length == 0 || dst[0] != 57)) return 18
            if (other.print(string_view("")) != 0) return 19
        }
        val data = byte[](name.size() + 4)
        val bytes = data.writable
        for (var cap: usize = 0; cap < bytes.length; cap += 1) {
            bytes[cap] = 77
            var output = memory_print_buffer(bytes.data, cap, 0)
            unsafe {
                if (print_value_nolock(&output, tail) != (name.size() <= cap)) return 20
            }
            if (output.used != (name.size() <= cap ? name.size() : cap) || bytes[cap] != 77) return 21
            for (var i: usize = 0; i < output.used; i += 1) {
                if (i >= bytes.length || i >= name.size() || bytes[i] != name[i]) return 22
            }
        }
    }
    return 0
}
""")

    run(r"""
import std.io
import std.text
import std.format.integer

var visits = 0
struct counted : formattable {
    view fun format_to<Output: output_buffer>(dst: Output) {
        visits += 1
        dst.print("猫")
    }
}

fun main(): int {
    val expected = "⚙\0-2147483648:18446744073709551615:é\n"
    for (var capacity: usize = 0; capacity <= 96; capacity += 1) {
        val out = string_buffer()
        out.reserve(capacity)
        val same = out
        if (!out.print("") || !out.print("⚙", 0 as char8)) return 1
        val head = out.to_string()
        val old = out.capacity
        if (same.println(9, 0xc2 as char8, "x")) return 2
        if (same.size != head.size() || same.to_string() != head) return 3
        if (!same.println(int.min_value, ":", uint64.max_value, ':', 0xc3 as char8, 0xa9 as char8)) return 4
        if (old >= expected.size() && out.capacity != old) return 5
        if (out.to_string() != expected || out.size != expected.size()) return 6
        val snapshot = same.view()
        out.clear()
        if (!same.print(string_view(snapshot), -1 as int8, 255 as byte, 65535 as uint16)) return 7
        if (snapshot != expected || out.take() != expected + "-125565535" || same.size != 0) return 8
    }

    val out = string_buffer()
    out.reserve(2048)
    if (!out.print(int64.min_value, ':', uint32.max_value)) return 9
    if (out.print("prefix", 0x80 as char8) || out.to_string() != "-9223372036854775808:4294967295") return 10
    if (!out.println("x".repeat(512), counted(), hex(42))) return 11
    if (visits != 1 || out.take() != "-9223372036854775808:4294967295" + "x".repeat(512) + "猫" + format(hex(42)) + "\n") return 12
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.text
import std.memory
import std.memory.buffer

var visits = 0
var active: byte_buffer? = null
struct nested_writer : formattable {
    view fun format_to<Output: output_buffer>(out: Output) {
        visits += 1
        discard active!!.print("inner")
        out.print("custom")
    }
}

fun matches(buf: byte_buffer, expected: string): bool {
    val data = buf.bytes
    if (buf.size != expected.size() || buf.size > data.length) return false
    for (var i: usize = 0; i < expected.size(); i += 1) {
        if (i >= data.length || data[i] != expected[i]) return false
    }
    return true
}

fun main(): int {
    val expected = "n=-2147483648:4294967295\0字😀\n"
    for (var cap: usize = 0; cap <= 96; cap += 1) {
        val output = memory_buffer(cap)
        if (!output.print("n=")) return 1
        val old_capacity = output.bytes.length
        if (!output.println(int.min_value, ':', uint32.max_value, string_view("\0字😀"))) return 2
        if (!matches(output, expected)) return 3
        if (expected.size() <= old_capacity && output.bytes.length != old_capacity) return 4
        output.clear()
        if (!output.print(-1 as int8, ':', -2 as int16, ':', 255 as byte, ':', 3 as uint8, ':', 65535 as uint16)) return 5
        if (!matches(output, "-1:-2:255:3:65535")) return 6
        output.clear()
        if (!println(output, int64.min_value, ":", uint64.max_value, ":", true)) return 7
        if (!matches(output, "-9223372036854775808:18446744073709551615:true\n")) return 8
    }
    val shared = memory_buffer(1)
    active = shared
    if (!shared.println("outer=", nested_writer(), 17)) return 9
    if (visits != 1 || !matches(shared, "innerouter=custom17\n")) return 10
    // Overlapping string views keep the original forward-copy semantics.
    val overlap = memory_buffer(48)
    for (var n: usize = 1; n <= 19; n += 1) {
        overlap.clear()
        if (!overlap.print("abcdefghijklmnopqrst")) return 11
        val data = overlap.bytes
        overlap.size = 1
        unsafe {
            val text = string_view(data.data as view char8*, n)
            if (!overlap.print(text)) return 12
        }
        if (!matches(overlap, "a".repeat(n + 1))) return 13
    }
    val numbers = memory_buffer(80)
    var x: uint64 = 567890
    for (var i = 0; i < 2048; i += 1) {
        x = x * 6364136223846793005 + 1
        val v: uint64 = i == 0 ? uint64.max_value : i == 1 ? 0x8000000000000000 : x >> (i % 64)
        val signed = v as int64
        numbers.clear()
        val text = format(v, ":", signed, "\n")
        val bytes = numbers.bytes
        if (text.size() >= bytes.length) return 14
        bytes[text.size()] = 77
        if (!numbers.println(v, ":", signed) || !matches(numbers, text)) return 15
        if (numbers.bytes.length != 80 || bytes[text.size()] != 77) return 16
    }
    return 0
}
""")
