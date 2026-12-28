# HTTP, HTTPS, TLS and DNS

Use `import std.network` on hosted native targets. When opening an HTTPS connection, the client resolves the host, connects and checks the certificate chain and service identity. Use a server that supports the [TLS profile](tls/README.md). This implementation is experimental. See [HTTP/2 and HTTP/3](#http2-and-http3) for protocol selection and limits.

## One-shot requests

```jvav
import std.network
import std.concurrency.async

fun page(): string = https("example.com").get_string()
async fun page_async(): awaitable<string> = await https("example.com").get_string_async()
```

Use `http("localhost", port: 8080)` for plain HTTP. Pass a host to the constructor and use `url.parse(input)` for a complete URL. The same methods work on a constructed URL, a parsed URL or the result of appending path segments.

| Synchronous | Asynchronous | Result |
| --- | --- | --- |
| `get()` | `get_async()` | Full response, including redirects and HTTP errors |
| `get_string()` | `get_string_async()` | UTF-8 string |
| `get_bytes()` | `get_bytes_async()` | `byte[]` |
| `get_stream()` | `get_stream_async()` | Status, headers and a forward-only body stream |
| `download(name)` | `download_async(name)` | Save a successful response to a file |
| `upload(name)` | `upload_async(name)` | PUT a file and return the full response |
| `get_json()`, `get_json<T>()` | `get_json_async()`, `get_json_async<T>()` | JSON tree or decoded value |
| `post(body)` | `post_async(body)` | Full response |
| `post_string(body)` | `post_string_async(body)` | UTF-8 string |

The body-only operations throw `network_error.http_status` outside 200–299 before decoding the body. Call `get` or `post` to inspect a failed response.

## Streaming and files

`get_stream` returns after the response headers. Inspect the status before consuming the body. Copies share the same read position. Only one operation can use the stream at a time.

```jvav
val target = https("example.com") / "data"
val response = await target.get_stream_async(limit: 16777216)
response.ensure_success()
val copied = await transmit_to_end_async(output, response.body_stream)
await response.body_stream.close_async()
```

Import `std.io` for `transmit_to_end` and `transmit_to_end_async`. Read through EOF to detect truncation and malformed chunks. Close explicitly to observe close errors. Dropping the last stream reference releases the connection even if bytes remain unread. The limit counts body bytes after chunk decoding. URL streams and downloads default to `usize.max_value`. A configured `http_client` uses `max_response_bytes` and its asynchronous timeout covers the wait for headers.

```jvav
await target.download_async("data.bin", limit: 16777216)
val reply = await target.upload_async("data.bin")
reply.ensure_success()
```

Downloads require a 2xx response and write a temporary file in the destination directory. Replacement happens only after the body and both closes succeed. Uploads buffer the complete file and use PUT with `application/octet-stream` by default. Async variants use asynchronous network operations and synchronous local file access. For a complete URL string use `http.download`, `https.upload` or their corresponding scheme and async variants.

Buffered response bodies and header bytes use `byte[]`. Pass `response.body` directly to `file.write_bytes` or use `response.text()` for UTF-8.

## Component URLs and request headers

Use one argument per path segment. The builder encodes UTF-8 and reserved characters inside each component. A slash in a segment becomes `%2F`. Repeated query names keep their insertion order. A URL produced by `/` leaves the original value unchanged.

```jvav
import std.network
import std.concurrency.async

async fun search(client: http_client): awaitable<http_response> {
    val target = https("api.example.com", port: 8443) {
        path("api", "users")
        query("name", "Alice Smith")
        query("page", 1)
    }
    return await client.get_async(target) {
        header("Accept", "application/json")
    }
}
```

Pass a typed URL to `http_client` to apply a reusable policy to either scheme. The header receiver runs on the caller. TCP waits on socket events. The experimental QUIC endpoint polls UDP and dispatches handlers on the calling scheduler. `http_client(timeout: 10.seconds)` limits the asynchronous wait only. The operation can still send the request after that wait expires. Avoid blindly retrying a request with side effects.

## HTTP/2 and HTTP/3

The desktop standard library includes Jvav implementations of HTTP/2, HPACK, HTTP/3, QPACK and QUIC v1. Rebuild the compiler after updating the standard library. Applications use the existing `import std.network` API without a separate transport library, environment variable or Go installation.

- HTTPS offers `h2` and `http/1.1` via ALPN. A reusable client learns same-host HTTP/3 endpoints from an authenticated `Alt-Svc: h3=":port"` advertisement. Keep the same client for subsequent requests. The cache recognizes `ma`, `Age`, `clear` and HTTP/2 ALTSVC frames. Alternate requests preserve the origin authority, include `Alt-Used` and retire a misdirected alternative on 421. A connection failure before sending the request can fall back to TLS over TCP. Requests already sent on QUIC are never replayed over TCP.
- An HTTPS listener attempts to bind UDP on the same port as TCP. With UDP unavailable, HTTPS continues over TCP without advertising HTTP/3. Permit both transports through the firewall. Both protocols dispatch the same router and handler API.
- Plain HTTP defaults to HTTP/1.1. An explicit HTTP/2 request uses the cleartext connection preface (prior knowledge). A plain listener accepts either protocol. HTTP/1.1 Upgrade to h2c is unsupported.
- Both versions use the existing [Jvav TLS profile](tls/README.md). The default is X25519MLKEM768 with AES-128-GCM. An application can select another supported key exchange and cipher suite explicitly. QUIC also accepts AES-256-GCM, ChaCha20-Poly1305 and AES-128-CCM. Unsupported key shares, suites or certificates can prevent a handshake.

Use a protocol requirement for an HTTP/3-only endpoint or for interoperability checks. Explicit modes do not downgrade. HTTP/3 requires an HTTPS URL.

```jvav
import std.network

fun fetch(url: string_view): http_response {
    val client = http_client(protocol: http_protocol.http3)
    return client.get(url)
}
```

`http_protocol.automatic` is the default. Other values are `http1`, `http2` and `http3`. The protocol library presents decoded headers and a synthesized status line such as `HTTP/3.0 200 OK`. HTTP/2 and HTTP/3 carry a numeric status on the wire. Header case and order can change. Closing a partially read response cancels its stream. Redirects and decompression remain under caller control.

When an HTTP/2 or HTTP/3 client sends `Expect: 100-continue` and waits to upload a body, the built-in listener sends an interim 100 response. It answers unsupported expectations with 417 and CONNECT requests with 501. The listener stops the unfinished upload on that stream and keeps the connection available for other requests.

### Reusing HTTP/2 and HTTP/3 connections

Requests to one origin can share a connection on the calling scheduler. HTTP/2 waits for the peer's concurrent stream limit before opening a stream. HTTP/3 requests can share the handshake and wait for QUIC stream credit. The scheduler continues to process control frames while a pooled connection is idle. Calling `close_idle_connections()` sends GOAWAY on idle HTTP/2 and HTTP/3 sessions on that scheduler. A later HTTP/3 connection can still resume with a matching, unexpired session ticket. Changing the origin, alternate port or TLS policy prevents that ticket from being reused. A TLS HelloRetryRequest rules out early data for the current handshake. After requesting a different key share, a Jvav server issues a ticket for 1-RTT resumption only. QUIC Retry validates the network path and is separate from a TLS HelloRetryRequest.

Call `await client.migrate_http3_async(target, address)` with a new local IP address to probe another path for an existing connection. The address family must match. Migration requires a confirmed handshake, a spare connection ID and permission from the peer. A false result means that the new path was not selected.

A QUIC peer can advertise a preferred server address. The client prefers its current address family and can probe the other family on a separate socket. A change of IP requires a matching network scope (loopback, private or public). The client keeps the original authority and continues using the original path until the new path is validated. If validation times out, the original path stays in use.

On supported platforms the UDP receiver reports ECN counts in acknowledgments. QUIC tests ECT(0) on each path and stops marking when feedback is missing or inconsistent. Larger transfers use padded PING probes before increasing the UDP payload above 1200 bytes.

To require address validation before allocating connection state, call `server.require_quic_retry()` before `run_async`.

HTTP/3 early data is disabled by default. Opt in only when replaying **every** eligible GET and HEAD is safe, including the full path and query. Set `allow_http3_early_data: true` on `http_client` and call `server.enable_http3_early_data()` before serving. The client requires a suitable ticket. Requests with a body, credentials or custom headers wait for the handshake. The server consumes each ticket once, dispatches after authentication and exposes `request.early_data` to the handler. A handler that cannot safely process early data can return 425 before doing any work. The client retries such an early request once after the handshake.

### Protocol coverage and tests

These implementations are experimental. The current profile does not have comprehensive RFC certification. See [protocol test coverage](HTTP_CONFORMANCE.md) for the exact checks, limitations and reproduction commands.


## Serving HTTP and HTTPS

```jvav
import std.network
import std.concurrency.async

async fun delayed(ctx: http_context) {
    await sleep(25)
    ctx.text("ready")
}

async fun main(): awaitable<int> {
    val server = http.listen(port: 8080)
    await server.run_async {
        get("/") { text("Hello") }
        get("/query") { text(this.request.query) }
        post("/echo") { bytes(this.request.body, 201) }
        get_async("/delayed") { delayed(this) }
    }
    return 0
}
```

Both listeners bind IPv4 loopback by default. Pass a numeric `address` to select an interface. Port zero selects an available port, exposed as `server.port`. For HTTPS load an identity with `tls_server.from_ed25519_files("leaf.pem", "seed.bin")` and substitute `https.listen(port: 8443, identity: identity)`. The built-in listener uses the same [TLS profile](tls/README.md) as the other server APIs.

Register `get`, `post`, `put`, `patch` and `delete` once. An `_async` handler returns an `awaitable<void>`. The server waits for it before sending the response. Alternatively, build an `http_router` separately and pass it to `run_async(router)`. Invalid or duplicate method/path pairs raise `http_server_error.invalid_route` at startup. Paths match literally and case sensitively. The query is separate and both components retain percent encoding. HEAD uses GET and omits the body. Missing paths return 404 and unsupported methods on a known path return 405 with Allow.

Read `this.request.header("X-Name")`, `body`, `text()` or `read_json<T>()`. Catch decoding errors in the handler to choose a client error response. Use `this.response.header(name, value)` for application headers. Select one body with `text`, `html`, `json` or `bytes`, optionally passing a status code. The default empty response is 204. The server supplies framing and content type. An invalid response or a failed handler task produces 500. A multiplexed connection can continue serving other streams.

The built-in HTTP/1.1 listener accepts origin-form targets, one Host field, and fixed-length or chunked request bodies. Each request is buffered before dispatch. Limits are 8 KiB per line, 64 KiB of fields including trailers and 8 MiB of decoded body. Expect requests receive 417. Connections run concurrently on the calling scheduler, with up to `max_connections` active peers (default 128). Keep-alive requests on one connection run in order. Each request read, including an initial TLS handshake, and each response write has a 30 second deadline. Handler execution has no implicit deadline.

To coordinate shutdown, save the task returned by `run_async`, then call `await server.stop_async()` and await the saved task on the same scheduler. Stopping wakes the accept loop and interrupts idle reads. It waits for active handlers, writes and connection cleanup. A handler can signal a supervisor to stop the server. Awaiting shutdown inside that same handler would wait for itself.

The HTTP/2 server announces shutdown with GOAWAY even on an idle connection. It waits up to one second for a PING acknowledgment so that requests already in transit can arrive. A second GOAWAY identifies the last accepted stream. The server allows another second for incomplete uploads and waits for dispatched handlers to finish. New streams beyond the final boundary are refused.

## Typed endpoints and asynchronous TCP

Import `std.network`, `std.network.tcp`, `std.io`, `std.memory.buffer` and `std.concurrency.async` for the following operations.

```jvav
val local = ipv4(127, 0, 0, 1)
val listener = tcp.listen(local, 0)
val accepting = listener.accept_async()
val client = await tcp.connect_async(ip_endpoint(local, listener.port))
val peer = await accepting
```

Use `ipv6` with eight numeric groups or `ip_address.parse(text)` for numeric input. `host_name(text)` opts into DNS. Packed addresses pass directly to TCP and UDP. An endpoint with port zero can be used for binding. Import `std.network.udp` for `udp_socket.bind(endpoint)` and `socket.send_to(endpoint, data)`.

The scheduler waits for socket readiness with kqueue on macOS and epoll on Linux. On Windows, Winsock events and overlapped transfers report completion through registered waits into the scheduler's IOCP. A numeric address avoids name resolution. For a hostname, only the system resolver runs on a blocking worker. Certificate file loading and protocol processing still run on the calling thread.

Use one event thread to start I/O and close handles. Each socket allows one pending read and one pending write. A listener allows one pending accept. Keep the corresponding buffer range exclusively available until completion. Do not mix synchronous access to the same direction with a pending operation. Await outstanding I/O before calling `close()`. A close while an operation is pending reports failure. The last reference releases the handle. Closing a listener leaves established connections open.

```jvav
val buffer = byte[](4096)
val pending = peer.read_async(buffer)
await client.write_async("hello")
val count = await pending
```

A nonempty read can finish with fewer bytes than requested. A zero result on that read indicates EOF. For a fixed-size message use `await peer.read_exactly_async(buffer)`. If a `wait_for` deadline expires, the original task still owns the pending read and can be awaited again.

## Socket options and multicast

Import `std.network` for addresses, `std.network.tcp` for TCP and `std.network.udp` for datagrams. On macOS, Linux and Windows, each option property reads or updates the system socket shared by all references. For example, on a connected TCP socket:

```jvav
client.no_delay = true
client.keep_alive = true
client.receive_buffer_size = 65536
val actual = client.receive_buffer_size
```

| Property | Meaning |
| --- | --- |
| `local_endpoint` | Read-only local address and assigned port of a TCP connection, listener or UDP socket. A wildcard binding can still have an unspecified address. |
| `remote_endpoint` | Read-only peer address and port of a TCP connection. |
| `no_delay`, `keep_alive` | Disable Nagle buffering or enable idle connection probes on TCP. |
| `send_buffer_size`, `receive_buffer_size` | Positive TCP or UDP buffer sizes in bytes. Reading returns the size chosen by the system, which may differ from the request. |
| `ttl` | IPv4 unicast TTL or IPv6 unicast hop limit from 1 through 255. |
| `broadcast` | Permit IPv4 UDP broadcast. Use `ipv4.broadcast()` for the limited broadcast destination. |
| `multicast_ttl` | Separate UDP multicast limit from 0 through 255. Zero keeps traffic local to the host. |
| `multicast_interface` | Outgoing multicast interface. Null requests the bound interface or system default. |

Endpoint queries return null when unavailable. Invalid option values and IPv6 broadcast access throw `network_error.invalid_socket_option`. Reading or writing options on closed sockets throws `network_error.closed`. A failed system option request throws `network_error.socket_option_failed`. A multicast interface lookup can also report `interface_query_failed` or `interface_not_found`.

Use `nic.supports_multicast` to check the interface snapshot. Join a group to receive datagrams. Selecting the outgoing interface is a separate operation.

```jvav
val socket = udp_socket.bind(ipv4.any(), 0)
val group = ipv4(239, 255, 0, 1)
if (socket.error == 0 && socket.join_group(group, via: nic)) {
    // Receive datagrams sent to the group at socket.port.
    discard socket.leave_group(group, via: nic)
}
discard socket.close()
```

The group must match the socket family. Omit `via` to use the interface requested at bind time, or the system default if none was requested. An explicit interface cannot override a conflicting binding. IPv4 uses the first nonzero IPv4 address from the snapshot. IPv6 uses the interface index. Reuse the same snapshot when leaving. Closing the socket releases its memberships. Use `socket.multicast_interface = nic` for outgoing multicast, or assign null to restore the bound interface or system default.

## Link addresses and packet bytes

`network_interface.mac_address` still returns bytes of the original width. `ethernet_address` returns a `mac_address` only for six-octet addresses. `mac_address.parse("02:00:00:00:00:01")` also accepts consistent hyphens and uppercase digits. Invalid text throws `network_error.invalid_mac_address`.

The codecs in `std.network.raw` work on bytes in memory. `ethernet_frame.decode` expects Ethernet II without a preamble or FCS and keeps padding in the payload. `icmpv4_message.decode` expects just the ICMPv4 message, verifies the checksum and preserves the type-specific fields in the body. Each decoder copies the payload and returns null on invalid framing. `encode()` returns a new byte array. These operations do not open a device or transmit packets.

## Sending Ethernet frames and IP payloads

On desktop targets, choose the layer that owns the header. The Ethernet sender takes a complete Ethernet II frame. For IP, `send_to` takes the destination and the bytes following the host-supplied IP header. The static `raw_ip_socket.send_packet` takes a complete IP packet. The host selects the route, constrained by `via` when specified.

```jvav
import std.network
import std.network.raw
import std.memory.buffer

fun send_frame(nic: network_interface, destination: mac_address, payload: byte[]) {
    val link = raw_ethernet_socket.open(nic)
    val frame = ethernet_frame(destination, link.source, 0x88b5, payload)
    link.send_frame(frame)
}

fun send_message(nic: network_interface, destination: ip_address, message: icmpv4_message) {
    val ip = raw_ip_socket.open(ip_protocol.icmp, via: nic)
    val payload = message.encode()
    ip.send_to(destination, payload.bytes)
}
```

Both senders release their resources automatically when the last reference goes away. An optional `close()` affects every alias and returns zero on success. A successful send means local acceptance only. A failed send throws. Neither operation waits for a reply.

Ethernet requires an active non-loopback adapter with a six-byte address. The frame source must match `link.source`. Linux uses packet sockets, macOS uses BPF, and Windows loads an existing Npcap installation only when opening an Ethernet sender. Missing Npcap raises `network_error.driver_unavailable`.

For IP, `ip_protocol.icmp` selects IPv4 and `ip_protocol.icmpv6` selects IPv6. The numeric overload accepts protocol numbers 1 through 254 with `ipv6` defaulting to false. Host permissions and protocol restrictions apply. macOS uses its restricted ICMPv4 datagram socket for requests such as echo. This socket adds no UDP header.

### Handwritten ICMP and IP headers

An ICMP message can be any byte buffer. Protocol number 1 identifies ICMPv4 in the IPv4 header. The message type, code, checksum and body are independent of the protocol selector. This example encodes a local echo request without using the message class or protocol enum.

```jvav
import std.network
import std.network.raw
import std.memory.buffer

fun local_echo() {
    val local = ipv4(127, 0, 0, 1)
    val message = byte[](8)
    message.clear()
    message.writable[0] = 8
    message.writable[7] = 1
    val sum = internet_checksum(message.bytes)
    message.writable[2] = (sum >> 8) as byte
    message.writable[3] = sum as byte
    val ip = raw_ip_socket.open(1)
    ip.send_to(local, message.bytes)
}
```

To choose the IPv4 header as well, replace the final two statements with `raw_ip_socket.send_packet(ipv4_packet(local, local, 1, message, ttl: 32))`. If you already have a complete packet in network byte order, pass `packet_bytes.bytes` directly. The byte overload requires the exact IP length and a valid IPv4 header checksum. The payload remains opaque to the library. An ICMPv6 checksum also needs the IPv6 pseudo-header.

Each complete send opens a dedicated socket. Supply `via` to select the outgoing interface. The source address is taken from the packet header, and the host decides whether to accept it. The library does not check source address ownership or bind the socket to that address. Raw socket permissions and host restrictions apply, including to ICMP on macOS. Linux, macOS and Windows have IPv4 adapters. Linux and Windows request IPv6 header inclusion where available. macOS reports `protocol_not_supported` for complete IPv6 sends. The host can rewrite fields such as total length, identification and checksum. No Ethernet header is required.

## Receiving frames and IP payloads

`raw_ethernet_socket.open(nic)` retains its send-only default. Set `receive_type` to an outer EtherType to opt into local unicast reception. `receive_frame()` blocks until a matching, complete frame arrives. It skips outgoing, multicast, broadcast and truncated frames. A driver may remove VLAN tags or padding before delivery. No promiscuous mode is requested.

```jvav
import std.network
import std.network.raw
import std.memory.buffer

fun next_tag(nic: network_interface): vlan_tag? {
    val link = raw_ethernet_socket.open(nic, receive_type: 0x8100)
    val frame = link.receive_frame()
    return vlan_tag.decode(frame.payload.bytes)
}

fun next_message(ip: raw_ip_socket): ip_datagram? {
    if (!ip.readable(1000)) return null
    return ip.receive_from()
}
```

The timeout is in milliseconds. Serialize reads and close operations. Each IP result owns its source address and payload. The host chooses which messages are delivered. Match a reply to the request in your protocol. For IPv4 the adapter removes the native header including options. IPv6 sockets supply the upper-layer payload directly.

| In-memory codec | Input and result |
| --- | --- |
| `vlan_tag` | One tag following the outer EtherType, including priority, drop eligibility, VLAN ID 0–4094, inner EtherType and payload |
| `arp_packet` | Ethernet/IPv4 request or reply, ignoring trailing padding |
| `ipv4_packet` | Header with checksum and up to 40 bytes of padded options, followed by payload |
| `ipv6_packet` | Base header and payload, including any extension headers, without jumbograms |

The IP codecs operate on complete wire packets. Pass only the upper-layer bytes to `raw_ip_socket.send_to`. The codecs do not reassemble fragments.

## Experimental QUIC datagrams

The low-level `quic_connection` constructor accepts `datagrams: true` before the handshake. The [RFC 9221](https://www.rfc-editor.org/rfc/rfc9221.html) extension defaults to off. It applies to the transport only. HTTP/3 still uses its existing stream mapping.

After negotiation, `send_datagram(bytes)` queues one message for `flush()`. It returns false before the handshake finishes, without peer support, or when the output queue has 64 pending frames. The payload limit is 1156 bytes and the encoded frame must fit the advertised peer limit. Oversize messages throw `network_error.limit_exceeded`. The transport accounts for congestion but never retransmits a lost datagram. Drive packet processing as usual and poll `receive_datagram()` for a message or null. At most 64 incoming messages are queued. No early datagrams are accepted.

## Blocking application clients

Each client owns its connection resources. Serialize operations and use the protocol shutdown method when the peer should receive a final command.

| Import | Operation | Scope |
| --- | --- | --- |
| `std.network.mqtt` | `mqtt_client.connect(host, client_id)`, `subscribe(filter)`, `publish(topic, bytes)`, `receive()`, `disconnect()` | MQTT 3.1.1 clean session, QoS 0, no authentication or keepalive, 8 MiB remaining-length limit. Implicit TLS on port 8883 by default. |
| `std.network.ftp` | `ftp_client.connect(host)`, `download(path)`, `quit()` | Anonymous plaintext FTP on port 21. Binary transfers with EPSV to the control peer only. Default download limit 8 MiB. |
| `std.network.smtp` | `smtp_client.connect(host, client_name)`, `send(sender, recipient, message)`, `quit()` | Implicit TLS on port 465 by default. Requires a relay that accepts unauthenticated mail. Supply headers and body as a complete 7-bit message, at most 8 MiB and 998 bytes per line. |
| `std.network.grpc` | `grpc_client().unary(target, bytes)` | [Unary gRPC over HTTP/2](https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md). Use a full `http_url` with the method path and supply serialized protobuf bytes. No compression, streaming or stub generation. |

For plaintext MQTT and SMTP explicitly set both `port` and `secure: false`. No STARTTLS upgrade is attempted. Reconnect after a failed FTP transfer or SMTP transaction. Do not automatically repeat a submission after a lost final reply, since the relay might already have accepted it.

The gRPC result carries `status`, `message`, `payload` and the original `response`. Check `is_success()` before decoding the payload. The HTTP client keeps HTTP/2 trailing fields separate on collected responses. Use `response.trailer(name)` to retrieve the first matching field.

## JSON and request bodies

```jvav
import std.network
import std.concurrency.async
import std.serialization.json

struct user(val name: string)

async fun create_user(): awaitable<http_response> {
    val users = https("api.example.com") / "users"
    val data = json.object { field("name", "Alice") }
    return await users.post_async(data) {
        header("Accept", "application/json")
    }
}

async fun fetch_user(id: int): awaitable<user> {
    val target = https("api.example.com") / "users" / id
    return await target.get_json_async<user>()
}
```

Omit `<user>` to get a `json_value`. Both forms support decoding a copyable struct without reference fields. For a move-only result, decode after awaiting the body with `json.decode<T>(await target.get_string_async())`.

POST serializes a `json_value`, encodes text as UTF-8 or sends bytes unchanged. The default content type is `application/json`. For plain text use `target.post_string("hello", "text/plain")`. Asynchronous requests copy mutable body bytes before returning. You can reuse a request or edit its original buffer immediately.

With the built-in HTTP/1.1 implementation, `response.status_line` preserves the final HTTP version, status code, spaces and reason phrase without the terminating CRLF. `response.headers` holds the raw field lines including their CRLFs. `response.body` contains the bytes. `try response.header("Location")` returns the first matching field or an empty string. Redirects are returned to the caller. The API does not automatically apply decompression, cookies or credentials. Applications decide whether to retry failed requests.

## Plain HTTP

Plain requests use TCP directly and require no CA file. The string shortcuts `http.get_string("http://localhost:8080/")` and `https.get_string("https://example.com/")` still enforce their respective schemes, including the `_async` variants. String overloads and `send(request)` on `http_client` continue to require HTTPS. Use `http.send(request, max_response_bytes: 1048576)` to control a plain response limit.

A failed TLS connection never triggers a cleartext retry. HTTP and HTTPS share a parser when using HTTP/1.1. A connection-delimited body ends at TCP EOF for HTTP or authenticated close_notify for HTTPS. Premature EOF within a declared length or a chunk fails on either transport.

## Reuse HTTP connections

Keep one `http_client` for related requests. Its synchronous, asynchronous and streaming methods share connection pools. URL shortcuts and standalone `http` and `https` calls have no shared pool.

```jvav
import std.network
import std.time

fun fetch_pages(): string {
    val client = http_client(max_idle_connections: 8, idle_timeout: seconds(30))
    val first = client.get_string("https://example.com/first")
    val second = client.get_string("https://example.com/second")
    client.close_idle_connections()
    return first + second
}
```

Each client manages separate HTTP/1.1, HTTP/2 and HTTP/3 caches. The default entry limit is eight per cache. The client checks expiration before reuse. Set `max_idle_connections` to zero or `idle_timeout` to a nonpositive duration to disable reuse. The separate `timeout` limits asynchronous waits. Calling `close_idle_connections()` closes the current idle set. Active requests can finish and return connections afterwards.

HTTP/2 and HTTP/3 connections belong to the thread that opened them. While the event loop runs, it processes idle control frames on its own connections and also handles QUIC loss recovery and idle expiry. A worker making synchronous requests services its own connections during calls. Keep related requests on the same thread to reuse a connection. HTTP/1.1 has no background timer.

On macOS and Linux, asynchronous HTTP/3 reads wake when a datagram arrives. Streams on the same UDP socket share a readiness notification. A timer still advances loss recovery on active connections. A listener with no peers or retained close packets can sleep until input or shutdown. Windows and failed readiness registrations use the timer. With connection reuse disabled, the client signals QUIC closure after the final response or when the application closes its body stream.

In HTTP/1.1 each request has exclusive use of its connection. Reuse requires a matching scheme, host, port and Host field. HTTPS also requires the same trusted roots, group, cipher suite and signature policy. The client follows HTTP/1.1 [persistence rules](https://www.rfc-editor.org/rfc/rfc9112.html#section-9.3) and always retires HTTP/1.0 connections. A response with `Connection: close`, a body delimited by connection closure, a framing error or extra bytes cannot be reused.

Read a streaming body through EOF to make its connection available. Closing early discards an HTTP/1.1 connection or cancels the individual multiplexed stream. Once the connection returns to the pool, closing the old stream cannot affect a later request. The client checks idle sockets before reuse. A server can still disconnect during a request, so the client reports the error without replaying the request.

## Reuse configuration

```jvav
import std.network

fun fetch(url: string_view): string {
    val client = try http_client.with_ca_file("root.pem")
    client.max_response_bytes = 1048576
    return try client.get_string(url)
}
```

Reuse a client to load the trust bundle once. `try http_client.create()` and the one-shot calls use `/etc/ssl/cert.pem` on macOS and `/etc/ssl/certs/ca-certificates.crt` on Linux. Supply a CA file on Windows or when the platform file is unavailable. The library reads files directly and does not consult Keychain or the Windows certificate store. An explicit file replaces the default bundle. Only use roots from a trusted source.

The default is TLS 1.3 with X25519MLKEM768 and AES-128-GCM. The server must support the offered group and suite. To also require ML-DSA for the handshake and presented certificate signatures, set the signature policy before connecting.

```jvav
import std.network

fun signed_service(url: string_view): string {
    val options = try tls_options.with_ca_file("pq.pem")
    options.require_ml_dsa = true
    val client = http_client.create(options)
    return try client.get_string(url)
}
```

`options.group` and `options.suite` accept the identifiers in `std.cryptography.primitives.hybrid` and `std.network.tls`. For example, `options.group = tls_group_secp256r1` selects P-256 after importing `std.network.tls`. The profile offers one combination and has no automatic fallback or HelloRetryRequest. Certificate checking uses the original DNS name or IP address, the system clock, an ordered leaf-first chain and the selected roots. The [path validator](../cryptography/primitives/x509/path.jvav) does no path discovery, revocation checks or intermediate downloads. To check a chain separately, use `val chain = try certificates.load("leaf.pem")` followed by `try chain.verify(host, roots)`. Load roots independently with `certificates.load` or `certificates.system`. Files may contain PEM blocks or concatenated DER.

## Customize a request

```jvav
import std.network

fun update(client: http_client, url: string_view, text: string_view): http_response {
    val request = http_request.create("PUT", url)
    try request.add_header("Accept", "text/plain")
    try request.set_body(text, "text/plain; charset=utf-8")
    return try client.send(request)
}
```

For a one-shot request use `request.send()` or `await request.send_async()`. Both select the transport from the URL. Use `await client.send_async(request)` for a custom HTTPS policy.

Use absolute URLs with an ASCII hostname, IPv4 address or bracketed IPv6 literal. Percent-encode non-ASCII path and query bytes. Fragments are omitted. Credentials in URLs, header line breaks, CONNECT, TRACE and caller-specified framing or routing headers are rejected. Use `set_body` to set both data and media type. Never add Content-Length yourself.

The HTTP/1 client sends HTTP/1.1 and accepts HTTP/1.0 and HTTP/1.1 responses with ASCII fields. It handles [body lengths](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3), chunked transfers, informational responses and bodies terminated by TLS close_notify. It rejects conflicting framing and ignores trailers after parsing them. The default body limit is 8 MiB after dechunking. Lines are limited to 8192 bytes and field sections share a 64 KiB budget. The asynchronous wait timeout does not impose a transport deadline.

## Exchange data over TLS

```jvav
import std.network

fun query(host: string_view, port: int): string {
    val stream = try tls_client.connect(host, port)
    try stream.write("ping")
    val reply = try stream.read_to_end()
    try stream.close()
    return try reply.to_utf8()
}
```

For an asynchronous connection use `await tls_client.connect_async(host, port, options)` or `await listener.accept_async()`. Both sides can share one scheduler. Use `await stream.write_async(data)`, `await stream.read_async()` and `await stream.close_async()`. A TLS stream shares one record buffer and requires serialized operations. Retain shared payload bytes unchanged until the write completes. An empty block indicates authenticated shutdown.

For a custom policy, pass options as a third argument. `tls_client.authenticate(socket, host, options)` takes ownership of an already connected TCP socket, including on failure. Supply the intended service name even when connecting by address.

`write` sends all UTF-8 text or bytes. `read()` returns an arbitrary nonempty block or an empty buffer on authenticated shutdown. One write may require several reads. Use `read_to_end()` or `read_text()` only when the peer closes its sending side to mark the end of a message. Both accept a byte limit, defaulting to 8 MiB. Transport and protocol errors retire the stream. Serialize operations and call `close()` when finished, including on application failures. Closing twice is safe.

```jvav
import std.network

fun serve_once(): int {
    val server = try tls_server.from_ed25519_files("leaf.pem", "seed.bin")
    val listener = try server.listen("127.0.0.1", 9443)
    try {
        val peer = listener.accept()
        peer.write("hello")
        peer.close()
    } catch {
        try listener.close()
        return 1
    }
    try listener.close()
    return 0
}
```

The server accepts a PEM or DER chain and a separate raw 32-byte secret seed. `from_ml_dsa_files` defaults to ML-DSA-65. Pass the original parameter set for other ML-DSA seeds. Keep the seed file private. Use `tls_server.create(chain, key)` with an in-memory Ed25519 or ML-DSA key. Each accepted connection owns its socket. Closing the listener leaves existing streams open.

## Resolve a name

```jvav
import std.network

fun first_address(host: string_view): string = try dns.resolve(host)

fun direct(host: string_view, resolver: string_view): dns_answer =
    try dns.lookup(host, resolver, dns_record.aaaa)
```

`dns.get_host_addresses(host)` uses the system resolver and returns up to 64 addresses in resolver order. Read `count` and call `try addresses.at(i)` for an address. `connect_tcp(host, port)` tries each address in turn. HTTPS and TLS do this automatically.

`dns.lookup` sends a classic DNS query to a numeric server, defaulting to an A query on port 53. The result has `addresses` and `ttl_seconds`. The UDP operation timeout defaults to 3000 ms. Truncated replies are retried over blocking TCP. There is no DNSSEC validation. See the [wire APIs](tls/README.md#dns) for custom transports.

## Failures and verification

Catch specific `network_error` values such as `invalid_url`, `identity_mismatch`, `unknown_authority`, `unexpected_eof` and `limit_exceeded`. Filesystem errors propagate from CA and key loading. Invalid UTF-8 throws `crypto_error.invalid_utf8` from `std.cryptography`.

Run the [loopback tests](../../mamba/tests/tls/easy/verify.py) on macOS or Linux with Python 3 and a local OpenSSL that supports X25519MLKEM768. The tests create temporary credentials and do not install trust anchors.

```sh
python3 -B src/mamba/tests/tls/easy/verify.py build/project -O2 --openssl /path/to/openssl
```
