"""Check byte identity, integer operations and permission-preserving storage conversions."""


def verify(run, reject):
    run("""
import std.memory
fun make<T>(length: usize): T[] = T[](length)
fun borrow(input: byte[]): span<view byte> = span<view byte>(input)
fun main(): int {
    val empty = byte[](0)
    if (empty.length != 0 || !span<byte>(empty).empty()) return 1
    var data = byte[](length: 3)
    val alias = data
    val view_of_data = borrow(data)
    val dst = span<byte>(data)
    if (data.length != 3 || data[0] != 0 || data[1] != 0 || data[2] != 0) return 2
    data[1] = 255
    alias[1] += 1
    if (dst[1] != 0) return 3
    dst[2] = 233
    data = byte[](1)
    if (alias[2] != 233 || view_of_data[2] != 233 || data[0] != 0) return 4
    val words = make<uint32>(2)
    words[1] = 123456
    if (words[0] != 0 || span<view uint32>(words)[1] != 123456) return 5
    val literal: byte[] = { 0, 255 }
    val changed = literal
    changed[0] = 42
    if (literal[0] != 42) return 6
    return 0
}
""")
    run("""
import std.memory
import std.memory.buffer
fun main(): int {
    constexpr val data: byte[] = { 0, 128, 255 }
    val view_of_data = span<view byte>(data)
    if (data[1] != 128 || view_of_data[2] != 255 || data.bytes[0] != 0) return 1
    return 0
}
""")
    run("""
import std.memory
import std.memory.buffer
class holder(val data: byte[]) {
    fun part(): span<view byte> = this.data.bytes.subspan(0, 1)
}
fun main(): int {
    var array = byte[](1)
    array[0] = 42
    val first = array.bytes
    val second = span<byte>(array)
    array = byte[](2)
    second[0] += 1
    if (first[0] != 43 || array[0] != 0) return 1
    val bytes = "abc".to_utf8()
    bytes.put(1, bytes.bytes.subspan(0, 2))
    if (try bytes.to_utf8() != "aab") return 2
    var owner = holder("A".to_utf8())
    val part = owner.part()
    owner = holder("B".to_utf8())
    if (part[0] != 65 || owner.part()[0] != 66) return 3
    return 0
}
""")
    run("""
import std.memory
import std.memory.buffer
fun exercise(length: usize, shortened: bool): int {
    var storage = byte[](length)
    if (storage.size() != length || storage.writable.length != length) return 1
    if (length == 0) return storage.bytes.empty() ? 0 : 2
    val original = storage
    val before = storage.bytes
    for (var i: usize = 0; i < length; i += 1) {
        storage.writable[i] = (i + 3) as byte
        if (original.bytes[i] != (i + 3) as byte) return 3
    }
    if (shortened) storage = byte[](length - 1)
    if (storage.bytes.length != (shortened ? length - 1 : length)) return 4
    if (shortened) {
        storage.clear()
        if (before[length - 1] != (length + 2) as byte) return 5
    } else {
        storage.put(1, before.subspan(0, length - 1))
        if (length > 1 && before[length - 1] != (length + 1) as byte) return 6
    }
    if (original.bytes.length != length) return 7
    return 0
}
fun main(): int {
    for (var i: usize = 0; i < 39; i += 1) {
        val first = exercise(i, false)
        if (first != 0) return first
        val second = exercise(i, true)
        if (second != 0) return second + 10
    }
    return exercise(8193, false)
}
""")
    reject("fun bad(): byte[] = byte[](-1)", "nonnegative")
    reject("fun bad(): string[] = string[](2)", "numeric or boolean")
    reject("fun bad() { constexpr val data: byte[] = {1, 2}; data[0] = 0 }", "read-only")
    reject("import std.memory.buffer\nfun bad() { constexpr val data: byte[] = {1, 2}; val dst = data.writable }", "writable receiver")
    reject("import std.memory\nfun bad(): span<view byte> { constexpr val data: byte[] = {1, 2}; return span<view byte>(data) }", "may outlive its local storage")
    reject("fun bad(data: view byte[]) { if (data.length > 0) data[0] = 1 }", "read-only")
    reject("fun bad(data: view byte[]) { val alias = data; if (alias.length > 0) alias[0] = 1 }", "read-only")
    reject("fun change(data: byte[]) { if (data.length > 0) data[0] = 1 }\nfun bad(data: view byte[]) { change(data) }", "view cannot escape")
    reject("import std.memory.buffer\nfun bad(data: view byte[]) { val dst = data.writable }", "writable receiver")
    reject("import std.memory.buffer\nfun bad(data: view byte[]) { data.clear() }", "writable receiver")
    reject("fun byte[].change() { this[0] = 1 }\nfun bad(data: view byte[]) { data.change() }", "writable receiver")
    reject("import std.cryptography\nfun export(data: secret_bytes): byte[] = data", "expected")
    reject("import std.cryptography\nfun key(data: byte[]): secret_bytes = data", "expected")
    reject("import std.cryptography\nstruct Record(val address: int*)\nfun digest(data: Record): byte[] = sha256.hash_data(data)", "Expected bytes, text or a plain data value")
    reject("import std.cryptography\nstruct Record(private val id: int)\nfun digest(data: Record): byte[] = sha256.hash_data(data)", "Hash records require public value fields")
    reject("import std.cryptography\nstruct Record(val name: string)\nfun digest(data: Record): byte[] = sha256.hash_data(data)", "Hash records must be trivially copyable")
    reject("import std.memory\nfun bad(data: view byte[]) { val s = span<byte>(data) }", "matching permissions")
    reject("import std.memory\nfun bad(data: byte[]) { val s = span<uint32>(data) }", "matching permissions")
    reject("import std.memory\nfun bad(): span<byte> { val a = byte[](1); return span<byte>(a) }", "may outlive its local storage")
    reject("import std.memory\nimport std.memory.buffer\nfun bad(): span<view byte> { val a = byte[](1); return a.bytes }", "may outlive its local storage")
    reject("""
import std.memory
import std.memory.buffer
class holder(val data: byte[]) {
    fun part(): span<view byte> = this.data.bytes.subspan(0, 1)
}
fun bad(): span<view byte> {
    val owner = holder(byte[](1))
    return owner.part()
}
""", "may outlive its local storage")
    reject("import std.memory\nimport std.cryptography\nfun bad(): span<view byte> { val key = secret_bytes.create(1); return as_byte_span(key) }", "may outlive its local storage")
    reject("import std.memory\nimport std.cryptography\nfun bad(): span<view byte> = as_byte_span(secret_bytes.create(1))", "may outlive its local storage")
    reject('import std.memory\nimport std.cryptography\nfun bad(s: string): span<view byte> { val text = s + "x"; return as_byte_span(text) }', "string view may outlive")
    run("""
import std.type_traits
fun pick(x: byte): int = 1
fun pick(x: uint8): int = 2
fun pick(x: char8): int = 3
fun echo<T>(value: T): T = value
fun main(): int {
    if (sizeof(byte) != 1 || alignof(byte) != 1 || sizeof(byte[3]) != 3) return 1
    if (byte.min_value != 0 || byte.max_value != 255) return 2
    if (typeof(byte).name != "byte" || typeof(byte).bit_width != 8) return 3
    if (!is_unsigned<byte>() || !is_integer<byte>() || is_character<byte>()) return 4
    if (is_same<byte, uint8>() || is_same<byte, char8>() || !is_same<uint8, ubitint(8)>()) return 5
    if (is_same<byte*, uint8*>() || is_same<byte[3], uint8[3]>() || is_same<byte[], uint8[]>() || is_same<byte?, uint8?>()) return 6
    val high: byte = 0x80
    val number: uint8 = high
    val octet: byte = number
    if (pick(echo(octet)) != 1 || pick(number) != 2 || pick("a"[0]) != 3) return 7
    if (pick(~high) != 1 || (high >> 7) != 1 || (high as int) != 128) return 8
    if (pick((0x1ff as byte) ^ high) != 1 || (0x1ff as byte) != byte.max_value) return 9
    val dynamic: byte[] = {0, 128, 255}
    if (dynamic.length != 3 || pick(dynamic[1]) != 1 || dynamic[2] != 255) return 10
    if ((256 as? byte) != null || (-1 as? byte) != null || (255 as? byte) == null) return 11
    val byte: byte = 7
    return byte - 7
}
""")
    run("""
fun main(): int {
    val high: byte = 128
    val number: uint8 = high
    val erased: object = high
    val other: object = number
    if (erased !is byte || erased is uint8 || erased is char8 || (erased as byte) != 128) return 1
    if (other !is uint8 || other is byte || (other as? byte) != null) return 2
    return 0
}
""")
    run("""
import std.memory
import std.type_traits
fun pick(a: span<byte>): int = 1
fun pick(a: span<uint8>): int = 2
fun legacy(data: span<uint8>) { if (data.length > 0) data[0] = 254 }
fun consume(data: span<view byte>): int = data.length == 0 ? 0 : data[0] as int
fun main(): int {
    var raw: byte[3] = { 0, 1, 2 }
    val bytes = span<byte>(raw)
    val words: span<uint8> = bytes
    if (pick(bytes) != 1 || pick(words) != 2 || is_same<span<byte>, span<uint8>>()) return 1
    legacy(bytes.subspan(1, 1))
    if (raw[1] != 254 || raw[0] != 0 || raw[2] != 2) return 2
    if (consume(words.subspan(1, 2)) != 254 || consume(bytes.subspan(3, 0)) != 0) return 3
    var old: uint8[2] = { 23, 42 }
    val adapted = span<byte>(old)
    adapted[1] = 11
    if (old[1] != 11 || consume(span<view uint8>(raw)) != 0) return 4
    unsafe {
        val pointer: byte* = &old[0]
        val alias: view uint8* = pointer
        if (*alias != 23) return 5
    }
    return 0
}
""")
    run("""
import std.memory
fun pick(a: byte*): byte = 1
fun pick(a: uint8*): uint8 = 2
fun legacy(x: span<byte>): span<view uint8> = x
fun choose(flag: bool, a: span<view byte>, b: span<uint8>): span<view byte> = flag ? a : b
struct packet(val bytes: span<view byte>)
fun main(): int {
    var raw: byte[2] = { 0, 128 }
    var old: uint8[2] = { 255, 42 }
    val x = span<byte>(raw)
    val y = span<uint8>(old)
    constexpr {
        assert(typeof(pick(null as byte*)) == typeof(byte))
        assert(typeof(pick(null as uint8*)) == typeof(uint8))
    }
    val held = packet(y)
    y[1] = 200
    if (held.bytes[1] != 200 || legacy(x)[1] != 128) return 1
    if (choose(true, x, y)[0] != 0 || choose(false, x, y)[0] != 255) return 2
    val pos: byte? = x[1]
    if (pos == null || pos!! != 128) return 3
    return 0
}
""")
    run("""
import std.io
import std.io.buffer
import std.memory
struct legacy_input {
    fun read_some(dst: span<uint8>): io_result {
        if (dst.length == 0) return io_result(0, 0)
        dst[0] = 255
        return io_result(1, 0)
    }
}
fun main(): int {
    var storage: byte[1] = {}
    if (read(legacy_input(), span<byte>(storage)) != 1 || storage[0] != 255) return 1
    val output = memory_buffer(8)
    if (!output.print(storage[0]) || output.size != 3) return 2
    var result: byte = 0
    if (!try_scan(output, result) || result != 255) return 3
    return 0
}
""")
    for value in ("-1", "256"):
        reject(f"fun bad(): byte = {value}", "cannot be represented by byte")
    for source, destination in (("byte", "uint8"), ("uint8", "byte")):
        reject(f"fun bad(p: view {source}*): {destination}* = p", "expected")
        reject(f"fun bad(p: volatile {source}*): {destination}* = p", "expected")
        reject(f"fun bad(p: {source}**): {destination}** = p", "expected")
        reject(f"import std.memory\nfun bad(p: span<view {source}>): span<{destination}> = p", "expected")
        reject(f"import std.memory\nfun bad(p: view {source}[2]): span<{destination}> = span<{destination}>(p)", "matching permissions")
    for element in ("char8", "int8", "uint16"):
        reject(f"import std.memory\nfun bad(p: span<{element}>): span<view byte> = p", "expected")
        reject(f"import std.memory\nfun bad(p: view {element}[2]): span<view byte> = span<view byte>(p)", "matching permissions")
    reject('import std.memory\nfun bad(text: string) { val writable: span<byte> = text.as_bytes() }', "expected")
    reject("import std.memory\nfun bad(p: span<view byte>) { p[0] = 1 }", "read-only")
    reject("import std.memory\nfun bad(p: span<view byte>): span<byte> = p", "expected")
    for access in ("view", "mut"):
        reject(f"import std.memory\nfun use(dst: {access} span<byte>) {{}}\nfun bad(src: span<uint8>) {{ var dst = src; use(dst) }}", "exactly the parameter type")
    reject("import std.memory\nfun use(ref dst: span<byte>) {}\nfun bad(src: span<uint8>) { use(ref src) }", "exactly the parameter type")
    reject("fun use(mut ref p: byte*) {}\nfun bad() { var p: uint8* = null; use(ref p) }", "exactly the parameter type")
    reject("fun use(mut ref n: byte) {}\nfun bad() { var n: uint8 = 0; use(ref n) }", "exactly the parameter type")
    reject("struct slice<T>(val data: T*, val length: usize)\nfun bad(x: slice<uint8>): slice<byte> = x", "expected slice<byte>")
    reject("""
import std.memory
fun bad(): span<view byte> {
    var raw: uint8[1] = {}
    val old = span<uint8>(raw)
    return old
}
""", "may outlive its local storage")
    reject("""
import std.memory
fun bad(input: string): usize {
    var owner = input
    val legacy: span<view uint8> = owner.as_bytes()
    val view_again: span<view byte> = legacy
    owner = "reassigned"
    return view_again.length
}
""", "may have been reassigned")

    run(r"""
import std.memory
import std.cryptography.primitives

fun main(): int {
    var scratch: byte[4200] = {}
    val data = span<byte>(scratch)
    for (var pos: usize = 1; pos <= 32; pos += 1) {
        for (var n: usize = 0; n <= 4096; n += (n < 256 ? (1 as usize) : (128 as usize))) {
            for (var i: usize = pos - 1; i <= pos + n; i += 1) data[i] = 165
            secure_zero(data.subspan(pos, n))
            if (data[pos - 1] != 165 || data[pos + n] != 165) return 1
            for (var i: usize = 0; i < n; i += 1) if (data[pos + i] != 0) return 2
        }
    }
    return 0
}
""")

    run(r"""
import std.memory
import std.text.utf8

fun main(): int {
    val valid: byte[12] = {0xe1, 0x80, 0x80, 0xec, 0xbf, 0xbf, 0xe0, 0xa0, 0x80, 0xed, 0x9f, 0xbf}
    val invalid: byte[12] = {0xe1, 0x80, 0x80, 0xec, 0x7f, 0xbf, 0xe0, 0xa0, 0x80, 0xed, 0x9f, 0xbf}
    for (var n: usize = 0; n <= 12; n += 1) {
        if (is_valid_utf8(span<view byte>(valid).subspan(0, n)) != (n % 3 == 0)) return 1
        if (n > 3 && is_valid_utf8(span<view byte>(invalid).subspan(0, n))) return 2
    }
    val pairs: byte[8] = {0xc2, 0x80, 0xdf, 0xbf, 0xc2, 0x80, 0xdf, 0xbf}
    val overlong: byte[8] = {0xc2, 0x80, 0xdf, 0xbf, 0xc1, 0xbf, 0xdf, 0xbf}
    val extremes: byte[8] = {0xf0, 0x90, 0x80, 0x80, 0xf4, 0x8f, 0xbf, 0xbf}
    val large: byte[8] = {0xf0, 0x90, 0x80, 0x80, 0xf4, 0x90, 0x80, 0x80}
    val small: byte[8] = {0xf0, 0x8f, 0xbf, 0xbf, 0xf4, 0x8f, 0xbf, 0xbf}
    if (!is_valid_utf8(span<view byte>(pairs)) || is_valid_utf8(span<view byte>(overlong))) return 3
    if (!is_valid_utf8(span<view byte>(extremes)) || is_valid_utf8(span<view byte>(large))) return 4
    if (is_valid_utf8(span<view byte>(small))) return 5
    return 0
}
""")

    run(r"""
import std.cryptography
import std.memory
import std.memory.buffer

fun copied_slice(raw: byte[]): secret_bytes {
    val copy = secret_bytes.copy_from(raw.bytes.subspan(1, 33))
    val alias = copy
    alias.writable[0] = 0xff
    return copy
}

fun main(): int {
    val raw = byte[](35)
    for (var i = 0; i < raw.length; i += 1) raw[i] = i as byte
    val copy = copied_slice(raw)
    if (raw[1] != 1 || copy.bytes[0] != 0xff || copy.size() != 33) return 1
    raw[33] = 0
    if (copy.bytes[32] != 33 || copy.bytes[1] != 2) return 2
    val blank = secret_bytes.create(65)
    for (var i: usize = 0; i < blank.size(); i += 1) if (blank.bytes[i] != 0) return 3
    if (secret_bytes.create(0).size() != 0 || secret_bytes.copy_from(raw.bytes.subspan(2, 0)).size() != 0) return 4
    if (secret_bytes.from_utf8("火山").to_hex() != "e781abe5b1b1") return 5
    if (secret_bytes.from_hex("e781AbE5b1b1").to_utf8() != "火山") return 6
    try { discard secret_bytes.from_hex("01zz"); return 7 } catch (crypto_error.invalid_hex) {}
    try { discard secret_bytes.from_hex("ff").to_utf8(); return 8 } catch (crypto_error.invalid_utf8) {}
    return 0
}
""")

    run(r"""
import std.memory

private fun compare_at(count: usize, left: usize, right: usize): int {
    var x: byte[1056] = {}
    var y: byte[1056] = {}
    unsafe {
        val a = &x[0] + left
        val b = &y[0] + right
        a[count] = 1
        b[count] = 2
        if (compare_bytes(a, b, count) != 0 || compare_bytes(b, a, count) != 0) return 1
        if (count == 0) return 0
        for (var i: usize = 0; i < count; i += 1) {
            a[i] = 127
            b[i] = 128
            if (i + 1 < count) a[i + 1] = 255
            if (compare_bytes(a, b, count) != -1 || compare_bytes(b, a, count) != 1) return 2
            a[i] = 0
            b[i] = 0
            if (i + 1 < count) a[i + 1] = 0
        }
        if (compare_bytes(a, a, count) != 0 || compare_bytes(a, b, count) != 0) return 3
        if (compare_bytes(a, a + 1, count) != -1 || compare_bytes(a + 1, a, count) != 1) return 4
    }
    return 0
}

fun main(): int {
    for (var n: usize = 0; n < 273; n += 1) {
        val status = compare_at(n, (n * 3) & 15, (n * 7 + 1) & 15)
        if (status != 0) return status
    }
    for (var n: usize = 511; n <= 513; n += 1) {
        if (compare_at(n, 0, 15) != 0) return 5
        if (compare_at(n, 15, 0) != 0) return 6
        if (compare_at(n + 511, 0, 0) != 0) return 7
    }
    return 0
}
""")

    run(r"""
import std.memory
import std.memory.buffer

private fun check_move(offset: usize, other: usize, rounds: usize): bool {
    val storage = byte[](65792)
    val data = storage.writable
    for (var pass: usize = 0; pass < rounds; pass += 1) {
        for (var i: usize = 0; i < data.length; i += 1) data[i] = (pass + i * 53 + i / 223) as byte
        unsafe { move_bytes(data.data + offset, data.data + other, 32768) }
        for (var i: usize = 0; i < data.length; i += 1) {
            val src = i >= offset && i - offset < 32768 ? other + (i - offset) : i
            if (data[i] != ((pass + src * 53 + src / 223) as byte)) return false
        }
    }
    return true
}

private fun check_adjacent(rounds: usize): bool {
    val storage = byte[](131104)
    val data = storage.writable
    for (var pass: usize = 0; pass < rounds; pass += 1) {
        for (var i: usize = 0; i < 65536; i += 1) data[i + 16] = (i * 13 + i / 137 + pass) as byte
        unsafe { copy_bytes(data.data + 65552, data.data + 16, 65536) }
        for (var i: usize = 0; i < 65536; i += 1) {
            val expected = (i * 13 + i / 137 + pass) as byte
            if (data[i + 16] != expected || data[i + 65552] != expected) return false
        }
        for (var i: usize = 0; i < 16; i += 1) {
            if (data[i] != 0 || data[i + 131088] != 0) return false
        }
    }
    return true
}

fun main(): int {
    if (!check_adjacent(5)) return 7
    val source = byte[](32768)
    val target = byte[](32768)
    for (var i: usize = 0; i < 41; i += 1) {
        source.writable[i * 799] = (i + 1) as byte
        unsafe { copy_bytes(target.writable.data, source.bytes.data, 32768) }
        if (target.bytes[i * 799] != (i + 1) as byte) return 6
    }
    for (var n: usize = 0; n <= 32; n += 1) {
        if (!check_move(n, 0, 5 + (n & 15))) return 1
        if (!check_move(0, n, 5 + (n & 15))) return 2
        if (!check_move(n, n, 5 + (n & 15))) return 3
        if (!check_move(n, 32832, 5 + (n & 15))) return 4
        if (!check_move(32832 + n, n, 5 + (n & 15))) return 5
    }
    return 0
}
""")

    run(r"""
import std.memory
import std.text.utf8

fun main(): int {
    var bytes: byte[641] = {}
    val data = span<byte>(bytes)
    val input = span<view byte>(bytes).subspan(1, 640)
    // Include ordinary leads on both sides of the restricted ranges.
    val leads: byte[9] = { 0xe0, 0xe1, 0xec, 0xed, 0xee, 0xef, 0xf0, 0xf1, 0xf4 }
    val offsets: usize[5] = { 3, 35, 259, 515, 637 }
    for (var i: usize = 0; i < offsets.length; i += 1) {
        val pos = offsets[i]
        for (var j: usize = 0; j < leads.length; j += 1) {
            val lead = leads[j]
            data[pos] = lead
            data[pos + 2] = 0x80
            data[pos + 3] = lead >= 0xf0 ? 0x80 as byte : 0 as byte
            val low = lead == 0xe0 ? 0xa0 : lead == 0xf0 ? 0x90 : 0x80
            val high = lead == 0xed ? 0x9f : lead == 0xf4 ? 0x8f : 0xbf
            for (var second = 0; second < 256; second += 1) {
                data[pos + 1] = second as byte
                if (is_valid_utf8(input) != (second >= low && second <= high)) return 1
            }
        }
        data[pos] = 0
        data[pos + 1] = 0
        data[pos + 2] = 0
        data[pos + 3] = 0
    }
    return 0
}
""")

    run(r"""
import std.memory
import std.memory.buffer
import std.collections

var shared: byte[] = { 21, 34 }
fun replace_and_read(s: span<view byte>): byte {
    shared = byte[](2)
    shared[0] = 99
    return s[0]
}
fun echo(s: span<view byte>): span<view byte> = s
fun first(s: span<view byte>): int {
    if (s.length != 2) return -1
    return s[0] as int
}
struct pair(val a: byte, val b: byte)
fun as_pair(s: span<view byte>): pair? {
    if (s.length != 2) return null
    return pair(s[0], s[1])
}
fun main(): int {
    val buffers = vector<byte[]>()
    for (var i = 0; i < 257; i += 1) {
        val b = byte[](2)
        b[0] = (i & 255) as byte
        b[1] = 99
        buffers.push_back(b)
    }
    for (var i: usize = 0; i < buffers.size(); i += 1) {
        val n = (i & 255) as int
        val parts = as_pair(buffers[i].bytes)!!
        if (parts.a as int != n || parts.b != 99) return 1
        if (first(buffers[i].bytes) != n || first(span<view byte>(buffers[i])) != n) return 2
    }
    if (replace_and_read(shared.bytes) != 21 || first(shared.bytes) != 99) return 3
    var local = byte[](2)
    local[0] = 12
    val borrowed = echo(local.bytes)
    local = byte[](2)
    local[0] = 45
    if (first(borrowed) != 12 || first(local.bytes) != 45) return 4
    return 0
}
""")
