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
    input.write(data)
    input.write(data)
    val reader = frame_reader<point>(input)
    if (reader.read().x != 2) return 1
    val second = await reader.read_async()
    if (second.value.y != 3) return 2
    try { discard reader.read(); return 3 } catch (frame_error.end_of_stream) {}
    val bad = memory_buffer(16)
    if (data.length == 0) return 6
    data[0] = 3
    bad.write(data)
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
    for (n in 1..3) data.write(length_prefixed(n))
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
class slow_input(val bytes: byte[]) {
    mut var offset: usize = 0
    mut var closed = false
    fun close(): int { this.closed = true; return 0 }
    fun read_some_async(data: byte[], offset: usize, count: usize): awaitable<async_io_result> =
        read_byte(this, data, offset)
}
async fun read_byte(source: slow_input, data: byte[], offset: usize): awaitable<async_io_result> {
    if (source.offset == 0 || source.offset == 2) await sleep(40)
    if (source.offset == source.bytes.size()) return async_io_result(0,0)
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

    run(r"""
import std.serialization
import std.serialization.frames
import std.serialization.binary
import std.io
import std.io.buffer
import std.concurrency.async
import std.memory
import std.time
struct point(val x: uint16, val y: uint16)
async fun main(): awaitable<int> {
    val input = memory_buffer(64)
    input.write(length_prefixed(point(1, 257), endian.big))
    input.write(length_prefixed(point(2, 258), endian.big))
    val reader = frame_reader<point>(input, endian.big)
    val stopped = cancellation_source()
    stopped.cancel()
    try { discard await reader.read_async(token: stopped.token); return 1 } catch (async_error.cancelled) {}
    if (input.cursor != 0) return 2
    val first = await reader.read_async()
    if (first.value.x != 1 || first.value.y != 257 || input.cursor != 5) return 3
    if (reader.read().y != 258 || input.cursor != 10 || first.value.y != 257) return 4
    input.rewind()
    val expired = frame_reader<point>(input, frame_timeout: milliseconds(0))
    try { discard await expired.read_async(); return 5 } catch (frame_error.deadline) {}
    if (input.cursor != 0) return 6
    try { discard expired.read(); return 7 } catch (frame_error.failed) {}
    val limited = frame_reader<point>(input, limits: decode_limits(max_elements: 1))
    try { discard limited.read(); return 8 } catch (binary_error.element_limit) {}
    if (input.cursor != 5) return 9
    try { discard await limited.read_async(); return 10 } catch (frame_error.failed) {}
    if (input.cursor != 5) return 11
    input.clear()
    val trailing: byte[4] = {3, 1, 2, 3}
    input.write(span<view byte>(trailing))
    val bad = frame_reader<uint16>(input)
    val pending = bad.read_async()
    try { discard await pending; return 12 } catch (binary_error.trailing_data) {}
    if (input.cursor != 4) return 13
    try { discard bad.read(); return 14 } catch (frame_error.failed) {}
    return 0
}
""")

    run(r"""
import std.serialization
import std.serialization.frames
import std.serialization.binary
import std.io
import std.io.buffer
import std.concurrency.async
import std.memory
struct reading(val code: uint16, val value: uint16)
async fun main(): awaitable<int> {
    val data = memory_buffer(64)
    data.write(length_prefixed(reading(0, 0), endian.big))
    data.write(length_prefixed(reading(1, 513), endian.big))
    val reader = frame_reader<reading>(data, endian.big)
    val cursor = reader.messages().async_iterator()
    val ready = cursor.has_next_async()
    if (!await ready || !cursor.has_next() || !await cursor.has_next_async()) return 1
    if (data.cursor != 5 || cursor.next().value != 0) return 2
    try { discard cursor.next(); return 3 } catch (frame_error.end_of_stream) {}
    if (!cursor.has_next() || !await cursor.has_next_async() || cursor.next().value != 513) return 4
    if (await cursor.has_next_async() || cursor.has_next()) return 5

    data.rewind()
    for await (first in frame_reader<reading>(data, endian.big).messages()) {
        if (first.code != 0) return 6
        break
    }
    if (data.cursor != 5) return 7
    data.clear()
    val invalid: uint8[2] = {128, 0}
    data.write(span<view uint8>(invalid))
    val bad = frame_reader<int>(data).messages().async_iterator()
    val pending = bad.has_next_async()
    try { discard await pending; return 8 } catch (frame_error.invalid_length) {}
    try { discard bad.has_next(); return 9 } catch (frame_error.failed) {}

    data.clear()
    data.write(length_prefixed("first"))
    data.write(length_prefixed("second"))
    val words = frame_reader<string>(data).messages().async_iterator()
    if (!await words.has_next_async() || !words.has_next()) return 10
    val first = words.next()
    if (!words.has_next() || !await words.has_next_async() || words.next() != "second") return 11
    if (first != "first" || await words.has_next_async()) return 12
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory
import std.serialization
import std.serialization.binary
import std.serialization.frames
import std.concurrency.async

val source = memory_buffer(32)
var invocations = 0
var position: usize = 0

private fun overwrite() {
    position = source.cursor
    invocations += 1
    val bytes = source.bytes
    for (var i: usize = 0; i < bytes.length; i += 1) bytes[i] = 255
}

struct header {
    val code: int
    header(code: int) {
        overwrite()
        this.code = code
    }
}

struct composite(val first: header, val last: int)
struct flat {
    val first: int
    val last: int
    flat(first: int, last: int) {
        overwrite()
        this.first = first
        this.last = last
    }
}

fun refill() {
    source.clear()
    val data: byte[9] = {8, 0, 0, 0, 3, 0, 0, 1, 2}
    source.write(span<view byte>(data))
}

async fun main(): awaitable<int> {
    refill()
    val nested = frame_reader<composite>(source, endian.big).read()
    if (nested.first.code != 3 || nested.last != 258 || position != 9 || invocations != 1) return 1
    refill()
    val pending = frame_reader<flat>(source, endian.big).read_async()
    val a = await pending
    val b = await pending
    if (a.value.first != 3 || b.value.last != 258 || position != 9 || invocations != 2) return 2
    refill()
    val shallow = frame_reader<flat>(source, limits: decode_limits(max_depth: 0))
    try { discard shallow.read(); return 3 } catch (binary_error.depth_limit) {}
    if (source.cursor != 9 || invocations != 2) return 4
    try { discard shallow.read(); return 5 } catch (frame_error.failed) {}
    refill()
    val limited = frame_reader<flat>(source, limits: decode_limits(max_elements: 1))
    try { discard await limited.read_async(); return 6 } catch (binary_error.element_limit) {}
    if (source.cursor != 9 || invocations != 2) return 7
    return 0
}
""")
