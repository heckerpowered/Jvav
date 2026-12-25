"""Exercise framing, terminal decode failures and interruptions on partial input."""


def verify(run, reject):
    run(r"""
import std.serialization.frames
import std.serialization.binary
import std.io
import std.io.buffer
import std.concurrency.async
import std.time
struct point(val x: uint16, val y: uint16)
async fun main(): awaitable<int> {
    val input = memory_buffer(64)
    val data = length_prefixed(point(2,3))
    input.write(data.bytes)
    input.write(data.bytes)
    val reader = frame_reader<point>(input)
    if (reader.read().x != 2) return 1
    val second = await reader.read_async()
    if (second.value.y != 3) return 2
    try { discard reader.read(); return 3 } catch (frame_error.end_of_stream) {}
    val bad = memory_buffer(16)
    data.writable[0] = 3
    bad.write(data.bytes)
    val failed = frame_reader<point>(bad)
    try { discard await failed.read_async(); return 4 } catch (binary_error.truncated) {}
    try { discard failed.read(); return 5 } catch (frame_error.failed) {}
    return 0
}
""")
    run(r"""
import std.serialization.frames
import std.serialization
import std.serialization.binary
import std.io
import std.io.buffer
import std.concurrency.async
import std.memory
import std.time
async fun main(): awaitable<int> {
    val data = memory_buffer(64)
    for (n in 1..3) data.write(length_prefixed(n).bytes)
    val reader = frame_reader<int>(data)
    var sum = 0
    for (n in reader.messages()) sum += n
    if (sum != 6) return 1
    data.rewind()
    val second = frame_reader<int>(data)
    for await (n in second.messages()) sum += n
    if (sum != 12) return 2
    val partial = memory_buffer(2)
    val invalid: uint8[2] = {128, 0}
    partial.write(span<view uint8>(invalid).subspan(0, 1))
    val short = frame_reader<int>(partial)
    try { discard short.read(); return 3 } catch (frame_error.truncated_frame) {}
    try { discard short.read(); return 4 } catch (frame_error.failed) {}
    partial.clear()
    partial.write(span<view uint8>(invalid))
    val noncanonical = frame_reader<int>(partial)
    try { discard noncanonical.read(); return 5 } catch (frame_error.invalid_length) {}
    data.rewind()
    val small = frame_reader<int>(data, limits: decode_limits(max_bytes: 3))
    try { discard small.read(); return 6 } catch (binary_error.byte_limit) {}
    if (data.cursor != 1) return 7
    return 0
}
""")
    run(r"""
import std.serialization.frames
import std.io
import std.memory.buffer
import std.concurrency.async
import std.time
class slow_input(val bytes: byte_array) {
    mut var offset: usize = 0
    mut var closed = false
    fun close(): int { this.closed = true; return 0 }
    fun read_some_async(data: byte_array, offset: usize, count: usize): awaitable<async_io_result> =
        read_byte(this, data, offset)
}
async fun read_byte(source: slow_input, data: byte_array, offset: usize): awaitable<async_io_result> {
    if (source.offset == 0 || source.offset == 2) await sleep(40)
    if (source.offset == source.bytes.length) return async_io_result(0,0)
    data.writable[offset] = source.bytes.bytes[source.offset]
    source.offset += 1
    return async_io_result(1,0)
}
async fun main(): awaitable<int> {
    val src = slow_input(length_prefixed(42))
    val reader = frame_reader<int>(src)
    val cancel = cancellation_source()
    val task = reader.read_async(token: cancel.token)
    try { discard await reader.read_async(); return 1 } catch (frame_error.busy) {}
    cancel.cancel()
    try { discard await task; return 2 } catch (async_error.cancelled) {}
    if (src.offset != 1 || src.closed) return 3
    try { discard await reader.read_async(milliseconds(10)); return 4 } catch (async_error.timeout) {}
    if (src.offset != 3 || src.closed) return 5
    val result = await reader.read_async()
    if (result.value != 42 || src.offset != 5) return 6
    val dead = slow_input(length_prefixed(14))
    val short = frame_reader<int>(dead, frame_timeout: milliseconds(1))
    try { discard await short.read_async(); return 7 } catch (frame_error.deadline) {}
    if (!dead.closed) return 8
    try { discard await short.read_async(); return 9 } catch (frame_error.failed) {}
    return 0
}
""")
