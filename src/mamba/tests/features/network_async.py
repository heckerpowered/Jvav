"""Compile request and socket adapters and exercise failures without a network listener."""


def verify(run, reject):
    run(r"""
import std.network
import std.network.tcp
import std.concurrency.async
import std.io
import std.memory.buffer

async fun exchange(endpoint: ip_endpoint, listener: tcp_listener, buf: byte[]) {
    val other = listener.accept_async()
    val connection = await tcp.connect_async(endpoint)
    val accepted = await other
    await connection.write_async(buf)
    await accepted.read_exactly_async(buf)
}
async fun request(client: http_client): awaitable<int> {
    val target = https("example.invalid") / "api"
    val response = await client.get_async(target) {
        header("Accept", "application/json")
    }
    return response.status_code
}
async fun main(): awaitable<int> {
    val listener = tcp_listener(~(0 as uintptr), 0, -1)
    try { discard await listener.accept_async(); return 1 } catch (network_error.listen_failed) {}
    try { discard await (try tcp.connect_async(ipv4(127, 0, 0, 1), listener.port)); return 2 } catch (network_error.invalid_port) {}
    val closed = tcp_socket(~(0 as uintptr), -1)
    val pending = closed.read_some_async(byte[](1), 0, 1)
    val failure = await pending
    if (failure.bytes != 0 || failure.error == 0 || pending.result().error != failure.error) return 4
    try { discard await closed.read_async(byte[](1)); return 3 } catch (stream_error.read_failed) {}
    return 0
}
""")

    run(r"""
import std.network
import std.memory
import std.memory.buffer

fun literal(host: string_view, width: usize, scope: uint32): bool {
    val expected = ip_address.parse(host)
    val result = dns.get_host_addresses(host)
    if (result.count != 1 || result.storage.size() != 17) return false
    val bytes = result.storage.bytes
    if (bytes.length != 17 || bytes[0] as usize != width) return false
    val first = result.at(0)
    if (first.scope_id != scope || first.packed.size() != width || expected.packed.size() != width) return false
    for (var i: usize = 0; i < width; i += 1) {
        if (first.packed.bytes[i] != expected.packed.bytes[i]) return false
    }
    for (var i = width + 1; i < bytes.length; i += 1) {
        if (bytes[i] != 0) return false
    }
    first.packed.writable[0] ^= 1
    return result.at(0).packed.bytes[0] == expected.packed.bytes[0]
}

fun main(): int {
    if (!literal("0.0.0.0", 4, 0) || !literal("255.255.255.255", 4, 0)) return 1
    if (!literal("::", 16, 0) || !literal("2001:db8:1::42", 16, 0)) return 2
    if (!literal("::ffff:192.0.2.1", 16, 0)) return 3
    if (!literal("fe80::1%17", 16, 17) || !literal("::1%1", 16, 1)) return 4
    if (!literal("fe80::2%4294967295", 16, uint32.max_value)) return 5
    try { discard dns.get_host_addresses("::1%"); return 6 } catch (network_error.invalid_host) {}
    try { discard dns.get_host_addresses("::1%4294967296"); return 7 } catch (network_error.invalid_host) {}
    try { discard dns.get_host_addresses("127.0.0.1%12"); return 8 } catch (network_error.invalid_host) {}
    try { discard dns.get_host_addresses("::1%0"); return 9 } catch (network_error.invalid_host) {}
    return 0
}
""")
