"""Check stream contracts, record encodings and bounded decoding."""


def verify(run, reject):
    run(r"""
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
    val dst = memory_buffer(5)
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
    if (a.length != 7 || a.bytes[2] != 2 || a.bytes[5] != 4) return 2
    val p = packet(h, -128, "猫")
    val b = binary.encode(p)
    if (b.length != 15 || b.bytes[1] != 2 || b.bytes[11] != 3) return 3
    val q = binary.decode<packet>(b.bytes)
    if (q.id != -128 || q.h.length != 1024 || q.text != "猫") return 4
    try { discard binary.decode<packet>(b.bytes.subspan(0, 14)); return 5 } catch (binary_error.truncated) {}
    try { discard binary.decode<packet>(b.bytes, limits: decode_limits(max_bytes: 9)); return 6 } catch (binary_error.byte_limit) {}
    val c = binary.encode(varint(-1))
    if (c.length != 1 || c.bytes[0] != 1) return 7
    if (binary.decode_varint<int>(c.bytes) != -1) return 8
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
    if (binary.decode_varint<int64>(data.bytes) != int64.min_value) return 2
    val high = binary.encode(varint(uint64.max_value))
    if (binary.decode_varint<uint64>(high.bytes) != uint64.max_value) return 3
    try { discard binary.decode_varint<int>(high.bytes); return 4 } catch (binary_error.invalid_value) {}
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
    if (!remote.is_ipv6() || remote.packed.bytes[2] != 13 || remote.packed.bytes[3] != 184) return 2
    if (ip_address.parse("::1").packed.bytes[15] != 1) return 3
    if (ip_endpoint(remote, 8080).port != 8080) return 4
    try { discard ipv4(1, 256, 3, 4); return 5 } catch (network_error.invalid_host) {}
    try { discard ip_endpoint(local, 65536); return 6 } catch (network_error.invalid_port) {}
    try { discard ip_address.parse("example.com"); return 7 } catch (network_error.invalid_host) {}
    if (host_name("example.com").name != "example.com") return 8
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
    run("""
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
    val data = byte_array(5)
    await output.read_exactly_async(data)
    if (data.as_string() != "hello") return 4
    output.rewind()
    var count = 0
    for await (part in output.chunks(2)) {
        if (part.length > 2 || part.length == 0) return 5
        count += 1
    }
    if (count != 3) return 6
    val dst = memory_buffer(2)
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
    if (bytes.length != 8 || binary.decode<person>(bytes.bytes).name != "Amy") return 4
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
    if (data.length != 10 || data.bytes[1] != 2 || data.bytes[3] != 4) return 1
    val decoded = binary.decode<message>(data.bytes)
    if (decoded.h.kind != 2 || decoded.h.length != 1024 || decoded.text != "猫") return 2
    try { discard binary.encode(message(h, "abcd")); return 3 } catch (binary_error.byte_limit) {}
    data.writable[6] = 4
    try { discard binary.decode<message>(data.bytes); return 4 } catch (binary_error.byte_limit) {}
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
    if (binary.size_of(value) != 13 || bytes.bytes[0] != 2 || bytes.bytes[1] != 1 || bytes.bytes[5] != 63) return 1
    val decoded = binary.decode<packet>(bytes.bytes, endian: endian.big)
    if (decoded.n != 1.5 || decoded.points[0] != 258 || decoded.points[1] != 3) return 2
    try { discard binary.decode<packet>(bytes.bytes, limits: decode_limits(max_elements: 2)); return 3 } catch (binary_error.element_limit) {}
    return 0
}
""")
    run(r"""
import std.memory
import std.serialization.binary
fun main(): int {
    var data: uint16[2] = {258, 3}
    val bytes = binary.encode(data, endian: endian.big)
    if (binary.size_of<uint16[2]>() != 4 || bytes.length != 4 || bytes.bytes[0] != 1) return 1
    var result: uint16[2] = {}
    binary.decode_into(bytes.bytes, span<uint16>(result), endian: endian.big)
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
    if (!scan(input, hex(ref a), b, hex(ref c), bin(ref d), oct(ref e))) return 2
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
    reject(scan + "discard scan(input, hex(address)); return 0 }")
    reject(scan + "val fixed = 0; discard scan(input, hex(ref fixed)); return 0 }")
    reject(scan + "discard scan(input, hex(ref address), address); return 0 }", "disjoint")
    reject(scan + "discard scan(input, bin(ref address), hex(ref address)); return 0 }", "disjoint")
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
