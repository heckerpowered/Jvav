"""Check stream contracts, record encodings and bounded decoding."""

import json
from pathlib import Path
import tempfile


def verify(run, reject):
    def run_with_short_writes(source):
        device = Path(__file__).resolve().parents[4] / "test/stdlib/src/devices.jvav"
        run(["import stdlib_tests.devices\n" + source, device.read_text(encoding="utf-8")])

    run(r"""
import std.io
import std.io.buffer
import std.memory

fun main(): int {
    val input = memory_buffer(513)
    for (var i: usize = 0; i < 513; i += 1) input.bytes[i] = (i % 251) as byte
    input.size = 513
    try { discard input.chunks(0); return 1 } catch (stream_error.invalid_size) {}
    val range = input.chunks(256)
    val it = range.iterator()
    if (input.cursor != 0 || !it.has_next() || !it.has_next() || input.cursor != 256) return 2
    val part = it.next()
    if (part.length != 256 || part[0] != 0 || part[255] != 4) return 3
    val mid = it.next()
    if (mid.length != 256 || mid[0] != 5 || mid[255] != 9) return 4
    val last = it.next()
    if (last.length != 1 || last[0] != 10 || it.has_next() || it.has_next()) return 5
    try { discard it.next(); return 6 } catch (stream_error.truncated) {}
    input.rewind()
    for (chunk in range) {
        if (chunk.length != 256 || chunk[255] != 4) return 7
        break
    }
    if (input.remaining() != 257) return 8
    var n: usize = 256
    for (chunk in input.chunks(7)) {
        for (var i: usize = 0; i < chunk.length; i += 1) {
            if (chunk[i] != (n % 251) as byte) return 9
            n += 1
        }
    }
    if (n != 513 || input.remaining() != 0) return 10
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory

class source {
    mut var reads = 0
    inline fun read_some(dst: span<byte>): io_result {
        this.reads += 1
        if (this.reads == 2) return io_result(0, -1)
        if (this.reads > 3) return io_result(0, 0)
        if (dst.length == 0) return io_result(0, -1)
        dst[0] = this.reads as byte
        return io_result(1, 0)
    }
}

fun main(): int {
    val input = memory_buffer(37)
    input.size = 37
    for (var i: usize = 0; i < input.size; i += 1) input.bytes[i] = i as byte
    var seen: usize = 0
    for (part in input.chunks(64)) {
        if (part.length != 37 || part[0] != 0 || part[36] != 36) return 1
        seen += part.length
    }
    if (seen != 37 || input.remaining() != 0) return 2
    for (part in input.chunks(128)) return 3
    val reader = source()
    val it = reader.chunks(64).iterator()
    val first = it.next()
    if (first.length != 1 || first[0] != 1) return 4
    try { discard it.has_next(); return 5 } catch (stream_error.read_failed) {}
    val last = it.next()
    if (last.length != 1 || last[0] != 3 || it.has_next() || reader.reads != 4) return 6
    return 0
}
""")

    run_with_short_writes(r"""
import std.io
import std.io.buffer
import std.memory
import std.memory.buffer
class sink {
    mut var calls = 0
    fun flush(): bool { this.calls += 1; return true }
}
fun main(): int {
    val input = memory_buffer(128)
    val raw: uint8[7] = {65,13,10,10,231,140,171}
    if (input.write_some(span<view uint8>(raw)).error != 0) return 1
    val out = sink()
    val tied = input.tie(out)
    var count = 0
    for (line in tied.lines()) {
        if (count == 0 && line != "A" || count == 1 && line != "" || count == 2 && line != "猫") return 2
        count += 1
    }
    if (count != 3 || out.calls != 8) return 3
    input.rewind()
    val dst = limited_output(memory_buffer(5))
    val tail = memory_buffer(2)
    for (part in input.chunks(7)) {
        var cursor = write_cursor(part)
        try { dst.write(cursor); return 4 } catch (stream_error.write_failed) {}
        if (cursor.position != 5 || cursor.remaining != 2) return 5
        tail.write(cursor)
        if (cursor.position != 7) return 6
    }
    input.rewind()
    val data = input.read_to_end()
    if (data.length != 7) return 7
    return 0
}
""")
    run(r"""
import std.io
import std.io.buffer
import std.memory
class sink {
    mut var calls = 0
    mut var success = true
    fun flush(): bool { this.calls += 1; return this.success }
}
fun main(): int {
    val data = memory_buffer(16)
    if (!data.print("1234")) return 1
    val dest = memory_buffer(16)
    if (dest.transmit_at_most(data, 2).bytes != 2 || data.cursor != 2) return 2
    if (dest.transmit(data).bytes != 2 || data.cursor != 4) return 3
    if (dest.transmit_exactly(data, 1).error != -2) return 4
    data.rewind()
    val buf = buffered(data)
    val out = sink()
    val reader = buf.tie(out)
    var raw: uint8[1] = {}
    val dst = span<uint8>(raw)
    if (reader.read(dst) != 1 || out.calls != 1) return 5
    out.success = false
    if (reader.read(dst) != 1 || out.calls != 1) return 6
    if (buf.read(dst) != 1 || reader.read(dst) != 1) return 7
    if (reader.read_some(dst).error == 0 || out.calls != 2) return 8
    return 0
}
""")
    run(r"""
import std.io
import std.io.buffer
import std.memory
fun main(): int {
    val dest = memory_buffer(128)
    val raw: uint8[3] = {1,2,3}
    dest.write(span<view uint8>(raw))
    val src = span<view uint8>(raw)
    dest.write(src)
    return dest.size as int - 6
}
""")
    run(r"""
import std.io.buffer
import std.serialization.binary
import std.serialization
import std.memory
struct header(val version: uint8, val kind: uint16, val length: uint32)
struct packet(val h: header, val id: int, val text: string)
fun main(): int {
    val h = header(1, 2, 1024)
    constexpr val size = binary.size_of<header>()
    constexpr { assert(size == 7) }
    val a = binary.encode(h, endian: endian.big)
    if (a.length != 7 || a[2] != 2 || a[5] != 4) return 2
    val buffer = byte[](7)
    if (binary.encode_into(buffer, h, endian: endian.big) != 7 || buffer[2] != 2 || buffer[5] != 4) return 11
    val p = packet(h, -128, "猫")
    val b = binary.encode(p)
    if (b.length != 15 || b[1] != 2 || b[11] != 3) return 3
    val q = binary.decode<packet>(b)
    if (q.id != -128 || q.h.length != 1024 || q.text != "猫") return 4
    try { discard binary.decode<packet>(span<view byte>(b).subspan(0, 14)); return 5 } catch (binary_error.truncated) {}
    try { discard binary.decode<packet>(b, limits: decode_limits(max_bytes: 9)); return 6 } catch (binary_error.byte_limit) {}
    val c = binary.encode(varint(-1))
    if (c.length != 1 || c[0] != 1) return 7
    if (binary.decode_varint<int>(c) != -1) return 8
    val output = memory_buffer(128)
    binary.write(output, p)
    binary.write(output, h)
    val back = binary.read<packet>(output)
    if (back.text != "猫" || output.cursor != 15) return 9
    if (binary.read<header>(output).length != 1024) return 10
    return 0
}
""")
    run(r"""
import std.serialization.binary
import std.serialization
import std.serialization.json
import std.memory
fun main(): int {
    val bad: uint8[2] = {0x80,0}
    try { discard binary.decode_varint<uint64>(span<view uint8>(bad)); return 1 } catch (binary_error.invalid_value) {}
    val data = binary.encode(varint(int64.min_value))
    if (binary.decode_varint<int64>(data) != int64.min_value) return 2
    val high = binary.encode(varint(uint64.max_value))
    if (binary.decode_varint<uint64>(high) != uint64.max_value) return 3
    try { discard binary.decode_varint<int>(high); return 4 } catch (binary_error.invalid_value) {}
    try { discard json.parse("[[],[]]", limits: decode_limits(max_elements: 1)); return 5 } catch (json_error.element_limit) {}
    try { discard json.parse("[[]]", limits: decode_limits(max_depth: 1)); return 6 } catch (json_error.depth_limit) {}
    try { discard json.parse("123", limits: decode_limits(max_bytes: 2)); return 7 } catch (json_error.byte_limit) {}
    if (json.decode<int>("42", limits: decode_limits(max_bytes: 2)) != 42) return 8
    return 0
}
""")
    run("""
import std.network
import std.network.tcp
fun main(): int {
    val local = ipv4(127, 0, 0, 1)
    if (local.to_string() != "127.0.0.1") return 1
    val remote = ipv6(0x2001, 0xdb8, 0, 0, 0, 0, 0, 1)
    val address = remote.packed
    if (!remote.is_ipv6() || address.length != 16 || address[2] != 13 || address[3] != 184) return 2
    val loopback = ip_address.parse("::1").packed
    if (loopback.length != 16 || loopback[15] != 1) return 3
    if (ip_endpoint(remote, 8080).port != 8080) return 4
    try { discard ipv4(1, 256, 3, 4); return 5 } catch (network_error.invalid_host) {}
    try { discard ip_endpoint(local, 65536); return 6 } catch (network_error.invalid_port) {}
    try { discard ip_address.parse("example.com"); return 7 } catch (network_error.invalid_host) {}
    if (host_name("example.com").name != "example.com") return 8
    if (remote.to_string() != "2001:0db8:0000:0000:0000:0000:0000:0001") return 9
    if (ipv4(0, 9, 100, 255).to_string() != "0.9.100.255") return 10
    if (ipv6(65535, 0, 1, 0xabcd, 10, 15, 16, 255).to_string() != "ffff:0000:0001:abcd:000a:000f:0010:00ff") return 11
    try { discard ipv4(0, 0, -1, 255); return 12 } catch (network_error.invalid_host) {}
    try { discard ipv6(0, 0, 0, 65536, 0, 0, 0, 0); return 13 } catch (network_error.invalid_host) {}
    try { discard ipv6(0, 0, 0, 0, 0, 0, 0, -1); return 14 } catch (network_error.invalid_host) {}
    return 0
}
""")
    run("""
import std.network
fun main(): int {
    val api = https("api.example.com") / "api"
    val user = api / "users" / 114
    if (api.target != "/api" || user.target != "/api/users/114") return 1
    if ((api / "a/b").target != "/api/a%2Fb") return 2
    val local = http(ipv4(127, 0, 0, 1), port: 8080) / "health"
    if (local.to_string() != "http://127.0.0.1:8080/health") return 3
    val search = https("api.example.com", port: 8443) {
        path("api", "users")
        query("name", "Alice Smith")
        query("page", 1)
        query("name", "猫")
    }
    if (search.target != "/api/users?name=Alice%20Smith&page=1&name=%E7%8C%AB") return 4
    if (search.authority != "api.example.com:8443") return 5
    try { discard http("a/b"); return 6 } catch (network_error.invalid_host) {}
    return 0
}
""")
    run_with_short_writes("""
import std.io
import std.io.buffer
import std.memory
import std.memory.buffer
import std.concurrency.async
async fun main(): awaitable<int> {
    val input = memory_buffer(64)
    val output = memory_buffer(64)
    if (!input.print("hello")) return 1
    if (await output.transmit_at_most_async(input, 3) != 3 || input.cursor != 3) return 2
    if (await output.transmit_async(input) != 2) return 3
    val data = byte[](5)
    await output.read_exactly_async(data)
    if (data.as_string() != "hello") return 4
    output.rewind()
    var count = 0
    for await (part in output.chunks(2)) {
        if (part.length > 2 || part.length == 0) return 5
        count += 1
    }
    if (count != 3) return 6
    val dst = limited_output(memory_buffer(2))
    var cursor = write_cursor(data.bytes)
    try { await dst.write_async(cursor); return 7 } catch (stream_error.write_failed) {}
    if (cursor.position != 2 || cursor.remaining != 3) return 8
    val tail = memory_buffer(3)
    await tail.write_async(cursor)
    if (cursor.remaining != 0 || tail.size != 3) return 9
    input.rewind()
    for await (line in input.lines()) if (line != "hello") return 10
    return 0
}
""")
    run(r"""
import std.serialization
import std.serialization.json
import std.serialization.binary
struct person(val id: int, [json_field(name: "username", omit_empty: true)] [binary_field(max_length: 3)] val name: string = "")
fun main(): int {
    val value = person(2, "Amy")
    val json_text = json.encode(value)
    if (json_text != "{\"id\":2,\"username\":\"Amy\"}") return 1
    if (json.decode<person>(json_text).name != "Amy") return 2
    val empty = json.encode(person(1))
    if (empty != "{\"id\":1}" || !json.decode<person>(empty).name.empty()) return 3
    val bytes = binary.encode(value)
    if (bytes.length != 8 || binary.decode<person>(bytes).name != "Amy") return 4
    return 0
}
""")
    run(r"""
import std.serialization.binary
[binary_field(endian: endian.big)]
struct header(val kind: uint16, [binary_field(endian: endian.little)] val length: uint32)
struct message(val h: header, [binary_field(max_length: 3)] val text: string)
fun main(): int {
    val h = header(2,1024)
    val data = binary.encode(message(h,"猫"))
    if (data.length != 10 || data[1] != 2 || data[3] != 4) return 1
    val decoded = binary.decode<message>(data)
    if (decoded.h.kind != 2 || decoded.h.length != 1024 || decoded.text != "猫") return 2
    try { discard binary.encode(message(h, "abcd")); return 3 } catch (binary_error.byte_limit) {}
    data[6] = 4
    try { discard binary.decode<message>(data); return 4 } catch (binary_error.byte_limit) {}
    return 0
}
""")
    run(r"""
import std.collections
import std.serialization
import std.serialization.binary
struct packet(val points: vector<uint16>, val n: double)
fun main(): int {
    val data = vector<uint16>()
    data.push_back(258)
    data.push_back(3)
    val value = packet(data, 1.5)
    val bytes = binary.encode(value, endian: endian.big)
    if (binary.size_of(value) != 13 || bytes.length != 13 || bytes[0] != 2 || bytes[1] != 1 || bytes[5] != 63) return 1
    val decoded = binary.decode<packet>(bytes, endian: endian.big)
    if (decoded.n != 1.5 || decoded.points[0] != 258 || decoded.points[1] != 3) return 2
    try { discard binary.decode<packet>(bytes, limits: decode_limits(max_elements: 2)); return 3 } catch (binary_error.element_limit) {}
    return 0
}
""")
    run(r"""
import std.memory
import std.serialization.binary
fun main(): int {
    var data: uint16[2] = {258, 3}
    val bytes = binary.encode(data, endian: endian.big)
    if (binary.size_of<uint16[2]>() != 4 || bytes.length != 4 || bytes[0] != 1) return 1
    var result: uint16[2] = {}
    binary.decode_into(bytes, span<uint16>(result), endian: endian.big)
    if (result[0] != 258 || result[1] != 3) return 2
    return 0
}
""")
    run(r"""
import std.io
import std.io.buffer
import std.format.integer
fun main(): int {
    val input = memory_buffer(128)
    if (!input.print("2a 16 -80 101 377 7ffF 100 23 2")) return 1
    var a = 0
    var b = 0
    var c: int8 = 0
    var d: uint16 = 0
    var e: uint8 = 0
    if (!try_scan(input, hex(ref a), b, hex(ref c), bin(ref d), oct(ref e))) return 2
    if (a != 42 || b != 16 || c != -128 || d != 5 || e != 255) return 3
    if (scan_checked(input, hex(ref a), hex(ref e), b) != -4) return 4
    if (a != 32767 || e != 255 || b != 16) return 5
    if (scan_checked(input, dec(ref b), bin(ref d)) != -3 || b != 23 || d != 5) return 6
    return 0
}
""")
    scan = """
import std.io
import std.io.buffer
import std.format.integer
fun main(): int {
    val input = memory_buffer(8)
    var address = 0
"""
    reject(scan + "discard try_scan(input, hex(address)); return 0 }")
    reject(scan + "val fixed = 0; discard try_scan(input, hex(ref fixed)); return 0 }")
    reject(scan + "discard try_scan(input, hex(ref address), address); return 0 }", "disjoint")
    reject(scan + "discard try_scan(input, bin(ref address), hex(ref address)); return 0 }", "disjoint")
    run(r"""
import std.io
import std.format.integer
fun main(): int {
    val number = 42
    if (format(hex(number), " ", dec(number)) != "2a 42") return 1
    if (format(uint64.max_value) != "18446744073709551615") return 2
    return 0
}
""")

    run(r"""
import std.serialization
import std.serialization.binary
import std.io
import std.io.buffer
import std.memory
struct header(val code: uint16, val size: uint32)
class short_writer(val target: byte_buffer, val limit: usize) {
    fun write_some(data: span<view byte>): io_result {
        val n = data.length > this.limit ? this.limit : data.length
        return this.target.write_some(data.subspan(0, n))
    }
}
fun main(): int {
    val out = memory_buffer(1024)
    val sink = short_writer(out, 2)
    binary.write(sink, header(0x1122, 0x33445566), endian.big)
    if (out.size != 6 || out.bytes[0] != 0x11 || out.bytes[5] != 0x66) return 1
    val result = binary.read<header>(out, endian.big)
    if (result.code != 0x1122 || result.size != 0x33445566 || out.cursor != 6) return 2
    try { binary.write(short_writer(out, 0), 1); return 3 } catch (binary_error.write_failed) {}
    if (out.size != 6) return 4
    val state = decode_state()
    val reader = binary_reader<byte_buffer>(out, decode_limits(), state)
    val alias = reader
    out.rewind()
    if (reader.take<uint16>(endian.big) != 0x1122 || state.offset != 2) return 5
    if (alias.take<uint32>(endian.big) != 0x33445566 || state.offset != 6) return 6
    val partial: byte[3] = { 17, 34, 51 }
    val src = span<view byte>(partial)
    val limited = decode_state()
    try { discard binary_reader<span<view byte>>(src, decode_limits(max_bytes: 2), limited).take<uint32>(endian.big); return 7 } catch (binary_error.byte_limit) {}
    if (limited.offset != 2) return 8
    val truncated = decode_state()
    try { discard binary_reader<span<view byte>>(src, decode_limits(), truncated).take<uint32>(endian.big); return 9 } catch (binary_error.truncated) {}
    if (truncated.offset != 3) return 10
    return 0
}
""")

    run(r"""
import std.serialization.binary
import std.io
import std.io.buffer
import std.memory
fun main(): int {
    val out = memory_buffer(1024)
    var text = ""
    for (i in 0..<254) text = text + "z"
    binary.write(out, text)
    binary.write(out, text + "x")
    if (out.size != 513) return 1
    if (binary.read<string>(out) != text || binary.read<string>(out) != text + "x") return 2
    var bytes: byte[4] = {}
    var writer = binary_writer(span<byte>(bytes), false, 0)
    try { writer.put("hello", endian.little); return 3 } catch (binary_error.truncated) {}
    if (writer.offset != 4 || bytes[0] != 5 || bytes[3] != 'l') return 4
    return 0
}
""")

    run(r"""
import std.memory
import std.serialization.binary
fun main(): int {
    val raw: byte[10] = { 0, 255, 254, 253, 252, 1, 2, 3, 4, 0 }
    val data = span<view byte>(raw)
    var values: int32[2] = { 0, 1 }
    val dst = span<int32>(values)
    try { binary.decode_into(data.subspan(1, 7), dst, endian.big); return 1 } catch (binary_error.truncated) {}
    if (values[0] != -66052 || values[1] != 1) return 2
    try { binary.decode_into(data.subspan(1, 9), dst, endian.big); return 3 } catch (binary_error.trailing_data) {}
    if (values[1] != 0x01020304) return 4
    binary.decode_into(data.subspan(1, 8), dst)
    if (values[1] != 0x04030201) return 5
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory
import std.memory.buffer
import std.concurrency.async
async fun main(): awaitable<int> {
    val input = memory_buffer(512)
    if (!input.print("first\r\n\n猫\nfinal\r")) return 1
    val synced = input.lines().iterator()
    if (!synced.has_next() || !synced.has_next() || input.cursor != 7) return 2
    input.bytes[0] = 'X'
    if (synced.next() != "first") return 3
    val cursor = input.lines().async_iterator()
    if (!(await cursor.has_next_async()) || !(await cursor.has_next_async()) || input.cursor != 8) return 4
    if (cursor.next() != "") return 5
    if (!(await cursor.has_next_async()) || input.cursor != 12) return 6
    input.bytes[8] = 0xff
    if (cursor.next() != "猫") return 7
    if (!(await cursor.has_next_async()) || cursor.next() != "final\r") return 8
    if (await cursor.has_next_async()) return 9
    input.clear()
    val malformed: byte[5] = { 0xc3, 0x28, 10, 65, 10 }
    input.write(span<view byte>(malformed))
    val bad = input.lines().async_iterator()
    if (!(await bad.has_next_async()) || input.cursor != 3) return 10
    try { discard bad.next(); return 11 } catch (stream_error.invalid_encoding) {}
    try { discard bad.next(); return 12 } catch (stream_error.truncated) {}
    if (!(await bad.has_next_async()) || bad.next() != "A" || (await bad.has_next_async())) return 13
    input.cursor = input.size + 1
    try { discard await input.lines().async_iterator().has_next_async(); return 14 } catch (stream_error.read_failed) {}
    try { discard input.read_to_end(); return 15 } catch (stream_error.read_failed) {}
    return 0
}
""")
    run_with_short_writes(r"""
import std.io
import std.io.buffer
import std.memory
import std.memory.buffer
import std.concurrency.async
async fun main(): awaitable<int> {
    val input = memory_buffer(512)
    for (var width: usize = 0; width < 260; width += 1) {
        input.clear()
        for (var i: usize = 0; i < width; i += 1) input.bytes[i] = 'A'
        input.size = width
        input.write("\r\ntail")
        val lines = input.lines().iterator()
        if (!lines.has_next() || lines.next().size() != width || input.cursor != width + 2) return 1
        val tail = await input.read_to_end_async()
        if (tail.as_string() != "tail" || input.remaining() != 0) return 2
        input.rewind()
        for await (line in input.lines()) {
            if (line.size() != width) return 3
            break
        }
        if (input.cursor != width + 2) return 4
    }
    val src = memory_buffer(16)
    src.write("12345")
    val data = src.read_to_end()
    src.clear()
    src.write("abc")
    try { discard await src.read_at_least_async(data, 6); return 5 } catch (stream_error.invalid_size) {}
    if (src.cursor != 0) return 6
    try { await src.read_exactly_async(data); return 7 } catch (stream_error.truncated) {}
    if (src.cursor != 3 || data.as_string() != "abc45") return 8
    src.rewind()
    val dest = memory_buffer(1)
    try { discard await limited_output(dest).transmit_exactly_async(src, 3); return 9 } catch (stream_error.write_failed) {}
    if (dest.size != 1 || src.cursor != 3) return 10
    try { discard await dest.transmit_exactly_async(src, 1); return 11 } catch (stream_error.truncated) {}
    return 0
}
""")

    run_with_short_writes(r"""
import std.io
import std.io.buffer
import std.memory
import std.memory.buffer
import std.concurrency.async
async fun main(): awaitable<int> {
    val src = memory_buffer(32770)
    val dst = memory_buffer(16385)
    for (var i: usize = 0; i < src.bytes.length; i += 1) src.bytes[i] = i as byte
    src.size = 32770
    val short = limited_output(dst).transmit_exactly(src, 32770)
    if (short.bytes != 16385 || short.error != -5 || short.offset != 1 || short.pending != 16383) return 1
    if (src.cursor != 32768 || dst.size != 16385 || dst.bytes[16384] != 0) return 2
    dst.clear()
    if (await dst.transmit_at_most_async(src, 32) != 2 || src.remaining() != 0 || dst.bytes[1] != 1) return 3
    src.cursor = 32768
    try { discard await dst.transmit_exactly_async(src, 3); return 4 } catch (stream_error.truncated) {}
    if (dst.size != 4 || src.cursor != src.size) return 5
    val part = memory_buffer(8)
    part.write("ab")
    val more = part.transmit_exactly(part, 4)
    if (more.error != 0 || more.bytes != 4 || part.cursor != 4 || part.size != 6) return 6
    // Give the two windows the same lifetime and overlap by one byte.
    unsafe {
        var data: byte* = null
        val owner = jvav_io_storage(32770, &data)
        val source = byte_buffer(owner, span<byte>(data, 32770), 0, 32770)
        val aliased = byte_buffer(owner, span<byte>(data + 1, 32769), 0, 0)
        for (var i: usize = 0; i < source.bytes.length; i += 1) source.bytes[i] = i as byte
        if (await aliased.transmit_exactly_async(source, 16385) != 16385) return 7
        if (aliased.bytes[16384] != 255 || source.cursor != 16385) return 8
    }
    return 0
}
""")

    run_with_short_writes(r"""
import std.io.buffer
import std.memory
import std.memory.buffer
import std.serialization
import std.serialization.binary
[binary_field(endian: endian.big)]
struct measurement(val kind: uint8, [binary_field(endian: endian.little)] val tag: uint16, val delta: int32, val ratio: float, val stamp: double)
struct header(val version: uint8, val kind: uint16, val length: uint32)
struct check(val valid: bool, val length: uint32)
fun main(): int {
    val input = memory_buffer(27)
    binary.write(input, 255 as uint8)
    val item = measurement(17, 0x3344, -2, 1.5f, -2.5)
    binary.write(input, item)
    val h = header(3, 0x1122, 0x33445566)
    binary.write(input, h, endian.big)
    if (input.size != 27 || input.bytes[2] != 0x44 || input.bytes[3] != 0x33 || input.bytes[7] != 0xfe || input.bytes[8] != 0x3f) return 1
    if (binary.read<uint8>(input) != 255) return 2
    val decoded = binary.read<measurement>(input)
    if (input.cursor != 20 || decoded.kind != 17 || decoded.tag != 0x3344 || decoded.delta != -2 || decoded.ratio != 1.5f || decoded.stamp != -2.5) return 3
    val next = binary.read<header>(input, endian.big)
    if (next.version != 3 || next.kind != h.kind || next.length != h.length || input.cursor != input.size) return 4
    val encoded = binary.encode(item)
    val from_bytes = binary.decode<measurement>(encoded.bytes)
    if (from_bytes.stamp != item.stamp || from_bytes.ratio != item.ratio || from_bytes.tag != item.tag || from_bytes.delta != item.delta) return 5

    val small = memory_buffer(5)
    try { binary.write(limited_output(small), h, endian.big); return 6 } catch (binary_error.write_failed) {}
    if (small.size != 5 || small.bytes[0] != 3 || small.bytes[3] != 0x33 || small.bytes[4] != 0x44) return 7
    try { discard binary.read<header>(small); return 8 } catch (binary_error.truncated) {}
    if (small.cursor != 5) return 9
    small.rewind()
    try { discard binary.read<header>(small, limits: decode_limits(max_bytes: 5)); return 10 } catch (binary_error.byte_limit) {}
    if (small.cursor != 5) return 11
    small.rewind()
    try { discard binary.read<header>(small, limits: decode_limits(max_elements: 2)); return 12 } catch (binary_error.element_limit) {}
    if (small.cursor != 3) return 13
    small.rewind()
    try { discard binary.read<header>(small, limits: decode_limits(max_depth: 0)); return 14 } catch (binary_error.depth_limit) {}
    if (small.cursor != 0) return 15
    try { discard binary.read<check>(small); return 16 } catch (binary_error.invalid_value) {}
    if (small.cursor != 1) return 17
    small.cursor = 6
    try { discard binary.read<header>(small); return 18 } catch (binary_error.read_failed) {}
    if (small.cursor != 6) return 19

    var dst: byte[3] = {}
    var writer = binary_writer(span<byte>(dst), false, 0)
    try { writer.put(0x12345678 as uint32, endian.big); return 20 } catch (binary_error.truncated) {}
    if (writer.offset != 3 || dst[0] != 0x12 || dst[2] != 0x56) return 21
    return 0
}
""")

    run(r"""
import std.io.buffer
import std.memory
import std.memory.buffer
import std.serialization
import std.serialization.binary
struct narrow(val flag: ubitint(13), val offset: bitint(17), val wide: uint64)
fun main(): int {
    val record = narrow(7619, -1234, 0x0123456789abcdef)
    val encoded = binary.encode(record, endian.big)
    val result = binary.decode<narrow>(encoded.bytes, endian.big)
    if (result.flag != record.flag || result.offset != record.offset || result.wide != record.wide) return 1
    val input = memory_buffer(64)
    binary.write(input, record, endian.big)
    if (binary.read<narrow>(input, endian.big).offset != -1234 || input.cursor != encoded.bytes.length) return 2

    val invalid: byte[3] = { 2, 0xc0, 0x80 }
    val state = decode_state()
    val reader = binary_reader<span<view byte>>(span<view byte>(invalid), decode_limits(), state)
    try { discard reader.take<string>(endian.little); return 3 } catch (binary_error.invalid_encoding) {}
    if (state.offset != 1) return 4
    input.clear()
    discard input.write_some(span<view byte>(invalid))
    val cursor = decode_state()
    val stream = binary_reader<byte_buffer>(input, decode_limits(), cursor)
    try { discard stream.take<string>(endian.little); return 5 } catch (binary_error.invalid_encoding) {}
    if (cursor.offset != 3 || input.cursor != 3) return 6

    var words: uint32[4] = { 0x11111111, 0x22222222, 0x33333333, 0 }
    unsafe {
        val bytes = span<view byte>(&words[0] as view void* as view byte*, 12)
        binary.decode_into(bytes, span<uint32>(words).subspan(1, 3))
    }
    if (words[1] != words[0] || words[2] != words[0] || words[3] != words[0]) return 7
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory
class source : input_stream {
    mut var calls = 0
    fun read_some(dst: span<byte>): io_result {
        this.calls += 1
        if (this.calls == 1 && dst.length >= 3) {
            dst[0] = 65
            dst[1] = 66
            dst[2] = 67
            return io_result(3, -7)
        }
        return io_result(0, 0)
    }
}
class sink {
    mut var calls = 0
    fun flush(): bool { this.calls += 1; return true }
}
fun main(): int {
    val input = source()
    val cache = buffered(input)
    val out = sink()
    val reader = cache.tie(out)
    var raw: byte[3] = {}
    val dst = span<byte>(raw)
    reader.read_exactly(dst.subspan(0, 1))
    if (raw[0] != 65 || out.calls != 1 || input.calls != 1) return 1
    val alias = reader
    alias.read_exactly(dst.subspan(1, 2))
    if (raw[1] != 66 || raw[2] != 67 || out.calls != 1 || input.calls != 1) return 2
    if (alias.read_some(dst.subspan(0, 0)).error != 0 || cache.pending_error != -7) return 3
    val error = reader.read_some(dst)
    if (error.bytes != 0 || error.error != -7 || out.calls != 1 || input.calls != 1) return 4
    try { alias.read_exactly(dst); return 5 } catch (stream_error.truncated) {}
    if (out.calls != 2 || input.calls != 2) return 6
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.memory
fun main(): int {
    val source = memory_buffer(260)
    val bytes = source.bytes
    for (var n: usize = 0; n <= 256; n += 1) {
        source.clear()
        for (var i: usize = 0; i < n; i += 1) bytes[i] = i as byte
        source.size = n
        source.read_exactly(bytes.subspan(1, n))
        if (source.cursor != n) return 1
        for (var i: usize = 0; i < n; i += 1) {
            if (bytes[i + 1] != i as byte) return 2
        }
        source.cursor = 1
        source.size = n + 1
        if (source.read_at_least(bytes.subspan(0, n + 1), n) != n || source.cursor != n + 1) return 3
        for (var i: usize = 0; i < n; i += 1) {
            if (bytes[i] != i as byte) return 4
        }
        source.rewind()
        try { source.read_exactly(bytes.subspan(0, n + 2)); return 5 } catch (stream_error.truncated) {}
        if (source.cursor != n + 1) return 6
    }
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.text

fun main(): int {
    val sizes: usize[16] = {0, 1, 63, 64, 65, 128, 129, 257, 1024, 64, 2, 65, 63, 64, 127, 0}
    val token = line_storage()
    val input = memory_buffer(4096)
    for (var i: usize = 0; i < sizes.length; i += 1) {
        val n = sizes[i]
        // Repeatedly switch between the inline prefix and a reused buffer.
        // A different byte on each line detects a stale prefix after CRLF.
        val text = (i % 2 == 0 ? "q" : "x").repeat(n)
        for (var k: usize = 0; k < text.size(); k += 1) token.append(text[k] as byte)
        token.append(13)
        token.append(10)
        if (!token.ready() || token.take() != text || token.ready()) return 1
        if (!input.println(text)) return 2
    }
    token.append(0xc2)
    token.append(10)
    try { discard token.take(); return 3 } catch (stream_error.invalid_encoding) {}
    token.append(13)
    token.end()
    if (token.take() != "\r") return 4
    val cursor = input.lines().iterator()
    for (var i: usize = 0; i < sizes.length; i += 1) {
        val expected = (i % 2 == 0 ? "q" : "x").repeat(sizes[i])
        if (!cursor.has_next() || cursor.next() != expected) return 5
    }
    if (cursor.has_next()) return 6
    return 0
}
""")

    run("""
import std.serialization.binary
import std.memory
import std.memory.buffer

fun main(): int {
    val zero: uint64 = 0
    if (binary.encoded_size(varint(zero)) != 1) return 1
    for (var i = 0; i < 64; i += 1) {
        val bit: uint64 = (1 as uint64) << i
        for (var delta = 0; delta <= 1; delta += 1) {
            val value = varint(bit - delta as uint64)
            val n = binary.encoded_size(value)
            if (n != binary.encode(value).size()) return 2
            if (delta == 0 && n != (1 + i / 7) as usize) return 3
        }
    }
    var writer = binary_writer(span<byte>(null, 0), true, usize.max_value - 1)
    try { writer.put(varint(128 as uint64), endian.little); return 4 } catch (binary_error.byte_limit) {}
    return writer.offset == usize.max_value ? 0 : 5
}
""")

    run(r"""
import std.network
import std.text

fun main(): int {
    val base = http_url(true, "example.test", 443, "example.test", "/?old=%2f")
    val first = append_segment(base, "..")
    if (first.to_string() != "https://example.test/%2E%2E?old=%2f") return 1
    val second = append_segment(first, "水 /")
    if (second.target != "/%2E%2E/%E6%B0%B4%20%2F?old=%2f") return 2
    if (base.target != "/?old=%2f") return 3
    val encoded = make_target {
        query("id", -123)
        path(".", "..", "", "~+")
        query("a b", "水&")
        path(45, "x#?")
        query(".", "..")
    }
    if (encoded != "/%2E/%2E%2E//~%2B/45/x%23%3F?id=-123&a%20b=%E6%B0%B4%26&.=..") return 4
    if (make_target { query("", "") } != "/?=") return 5
    if (make_target {} != "/") return 6
    val exact = "x".repeat(8191)
    val full = http_url(false, "a", 80, "a", "/")
    if (append_segment(full, exact).target.size() != 8192) return 7
    if (make_target { path(exact) }.size() != 8192) return 8
    try { discard append_segment(full, exact + "x"); return 9 } catch (network_error.invalid_url) {}
    try { discard make_target { path(exact, "") }; return 10 } catch (network_error.invalid_url) {}
    val a = "a".repeat(96)
    val b = "界".repeat(39)
    val mixed = make_target {
        query(a, 0 as uint64)
        path("...", int.min_value, a)
        query("a", b)
        path(b)
        query("", int.max_value)
    }
    val repeated = "%E7%95%8C".repeat(39)
    if (mixed != "/.../-2147483648/" + a + "/" + repeated + "?" + a + "=0&a=" + repeated + "&=2147483647") return 11
    val limit = make_target { query("", "a".repeat(8189)) }
    if (limit.size() != 8192) return 12
    try { discard make_target { query("", "a".repeat(8190)) }; return 13 } catch (network_error.invalid_url) {}
    for (var n: usize = 28; n < 68; n += 1) {
        val name = "k".repeat(n)
        val value = "x".repeat(n)
        val grown = make_target {
            path(value)
            query(name, "")
            path("a b", 123)
            query("a", "x/y")
        }
        if (grown != "/" + value + "/a%20b/123?" + name + "=&a=x%2Fy") return 14
    }
    return 0
}
""")

    run(r"""
import std.network
import std.text
import std.text.encoding
import std.memory
import std.memory.buffer

fun main(): int {
    val addr = ip_address.parse("192.0.2.255")
    if (addr.is_ipv6() || addr.to_string() != "192.0.2.255") return 1
    val short_tail = ip_address.parse("::1.2.3.4")
    if (!short_tail.is_ipv6() || short_tail.to_string() != "0000:0000:0000:0000:0000:0000:0102:0304") return 2
    val scoped = ip_address.parse("FE80::ffff:192.0.2.1%4294967295")
    if (scoped.scope_id != uint32.max_value || scoped.to_string() != "fe80:0000:0000:0000:0000:ffff:c000:0201%4294967295") return 3
    try { discard ip_address.parse("1.02.3.4"); return 4 } catch (network_error.invalid_host) {}
    try { discard ip_address.parse("::ffff:192.0.2.256"); return 5 } catch (network_error.invalid_host) {}
    try { discard ip_address.parse("1.2.3.4%42"); return 6 } catch (network_error.invalid_host) {}
    try { discard ip_address.parse("::1%4294967296"); return 7 } catch (network_error.invalid_host) {}
    try { discard ip_address.parse("::1%1%2"); return 8 } catch (network_error.invalid_host) {}
    val longest = ip_address.parse("ffff:ffff:ffff:ffff:ffff:ffff:255.255.255.255%12")
    if (longest.scope_id != 12 || longest.packed.size() != 16) return 9
    val target = http_url(false, "host", 80, "host", "/a?b")
    val get = http_request.create("GET", target)
    if (decode_utf8(get.encode(target)) != "GET /a?b HTTP/1.1\r\nHost: host\r\nConnection: close\r\n\r\n") return 10
    val post = http_request.create("POST", target)
    post.add_header("X-Name", "ok")
    val prefix = "POST /a?b HTTP/1.1\r\nHost: host\r\nConnection: close\r\nX-Name: ok\r\n"
    if (decode_utf8(post.encode(target)) != prefix + "Content-Length: 0\r\n\r\n") return 11
    post.set_body("水水水水", "text/plain")
    if (decode_utf8(post.encode(target)) != prefix + "Content-Type: text/plain\r\nContent-Length: 12\r\n\r\n") return 12
    try { post.add_header("tRaNsFeR-EnCoDiNg", "x"); return 13 } catch (network_error.invalid_header) {}
    try { post.add_header("X", "ok\r\n"); return 14 } catch (network_error.invalid_header) {}
    val head = request_head()
    if (!head.start("PATCH /a?x=1?2 HTTP/1.1".as_bytes())) return 15
    if (!head.version_known || head.method != "PATCH" || head.path != "/a" || head.query != "x=1?2") return 16
    val other = request_head()
    if (other.start("GET / HTTP/1.0".as_bytes()) || !other.version_known) return 17
    if (other.start("GET / unknown".as_bytes()) || other.version_known) return 18
    val bad = encode_utf8("GET /a HTTP/1.1")
    bad.writable[5] = 255
    try { discard other.start(bad.bytes); return 19 } catch (encoding_error.invalid_unicode) {}
    val bytes = encode_utf8("X: aaa\r\nY: abcdefghijklmnop\r\nx:\t水 \r\n")
    if (http_field(bytes, "x") != "aaa" || http_list_field(bytes, "X") != "aaa, 水") return 20
    bytes.writable[3] = 255
    if (http_field(bytes, "X") != "ÿaa") return 21
    for (var k: usize = 0; k < 22; k += 1) {
        val item = "a".repeat(k)
        val fields = encode_utf8("Y: " + item + "\r\nX: " + item + "\r\nZ: z\r\n")
        if (http_field(fields, "X") != item || http_field(fields, "z") != "z") return 22
    }
    // Exercise every alignment around the word boundaries, including
    // the last field of a block with no trailing line break.
    for (var k: usize = 0; k < 41; k += 1) {
        val item = "a".repeat(k)
        val fields = encode_utf8("Y: " + item + "\r\nX: " + item + "\t\r\nx: 水\r\nZ:" + item)
        if (http_field(fields, "X") != item || http_field(fields, "z") != item) return 23
        if (http_list_field(fields, "x") != item + ", 水") return 24
    }
    val truncated = encode_utf8("Y: 12345678\r\nBad Name: stop\r\nX: hidden\r\n")
    if (http_field(truncated, "X") != "") return 25
    for (name in {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS", "GETX", "M-TEST", "get"}) {
        for (var i: usize = 0; i < 25; i += 1) {
            val path = "/" + "a".repeat(i) + "%3f%2F"
            val line = name + " " + path + "?b?c=%20 HTTP/1.1"
            val parsed = request_head()
            if (!parsed.start(line.as_bytes()) || parsed.method != name || parsed.path != path || parsed.query != "b?c=%20") return 26
        }
    }
    for (var i: usize = 0; i < 24; i += 1) {
        val path = "/" + "z".repeat(i)
        for (invalid in {" ", "#", "\\", "%0x", "水", "\t"}) {
            val target = path + invalid + "0123456789abcdef"
            val line = "GET " + target + " HTTP/1.1"
            if (valid_request_target(target) || other.start(line.as_bytes())) return 27
        }
    }
    val limit = "/" + "x".repeat(8191)
    if (!valid_request_target(limit) || valid_request_target(limit + "x")) return 28
    val space = encode_utf8("GET /a b HTTP/1.1")
    space.writable[5] = 255
    if (other.start(space.bytes)) return 29
    val list = encode_utf8("X:\t\r\nY: other\r\nx: first\r\nX:\r\nx: last\r\n")
    if (http_field(list, "x") != "" || http_list_field(list, "X") != ", first, , last") return 30
    if (http_list_field(list, "y") != "other" || http_list_field(list, "z") != "") return 31
    if (http_list_field(encode_utf8("X:\r\nx:\t\r\n"), "x") != ", ") return 32
    return 0
}
""")

    run(r"""
import std.network
import std.network.grpc
import std.text
import std.text.encoding
import std.memory.buffer

fun message(encoded: string): string {
    val fields = "Content-Type: application/grpc+proto\r\ngrpc-status: 7\r\ngrpc-message: " + encoded + "\r\n"
    val response = http_response(200, encode_utf8(fields), byte[](0), "HTTP/2 200")
    return grpc_client.decode(response).message
}

fun main(): int {
    if (message("") != "" || message("a%") != "a%" || message("%2") != "%2") return 1
    if (message("a+b%20%25%2f%00") != "a+b %/\0" || message("%Gg%%41") != "%Gg%A") return 2
    if (message("%20%Ed%A0%80") != "%20%Ed%A0%80" || message("%C3") != "%C3") return 3
    for (var i: usize = 0; i <= 144; i += 1) {
        val prefix = "x".repeat(i)
        if (message(prefix) != prefix) return 4
        if (message(prefix + "%e6%B0%b4") != prefix + "水") return 5
        if (message("%41" + prefix + "%4") != "A" + prefix + "%4") return 6
    }
    return 0
}
""")

    run(r"""
import std.network
import std.text
import std.text.encoding

fun rejected(fields: string): bool {
    val request = http_request("GET", "", fields, "", byte[](0))
    try { discard request.encode_target("example.test", "/"); return false }
    catch (network_error.invalid_header) { return true }
}

fun bad_route(authority: string_view, target: string_view): bool {
    val request = http_request.create("GET", "")
    try { discard request.encode_target(authority, target); return false }
    catch (network_error.invalid_url) { return true }
}

fun main(): int {
    val request = http_request.create("POST", "https://example.test/")
    request.add_header("X-A", "")
    request.add_header("X-B", "a\tb: c")
    val accepted = request.headers
    if (accepted != "X-A: \r\nX-B: a\tb: c\r\n") return 1
    try { request.add_header("X-B", "a\nb"); return 2 } catch (network_error.invalid_header) {}
    if (request.headers != accepted) return 3
    val head = decode_utf8(request.encode_target("example.test", "/item?x=2"))
    if (head != "POST /item?x=2 HTTP/1.1\r\nHost: example.test\r\nConnection: close\r\n" + accepted + "Content-Length: 0\r\n\r\n") return 4
    if (!rejected(": value\r\n") || !rejected("A B: x\r\n") || !rejected("X: a\tbé\r\n")) return 5
    if (!rejected("X: a\0b\r\n") || !rejected("X: \r") || !rejected("hOST: x\r\n")) return 6
    val block = "a".repeat(8192)
    request.add_header("X", block)
    try { request.add_header("X", block + "a"); return 7 } catch (network_error.limit_exceeded) {}
    if (request.headers != accepted + "X: " + block + "\r\n") return 8
    for (var n: usize = 0; n <= 33; n += 1) {
        val text = "a".repeat(n)
        val path = "/" + text
        val valid = decode_utf8(request.encode_target("x" + text, path))
        if (!valid.starts_with("POST " + path + " HTTP/1.1\r\nHost: x" + text + "\r\n")) return 9
        if (!bad_route("x" + text + " y", path) || !bad_route("x", path + "#12345678")) return 10
        if (!bad_route("host", path + "\\12345678") || !bad_route("host", path + "é")) return 11
    }
    return 0
}
""")

    with tempfile.TemporaryDirectory() as folder:
        payload = Path(folder) / "sample file.bin"
        empty = Path(folder) / "empty.bin"
        payload.write_bytes(bytes(165))
        empty.touch()
        path_literal = json.dumps(payload.as_posix(), ensure_ascii=False)
        empty_literal = json.dumps(empty.as_posix(), ensure_ascii=False)
        run(r"""
import std.io
import std.io.file
import std.memory
import std.memory.buffer

fun main(): int {
    val origin = file.open(%s)
    val data = origin.bytes
    if (data.length != 165) return 7
    val first = reader(origin)
    val alias = first
    val other = reader(origin)
    for (var base: usize = 0; base <= 166; base += 1) {
        for (var dir: usize = 0; dir < 3; dir += 1) {
            val dest: usize = dir == 0 ? 0 : dir == 1 ? 1 : 45
            val length: usize = dir == 0 ? 0 : dir == 1 ? 64 : 120
            for (var i: usize = 0; i < data.length; i += 1) data[i] = (i + 1) as byte
            alias.position = base
            val part = first.read_some(data.subspan(dest, length))
            val n: usize = base > 165 ? 0 : length <= 165 - base ? length : 165 - base
            if (part.bytes != n || (part.error != 0) != (base > 165)) return 1
            if (alias.position != base + n || other.position != 0) return 2
            val left = base > 165 ? 0 as usize : 165 - base - n
            if (first.remaining() != left as uint64) return 3
            for (var i: usize = 0; i < data.length; i += 1) {
                val k = i >= dest && i < dest + n ? base + (i - dest) : i
                if (data[i] != (k + 1) as byte) return 4
            }
        }
    }
    first.position = usize.max_value
    if (first.read_some(data).error == 0 || alias.position != usize.max_value) return 5
    val end = reader(file.open(%s))
    if (end.read_some(data).error != 0 || end.position != 0) return 6
    return 0
}
""" % (path_literal, empty_literal))
        assert payload.read_bytes() == bytes(165)

    run(r"""
import std.network
import std.text
import std.text.encoding
import std.text.ascii
import std.memory.buffer

fun request_from_slice(name: string_view, url: http_url): http_request =
    http_request.create(name.slice(1, name.size() - 1), url)

private fun check_fields(): int {
    val ascii = "AzZ-9^_K@x!4[A\0`"
    val raw = encode_utf8(ascii)
    val block = encode_utf8("Mixed-Name-01234: ok\r\nZ: yes\r\n")
    for (var i: usize = 0; i < ascii.size(); i += 1) {
        val previous = block.bytes[i]
        val expected = to_lower(ascii[i] as int)
        for (var c = 0; c <= 255; c += 1) {
            raw.writable[i] = c as byte
            if (http_field_matches(raw.bytes, ascii) != (to_lower(c) == expected)) return 1
            block.writable[i] = c as byte
            val valid = http_token(c) || (c == 58 && i != 0)
            if ((http_field(block, "z") == "yes") != valid) return 2
        }
        raw.writable[i] = ascii[i] as byte
        block.writable[i] = previous
    }
    for (var n: usize = 0; n <= 36; n += 1) {
        val name = "a".repeat(n)
        val bytes = encode_utf8("_" + "A".repeat(n) + "!")
        if (!http_field_matches(bytes.bytes.subspan(1, n), name)) return 3
        if (http_field_matches(bytes.bytes.subspan(1, n + 1), name)) return 4
        if (n != 0 && http_field_matches(bytes.bytes.subspan(2, n), name)) return 5
    }
    val other = encode_utf8("mixed-Ä-名")
    if (!http_field_matches(other.bytes, "MIXED-Ä-名") || http_field_matches(other.bytes, "MIXED-ä-名")) return 6
    if (http_field(block, "miXed-nAME-01234") != "ok") return 7
    // Cross a word boundary at every offset, with digits before the first
    // punctuation byte and a second field after a nonmatching value.
    for (var n: usize = 0; n <= 24; n += 1) {
        val head = "X0-12349" + "9".repeat(n)
        val key = head + "_Tag!"
        val fields = encode_utf8(head + ": a\r\n" + key + ":\tb \r\n" + key + ": c\r\nZ: end\r\n")
        if (http_field(fields, head) != "a" || http_field(fields, key) != "b") return 8
        if (http_list_field(fields, key) != "b, c" || http_field(fields, "z") != "end") return 9
        val bad = encode_utf8(head + " missing: a\r\nZ: end\r\n")
        if (http_field(bad, "Z") != "") return 10
    }
    return 0
}

fun main(): int {
    val headers = check_fields()
    if (headers != 0) return 100 + headers
    val a = ipv6(8193, 3512, 0, 0, 0, 0, 0, 1)
    if (address_authority(a, 443, 443) != "[" + a.to_string() + "]") return 1
    if (address_authority(a, 8080, 80) != "[" + a.to_string() + "]:8080") return 2
    try { discard address_authority(a, 65536, 443); return 3 } catch (network_error.invalid_port) {}
    try { discard address_authority(a, 0, 0); return 4 } catch (network_error.invalid_port) {}
    val empty = http_url(false, "", 80, "", "")
    if (empty.to_string() != "http://") return 5
    val raw = http_url(true, "example.test", 443, "example.test", "/图\0片")
    if (raw.to_string() != "https://example.test/图\0片") return 6
    for (var n: usize = 0; n < 35; n += 1) {
        val host = "h" + "a".repeat(n)
        val route = "/" + "x".repeat(n)
        val url = http_url(true, host, 443, host, route)
        var method = "HE" + "AD"
        val first = http_request.create(method, url)
        method = "GET"
        val second = request_from_slice("!HEAD?", url)
        if (first.method != "HEAD" || second.method != "HEAD") return 7
        if (first.url != "https://" + host + route || first.url != second.url) return 8
        val expected = "HEAD " + route + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n"
        if (decode_utf8(first.encode(url)) != expected || decode_utf8(second.encode(url)) != expected) return 9
        try { discard first.encode_target(host, route + "#"); return 10 } catch (network_error.invalid_url) {}
        try { discard first.encode_target(host, route + "\\"); return 11 } catch (network_error.invalid_url) {}
        try { discard first.encode_target(host + "\r", route); return 12 } catch (network_error.invalid_url) {}
        try { discard first.encode_target(host, route + " "); return 13 } catch (network_error.invalid_url) {}
    }
    val limit = "/" + "p".repeat(8191)
    val url = http_url(false, "test", 80, "test", limit)
    val req = http_request.create("GET", url)
    if (req.url != "http://test" + limit || req.encode(url).size() < 8192) return 14
    try { discard req.encode_target("test", limit + "q"); return 15 } catch (network_error.invalid_url) {}
    return 0
}
""")
