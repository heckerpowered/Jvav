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
