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
