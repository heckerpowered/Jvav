"""Bounded binary cursors, sticky failures and integer loop limits."""


def verify(run, reject):
    run(r"""
import std.network.wire
import std.memory

fun main(): int {
    var data: byte[1536] = {}
    var writer = wire_writer(span<byte>(data), 0, true)
    for (var i = 0; i < 512; i += 1) writer.u24((0x123400 + i) as usize)
    if (!writer.ok || writer.pos != 1536) return 1
    if (data[0] != 0x12 || data[1] != 0x34 || data[2] != 0 || data[1535] != 0xff) return 2
    var exact = wire_reader(span<view byte>(data), 0, 1536, true)
    var sum: usize = 0
    for (var i = 0; i < 512; i += 1) sum += exact.u24()
    if (sum != 512 * 0x123400 + 511 * 256 || !exact.done()) return 3

    var short = wire_reader(span<view byte>(data), 0, 1535, true)
    for (var i = 0; i < 512; i += 1) discard short.u24()
    if (short.ok || short.pos != 1533 || short.u8() != 0 || short.pos != 1533) return 4
    var partial = wire_writer(span<byte>(data).subspan(0, 1535), 0, true)
    for (var i = 0; i < 512; i += 1) partial.u24(0)
    partial.u8(1)
    if (partial.ok || partial.pos != 1533 || data[1533] != 0x12) return 5
    var invalid = wire_reader(span<view byte>(data), 1, 1537, true)
    if (invalid.u8() != 0 || invalid.ok || invalid.pos != 1) return 6
    return 0
}
""")

    run(r"""
import std.network.wire
import std.memory
fun main(): int {
    var input: byte[19] = {}
    var output: byte[21] = {}
    for (var i: usize = 0; i < 19; i += 1) input[i] = (i + 1) as byte
    val src = span<view byte>(input)
    val dst = span<byte>(output)
    if (wire_copy(dst.subspan(1, 18), src) || output[1] != 0) return 1
    if (!wire_copy(dst.subspan(1, 19), src) || !wire_equal(src, span<view byte>(output).subspan(1, 19))) return 2
    if (output[0] != 0 || output[20] != 0) return 3
    output[19] = 0
    if (wire_equal(src, span<view byte>(output).subspan(1, 19))) return 4
    var w = wire_writer(dst, 2, true)
    w.bytes(src)
    if (w.pos != 21 || !w.ok || output[20] != 19) return 5
    w.bytes(src.subspan(0, 0))
    if (!w.ok) return 6
    w.u8(1)
    if (w.ok || w.pos != 21) return 7
    var bad = wire_writer(dst, 0, true)
    bad.put_uint(0x10000, 2)
    if (bad.ok || bad.pos != 0) return 8
    return 0
}
""")

    run(r"""
fun count(stop: int): int {
    var sum = 0
    var cursor: uint8 = 245
    for (var i = 0; i < 64; i += 1) {
        if (cursor < 250) sum += 1
        if (i < stop) cursor += 1
    }
    return sum
}
fun main(): int {
    if (count(0) != 64 || count(4) != 64) return 1
    if (count(5) != 5 || count(10) != 5) return 2
    if (count(11) != 58 || count(63) != 58) return 3
    return 0
}
""")

    run(r"""
import std.network.wire
import std.memory

fun octet(index: usize): usize = (index * 193 + 0xf1) & 255

fun main(): int {
    var raw: byte[37] = {}
    for (var i: usize = 0; i < 37; i += 1) raw[i] = octet(i) as byte
    val bytes = span<view byte>(raw)
    for (var start: usize = 0; start <= 37; start += 1) {
        for (var width: usize = 0; width <= 5; width += 1) {
            for (var size: usize = 0; size <= 5; size += 1) {
                val limit = start + size
                var reader = wire_reader(bytes, start, limit, true)
                val result = reader.read_uint(width)
                if (width == 0 || width > 4 || width > size || limit > 37) {
                    if (result != 0 || reader.ok || reader.pos != start) return 1
                    if (reader.u8() != 0 || reader.pos != start || reader.done()) return 2
                    continue
                }
                var expected: usize = 0
                for (var j: usize = 0; j < width; j += 1) expected = expected * 256 + octet(start + j)
                if (!reader.ok || result != expected || reader.pos != start + width) return 3
                if (reader.remaining() != size - width || reader.done() != (width == size)) return 4
            }
        }
    }
    var invalid = wire_reader(bytes, 3, 2, true)
    if (invalid.u16() != 0 || invalid.ok || invalid.pos != 3) return 5
    var last = wire_reader(bytes, 34, 37, true)
    if (last.u24() != octet(34) * 65536 + octet(35) * 256 + octet(36) || !last.done()) return 6
    return 0
}
""")

    run(r"""
import std.network
import std.memory

fun invalid_mac(text: string_view): bool {
    try { discard mac_address.parse(text) } catch (network_error.invalid_mac_address) { return true }
    return false
}

fun main(): int {
    val sample = mac_address.parse("02-09-aB-CD-ef-FA")
    if (sample.to_string() != "02:09:ab:cd:ef:fa" || sample.is_multicast() || !sample.is_locally_administered()) return 1
    if (!invalid_mac("02:09:aB-CD:ef:FA") || !invalid_mac("02.09.ab.cd.ef.fa")) return 2
    if (!invalid_mac("g2:09:ab:cd:ef:fa") || !invalid_mac("02:09:ab:cd:ef:f/")) return 3
    if (!invalid_mac("02:09:ab:cd:ef:f") || !invalid_mac("02:09:ab:cd:ef:fa0")) return 4
    val all = mac_address.broadcast()
    if (!all.is_broadcast() || !all.is_multicast() || !all.is_locally_administered()) return 5
    var data: byte[7] = {1, 2, 3, 4, 5, 6, 7}
    val src = span<view byte>(data)
    if (mac_address.from_bytes(src) != null || mac_address.from_bytes(src.subspan(0, 0)) != null) return 6
    if (mac_address.from_bytes(src.subspan(0, 5)) != null || sample.write_to(span<byte>(data).subspan(0, 5))) return 7
    if (data[0] != 1 || data[4] != 5 || data[5] != 6) return 8
    for (var i = 0; i < 256; i += 1) {
        val address = mac_address(i as byte, 255, 255, 255, 255, 255)
        if (address.is_multicast() != ((i & 1) != 0) || address.is_locally_administered() != ((i & 2) != 0)) return 9
        if (address.is_broadcast() != (i == 255)) return 10
        if (!(mac_address.parse(address.to_string()) == address)) return 11
        if (!address.write_to(span<byte>(data)) || data[6] != 7) return 12
        if (!(mac_address.from_bytes(src.subspan(0, 6))!! == address)) return 13
    }
    return 0
}
""")
