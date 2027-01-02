# Networking, HTTP, HTTPS, TLS and DNS

Use `import std.network` on hosted native targets. When opening an HTTPS connection, the client resolves the host, connects and checks the certificate chain and service identity. Use a server that supports the [TLS profile](tls/README.md). This implementation is experimental. See [HTTP/2 and HTTP/3](#http2-and-http3) for protocol selection and limits.

## In-process networks

On macOS, Linux and Windows, `network.system` uses the host. Existing calls such as `tcp.connect`, `udp_socket.bind` and `https.get` keep that default. Choose a network when constructing a client or opening a listener. The choice stays local to those objects.

The experimental [user-space stack](stack.jvav) runs entirely in process. This example runs an HTTP server and a client over a private IPv6 link. Both tasks share one scheduler, so use the asynchronous methods on both sides.

```jvav
import std.network
import std.utility
import std.concurrency.async

async fun main(): awaitable<int> {
    val (a, b) = virtual_ethernet.pair(mtu: 1500)
    val client = network_stack(a)
    val server = network_stack(b)
    client.add_host("service.test", server.address_v6)
    val service = server.http.listen(server.address_v6, 8080)
    val running = service.run_async {
        get("/") { text("Hello") }
    }
    val reply = await client.http.get_async("service.test:8080/")
    await service.stop_async()
    await running
    return reply.status_code == 200 ? 0 : 1
}
```

Use `tcp.listen(8080)` to listen on 127.0.0.1 with the system stack. For direct I/O also import `std.network.tcp` or `std.network.udp`. Each interface owns one address per family. Supply `address` and `address_v6` to override the defaults derived from the port number. A stack view selects one such interface. The primary address is IPv4. Port zero requests a free port in the selected family and transport.

```jvav
val listener = tcp.listen(8080, stack: server) // Same as server.tcp.listen(8080)
val stream = tcp.connect(server.address, 8080, stack: client)
val peer = listener.accept()
val sender = client.udp.bind()
val receiver = server.udp.bind()
sender.connect(ip_endpoint(server.address, receiver.port))
```

- **Links.** Use [virtual_ethernet.loopback()](links.jvav) for a single port, `pair()` for two, or call `attach()` on the same `ethernet_switch` for each participant. The `ethernet_link` concept covers `send` and `receive` on native and virtual Ethernet. Explicit frame sends are copied to the raw queues of matching peers. Valid unicast UDP and TCP, including reassembled fragments, can also reach local sockets. A virtual port without an attached stack can exchange frames with a TCP listener. Use its MAC address as the source so replies reach its raw queue. Stack-to-stack traffic uses its own queues. The port counters include both paths.
- **Isolation.** One stack may attach per port. All views of one host share names, routes and port bindings. Each client owns its connection pool. Register multiple addresses with `add_host`, inspect them with `resolve_all` and remove the name with `clear_host`. Unknown names fail locally. Keep a connection's service name for TLS authentication. The segment never registers a device, changes a route or uses system DNS. No host permissions are needed for virtual links.
- **Protocols.** Use `client.http` or `client.https` for GET, POST and listeners. Pass `stack: client` to `http_client`, `tls_client.connect`, `websocket.connect`, `grpc_client`, the FTP, SMTP and MQTT connect methods, the DNS client factories and QUIC. Explicit DNS queries still need a resolver on that segment. For private HTTPS, use `http_client(tls_options.with_ca_file("root.pem"), stack: client)`. Automatic mode uses TLS ALPN over TCP. Select `protocol: http_protocol.http3` to use virtual UDP. Use the host stack for interface migration and host-only socket options.
- **Limits.** The default Ethernet payload MTU is 65575 bytes. `queue_capacity` defaults to 256 entries per raw receive queue, accept backlog, TCP direction or UDP endpoint. Set both at link creation. Full raw queues reject the send, full backlogs reject connections, TCP waits for readers and UDP drops new arrivals. Incomplete IP datagrams have a separate limit of the same size per node. The oldest assembly is evicted first.
- **Loss.** Call `a.drop_next()` after connecting to lose the next outbound frame on port `a`. Use `a.drop_next(2, after: 3)` to pass three frames before losing two. A new call replaces the schedule. Zero cancels it. A dropped frame increments only the transmit counter. This also applies to control traffic, including ACKs.
- **Connections.** All interfaces on a virtual host share one [TCP engine](tcp/engine.jvav). It looks up a connection by local and remote IP addresses and ports before considering a listener. Only serialized packets cross the link. A listener owns its half-open and completed backlog entries until `accept()` returns them. Closing it aborts unaccepted entries and leaves accepted sockets intact. Each socket reports its local `statistics().state`.
- **TCP handshake.** [Initial sequence numbers](tcp/sequence.jvav) combine a monotonic counter with HMAC-SHA-256 over the address and port tuple using a per-stack random key. SYN retries keep the same sequence number and MSS option. Each side advertises its own maximum payload. `statistics().mss` reports the effective send limit after applying the peer offer, the path MTU and the space reserved for negotiated options. An absent offer defaults to 536 bytes for IPv4 and 1220 for IPv6. For example, on a 1500-byte link an IPv4 peer offering 1200 bytes limits that direction to 1200 bytes.
- **TCP sequence space.** Sequence and ACK numbers wrap at 32 bits. SYN and FIN each consume one position. Only an exact reset at the expected sequence position aborts a synchronized connection. An in-window mismatch prompts a rate-limited challenge ACK. During TIME-WAIT the four-tuple remains reserved, resets are ignored and a retransmission of the final FIN restarts the timer.
- **TCP.** Writes accept local bytes. Each direction segments to its effective MSS and retains unacknowledged data. The receiver buffers out-of-order segments and suppresses duplicates. When its queue fills, it advertises a zero window. Reading a segment reopens it. A waiting writer probes after timeout if the update is lost. See [congestion control and retransmission timers](tcp/recovery.jvav) for slow start, congestion avoidance, Limited Transmit, NewReno and RTT estimation. Timeout starts at one second and doubles up to 60 seconds. Either side drives timers during I/O or `statistics()`. There is no worker when both sides are idle. Inspect `congestion_window`, `slow_start_threshold`, `bytes_in_flight`, `retransmissions` and `retransmission_timeout` on a socket snapshot.
- **UDP.** The source [fragments](ip/fragments.jvav) oversized IPv4 and IPv6 packets. Maximum UDP payloads are 65507 and 65527 bytes respectively. Only complete, validated datagrams reach the socket. Fragments expire after 60 seconds. There is no UDP retry. Use `prevent_fragmentation()` to reject an oversized send and `udp_socket.too_large(status)` to recognize the error.
- **Lifetime.** Sockets retain their attachment. Call `shutdown_write()` to wait for acknowledgement before closing. Releasing the last reference closes a socket. The local engine retains outstanding protocol state independently of the handle. Active close retains TIME_WAIT for 240 seconds. Explicitly closing a port disconnects all aliases and wakes waiters. Avoid blocking both ends on the same thread. Asynchronous virtual operations retry after a one-millisecond scheduler delay when they cannot progress.

### IP packets, routes and link drivers

[IP](ip/routing.jvav) selects a next hop for a final destination. TCP, UDP and application protocols use the same IP output path. Each [input interface](ip/host.jvav) validates the destination, reassembles fragments and dispatches the payload by protocol number.

| Boundary | Send | Receive |
| --- | --- | --- |
| Application protocol | `socket.send_to(peer, payload)` | `socket.receive()` returns a source address and payload |
| Packet driver | `link.send(packet.bytes)` supplies inbound IP | `link.receive()` returns an outbound packet and its next hop |
| Ethernet driver | `adapter.input(frame)` supplies inbound Ethernet | `adapter.try_output()` returns a frame or null |

```jvav
import std.network
import std.network.raw

val link = ip_link()
val host = network_stack(link, ipv4(192, 0, 2, 10), ipv6(0xfd00, 0, 0, 0, 0, 0, 0, 10))
host.set_route(ipv4.any(), 0, ipv4(192, 0, 2, 1))
host.set_route(ipv4(192, 0, 2, 0), 24)
val socket = host.open_protocol(253)
socket.send_to(ipv4(198, 51, 100, 7), "hello".as_bytes())
val outbound = link.receive()
```

Here `outbound.next_hop` is 192.0.2.1. The destination in `outbound.packet` remains 198.51.100.7. The /24 route takes precedence for local destinations. Without a matching route the link is asked for direct delivery. Use `remove_route(prefix, length)` to remove one entry. The root stack chooses the longest matching prefix across active interfaces. Use `host.route_to(peer)` to pin the result, or `host.on_interface()` to pin the current interface. Wildcard listeners and UDP sockets on the root cover all addresses of the chosen family, including addresses added later. The stack does not forward transit traffic or install OS routes.

A packet interface may start unnumbered. Use `add_address` and `remove_address` to update it. The first address of each family is its primary address. Read `addresses` for a snapshot. The default source shares the longest prefix with the destination on the selected interface.

A packet driver can carry IPv4 and IPv6 directly, with no MAC addresses. For Ethernet, construct `ethernet_adapter(link, local_mac)` after binding the device. Use the adapter as the exclusive consumer of the packet queue. Pass received Ethernet frames to `input` and send frames returned by `try_output` on the underlying Ethernet link. Keep polling while waiting for replies. The [adapter](ethernet/adapter.jvav) handles ARP and IPv6 neighbor solicitations and advertisements. Resolution retries run on polls, with up to three attempts spaced at least one second apart. The next poll at least one second after the final unanswered request drops the waiting packets. Call `clear_neighbors()` when mappings change. The caller owns the underlying device, its receive filters and the I/O loop. No driver starts automatically.

On a [virtual segment](ethernet/virtual_link.jvav), attaching a stack registers its configured addresses without extra frames. This keeps the existing loss schedule, frame counters and latency model. Use `ip_link(alongside: host)` and `host.attach(link, v4, v6)` to add a packet driver to the same host.

### Fast Open on a delayed link

Pass a nonnegative `latency` to `pair`, `loopback` or `ethernet_switch`. It is the one-way propagation delay of every frame, including the SYN, ACK and response. The default is zero. Use the same client stack and listener for both connections so the second one can reuse the first cookie.

```jvav
import std.network
import std.network.tcp
import std.memory.buffer
import std.utility
import std.time

val (a, b) = virtual_ethernet.pair(mtu: 1500, latency: milliseconds(150))
val client = network_stack(a)
val server = network_stack(b)
val listener = server.tcp.listen(8080, fast_open: true)
val endpoint = ip_endpoint(server.address, listener.port)
val first = client.tcp.connect_fast_open(endpoint, "ping".as_bytes())
val peer = listener.accept()
val next = client.tcp.connect_fast_open(endpoint, "ping".as_bytes())
val early = next.socket.statistics().fast_open_bytes
```

Use only replay-safe prefixes with [Fast Open](tcp/fast_open.jvav) ([RFC 7413](https://www.rfc-editor.org/rfc/rfc7413.html)). A new listener has a fresh cookie secret. A missing, stale or rejected cookie permits ordinary delivery after the SYN-ACK. A virtual stack caches a cookie for an hour, keyed by local address, peer address and service port. A timeout, a relevant ICMP error or the rejection of SYN data suppresses Fast Open for that endpoint for 60 seconds. A replacement cookie becomes usable after this interval. The virtual stack reports the locally accepted prefix in `result.bytes`. Write any suffix starting at that offset. `statistics().fast_open_bytes` counts the subset acknowledged on the SYN. For example, a 1500-byte MTU with IPv4, the default options and a 16-byte cookie leaves 1432 bytes for early data.

To measure a request and response, start a concurrent `accept_async()` and read before the client starts `connect_fast_open_async(endpoint, request)`. Allow the server to reply while still in `syn_received`. Measure until the client reads the response. The connect operation itself still waits for the SYN-ACK. Saving one round trip requires enough early bytes to produce the response. A listener can accept early data before the final handshake ACK, so a peer can disconnect after the application has acted.

To compare recovery, call `a.drop_next()` immediately before an otherwise idle client sends its SYN, or `b.drop_next()` before the server replies. A lost SYN forces the client to retry without early data. When the SYN-ACK is lost, the server may have already sent a response that the client cannot yet accept. A handshake timeout sets a retransmission interval of at least three seconds upon establishment ([RFC 6298, section 5](https://www.rfc-editor.org/rfc/rfc6298.html#section-5)). The response can then arrive later than on an ordinary connection.

### Virtual TCP policy

Create a fresh pair of ports for this example. The [settings](tcp_settings.jvav) apply to new connections on that stack. The system stack keeps its native transport.

```jvav
val recovery = tcp_recovery(congestion: tcp_congestion.cubic, rack: true, prr: true)
val policy = tcp_settings(timestamps: true, accurate_ecn: true, recovery: recovery)
val client = network_stack(a, tcp: policy)
val server = network_stack(b, tcp: policy)
val listener = server.tcp.listen(8080)
val socket = client.tcp.connect(server.address, listener.port)
val peer = listener.accept()
val negotiated = socket.statistics().extensions
```

- **Flow control.** Window scaling, SACK and ECN are on by default. Timestamps enable PAWS and echo-based round-trip samples. Use `mark_next(count)` to mark upcoming ECN-capable IP packets. AccECN records packet and byte feedback when negotiated. `ack_delay` defaults to zero and must be less than 500 ms. `no_delay` defaults to true. A positive receive buffer is at least one negotiated window unit. Set `user_timeout` to bound the wait for acknowledgement or a closed window to reopen. Keep-alive tolerates at least one lost reply. With `advertise_timeout` enabled, the effective idle period must exceed the current user timeout. Read back `keep_alive_idle` for the adjusted value in seconds.
- **Recovery.** NewReno is the default. [CUBIC and HyStart++](tcp/growth.jvav), [RACK and tail loss probes](tcp/rack.jvav), proportional rate reduction and IW10 are selectable independently. RACK needs SACK. `last_notice()` reports path MTU changes, delivery errors and timeouts. `wait_notice_async(after)` waits for a new report. `abort()` discards outstanding data. `write_urgent` keeps bytes in the ordinary stream and `urgent_bytes` measures the distance to the first non-urgent byte. Enable `eifel` to offer timestamps for detecting spurious retransmissions and `frto` to use forward recovery after a timeout. Read `statistics().extensions!!.spurious` for the detection counters.
- **Authentication.** With [TCP-AO](tcp/auth.jvav) each endpoint supplies `tcp_settings(authentication: tcp_authentication(secret, send_id: 1, receive_id: 2))` using the same `secret_bytes` and reciprocal IDs. Configure both ends with the same algorithm and option coverage. The default is AES-128-CMAC-96 with TCP options included. Another supported algorithm is HMAC-SHA-1-96. Chain additional keys with `next`. Use `select_key(id)` to choose an installed send key and `request_key(id)` to advertise a preferred receive key. Check `statistics().extensions` for the current identifiers, peer preferences and authentication drops. TCP-AO authenticates segments and leaves their contents visible.
- **Path MTU.** With `plpmtud: true`, a sender probes using queued stream bytes. `probe_base` selects an initial IP packet size in bytes. The defaults are 1024 for IPv4 and 1280 for IPv6. A small write can fit entirely below the probe size. Inspect `statistics().extensions!!.discovery` for the search bounds and pending probe.
- **Quick-Start.** Pass `quick_start: tcp_quick_start(request_kbps: 20480)` at one end and `quick_start: tcp_quick_start(limit_kbps: 10240)` at the other. These decimal kilobit rates govern the initial exchange on a direct link. A valid grant can increase the initial window and pace the first flight. Inspect `statistics().extensions!!.startup` for the grant and pacing counters.
- **Multipath.** Set `multipath: true` on both stacks. The nullable `statistics().multipath` reports negotiated paths, data counters and peer announcements. [MPTCP](tcp/multipath/paths.jvav) supports simultaneous active opens, Fast Open, urgent data, TCP-AO and data-level half-close. A peer declining MPTCP can use ordinary TCP.

### Two links to the same virtual host

Use `alongside` to give a second segment the same simulation clock. The links have separate frame queues, MTUs, latency and loss controls. `attach` returns a view for ordinary sockets on the new interface. An MPTCP connection can join a directly connected address on a second segment without a new listener or a second `accept()`.

```jvav
import std.network
import std.network.tcp
import std.utility

val (a, b) = virtual_ethernet.pair(mtu: 1500)
val (x, y) = virtual_ethernet.pair(mtu: 1280, alongside: a)
val policy = tcp_settings(multipath: true)
val client = network_stack(a, tcp: policy)
val server = network_stack(b, tcp: policy)
val auxiliary = client.attach(x)
val alternate = server.attach(y)
val listener = server.tcp.listen(8080)
val socket = client.tcp.connect(server.address, listener.port)
val peer = listener.accept()
val path = socket.add_path(ip_endpoint(alternate.address_v6, listener.port))
socket.set_backup(path, true)
socket.remove_path(0)
```

Path zero is the initial path. `set_backup` asks the peer to reserve a path. `remove_path` reschedules outstanding bytes and requires a surviving path. Use `advertise_address` and `withdraw_address` to exchange address IDs. The application decides which addresses to join.

### Encrypted virtual streams

For a fresh pair, supply the following policy to both endpoints. [TCP-ENO and tcpcrypt](tcp/tcpcrypt.jvav) negotiate the Curve25519 profile and support AES-128-GCM, AES-256-GCM and ChaCha20-Poly1305. TCP-ENO is off by default. When enabled, encryption is required unless the caller explicitly allows plaintext fallback during negotiation. A Fast Open prefix waits for negotiation and never travels in the SYN.

```jvav
val policy = tcp_settings(encryption: tcp_encryption(resume: true))
val client = network_stack(a, tcp: policy)
val server = network_stack(b, tcp: policy)
val listener = server.tcp.listen(8080)
val socket = client.tcp.connect(server.address, listener.port)
val peer = listener.accept()
val session = socket.statistics().extensions!!.encryption!!
val id = session.session_id
val requested = socket.rekey()
socket.forget_session()
```

Use a separate authentication mechanism to bind the session identifier to a peer identity. Keep HTTPS certificate checks in place. A key change is asynchronous and `rekey()` returns whether it was queued. Opting into resumption enables single-use cached secrets scoped to an address pair, service port and original role. Use `client.tcp.without_resumption()` to opt out for new calls, or `socket.forget_session()` to retire the associated local cache entry while preserving the current stream.

See the [RFC 9293 implementation checklist](TCP_CONFORMANCE.md) for the scope of the virtual stack, including conditional and optional behavior.

## One-shot requests

```jvav
import std.network
import std.concurrency.async

fun page(): string = https.get_string("example.com")
async fun page_async(): awaitable<string> = await https.get_string_async("example.com")
fun local_page(): http_response = http.get("localhost:8080/items?page=1")
```

Static request methods on `http` and `https` supply the scheme when you omit it. For example, `https.get("example.com")`, `https.get("//example.com")` and `https.get("https://example.com")` select the same URL. This also applies to uploads, downloads, asynchronous calls and the URL in a request passed to `http.send` or `https.send`. A conflicting scheme raises `network_error.invalid_url`. The default 8192-byte limit includes the supplied prefix. An absolute DNS name such as `example.com.` keeps its final dot in the URL authority and during resolution. TLS omits the dot from SNI and the name used for certificate verification.
Use an immutable `http_limits` value for outgoing requests. String calls on `http_client(limits: policy)` use the client's policy. A supplied URL or request keeps its own policy, including during asynchronous submission.

```jvav
val policy = http_limits(max_url_bytes: 16384, max_field_bytes: 12288, max_header_bytes: 98304, max_method_bytes: 80)
val target = https("example.com", limits: policy) { path("items") }
val request = http_request.create("GET", target)
request.add_header("X-Request-Id", "abc")
val reply = https.send(request)
```

The four defaults are 8192 bytes for the URL, 8192 per field name or value, 65536 for the custom header block including separators and line endings, and 64 for the method. HTTP/2 and HTTP/3 also apply the header budget to the uncompressed field list, including pseudo-fields and 32 bytes per field. The peer's advertised limit still applies. Response and listener limits are independent.


To build a URL from components, pass a host to the constructor as in `http("localhost", port: 8080)`. Use `url.parse(input)` for a complete URL. The same instance methods work on a constructed URL, a parsed URL or the result of appending path segments.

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

Pass a typed URL to `http_client` to apply a reusable policy to either scheme. The header receiver runs on the caller. TCP waits on socket events. QUIC waits for UDP readiness or a transport deadline and dispatches handlers on the calling scheduler. `http_client(timeout: 10.seconds)` limits the asynchronous wait only. The operation can still send the request after that wait expires. Avoid blindly retrying a request with side effects.

## HTTP/2 and HTTP/3

The desktop standard library includes Jvav implementations of HTTP/2, HPACK, HTTP/3, QPACK and QUIC v1. Rebuild the compiler after updating the standard library. Applications use the existing `import std.network` API without a separate transport library, environment variable or Go installation.

- On macOS, Linux and Windows, automatic HTTPS can use HTTP/3 on the first request, including `https.get("www.google.com")`. When opening a new connection without a cached alternative, the client looks up DNS HTTPS records (type 65) alongside the origin addresses. A compatible `h3` record or a cached Alt-Svc advertisement enables the same QUIC and TCP/TLS race. Only the winning connection sends the request. The original host authenticates the server even when DNS supplies a different endpoint. An unavailable record or network path can still yield HTTP/2 or HTTP/1.1. IP literals and localhost skip discovery.
- TCP offers `h2` and `http/1.1` via ALPN. A reusable client learns same-host HTTP/3 endpoints from an authenticated `Alt-Svc: h3=":port"` advertisement. Keep the same client for subsequent requests. The cache recognizes `ma`, `Age`, `clear` and HTTP/2 ALTSVC frames. Alternate requests preserve the origin authority, include `Alt-Used` and retire a misdirected alternative on 421. A connection failure before sending the request can fall back to TLS over TCP. Requests already sent on QUIC are never replayed over TCP.
- An HTTPS listener attempts to bind UDP on the same port as TCP. With UDP unavailable, HTTPS continues over TCP without advertising HTTP/3. Permit both transports through the firewall. Both protocols dispatch the same router and handler API.
- Plain HTTP defaults to HTTP/1.1. An explicit HTTP/2 request uses the cleartext connection preface (prior knowledge). A plain listener accepts either protocol. HTTP/1.1 Upgrade to h2c is unsupported.
- Both versions use the existing [Jvav TLS profile](tls/README.md). The default is X25519MLKEM768 with AES-128-GCM. An application can select another supported key exchange and cipher suite explicitly. QUIC also accepts AES-256-GCM, ChaCha20-Poly1305 and AES-128-CCM. Unsupported key shares, suites or certificates can prevent a handshake.

### Automatic HTTPS connection selection

Automatic selection reuses a suitable pooled connection first. With one address and no HTTP/3 endpoint, the client connects directly over TCP. Otherwise, each transport alternates IPv6 and IPv4 addresses in resolver order within each family. QUIC prefers the family that last succeeded on this network. The next address starts after 50 ms or sooner on failure, with at most two pending handshakes per transport. The first authenticated winner stops the other attempts.

When both transports are available, [`plan_https`](../detail/os/network/https_policy.jvav) computes the next start times from the following observations. The second transport starts immediately if the first runs out of candidates.

| Observations since the last QUIC success or reset | First start | Second start |
| --- | --- | --- |
| No qualifying failure, no RTT sample | QUIC | TCP after 250 ms |
| No qualifying failure, smoothed QUIC RTT available | QUIC | TCP after twice the RTT, rounded up to 30–250 ms |
| One qualifying failure | Both together | — |
| Two or more qualifying failures | TCP | QUIC after 50 ms |

A failure counts only when every QUIC candidate fails and TCP succeeds. Cancellation or failure of both transports leaves the priority unchanged. A QUIC success resets the count. Neither protocol enters a backoff period.

Automatic calls, including static methods, share a bounded history for up to 64 combinations of origin and HTTP/3 port. Entries age out after five minutes without a qualifying result. At checkout, observed interface or address changes invalidate prior timing history and automatic connections and advertisements for reuse. In-flight requests continue. Without system notifications, history still expires.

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


### Inspecting a connection decision

```jvav
val reply = https.get("example.com", trace: true)
val report = reply.trace!!
println(report.headers.milliseconds, " ms to headers")
for (event in report.events) println(event.host, " ", event.elapsed.milliseconds)
```

The collected `get` and `send` operations and their async versions accept `trace: true` on `http`, `https` and `http_client`. Tracing defaults to off and allocates no recorder or event list then. The trace names the selected protocol and whether the request reused a connection or joined an ongoing dial. Events report the transport, host, port, elapsed time and outcome in observation order. They contain no headers or body.

`headers` and `total` measure time since submission to final response headers and completion. DNS, TCP connect and handshake durations are independent and nullable. QUIC includes transport setup in its handshake. Plain HTTP and forced TCP modes include host lookup in connect. Failures still throw and produce no response.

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

Use `ipv6` with eight numeric groups or `ip_address.parse(text)` for numeric input. `host_name(text)` opts into DNS. For link-local IPv6, use a zone such as `fe80::1%4` or `fe80::1%en0`. The numeric `scope_id` stays with the address when passed to TCP and UDP. It is separate from the packed bytes and from socket binding via `via`. An endpoint with port zero can be used for binding. Import `std.network.udp` for `udp_socket.bind(endpoint)` and `socket.send_to(endpoint, data)`.

The scheduler waits for socket readiness with kqueue on macOS and epoll on Linux. On Windows, Winsock events and overlapped transfers report completion through registered waits into the scheduler's IOCP. A numeric address avoids name resolution. For a hostname, only the system resolver runs on a blocking worker. Certificate file loading and protocol processing still run on the calling thread.

Use one event thread to start I/O and close handles. Each socket allows one pending read and one pending write. A listener allows one pending accept. Keep the corresponding buffer range exclusively available until completion. Do not mix synchronous access to the same direction with a pending operation. Await outstanding I/O before calling `close()`. A close while an operation is pending reports failure. The last reference releases the handle. Closing a listener leaves established connections open.

```jvav
val buffer = byte[](4096)
val pending = peer.read_async(buffer)
await client.write_async("hello")
val count = await pending
```

A nonempty read can finish with fewer bytes than requested. A zero result on that read indicates EOF. For a fixed-size message use `await peer.read_exactly_async(buffer)`. If a `wait_for` deadline expires, the original task still owns the pending read and can be awaited again.

### Choosing addresses and limiting waits

The first TCP attempt follows resolver order. When both families are available, subsequent attempts alternate IPv6 and IPv4 in order within each family. A pending connect gives the next address a turn after 50 ms. Failure advances the queue immediately. At most two attempts overlap. A fixed local port serializes binds. A synchronous untimed call inside an active scheduler uses the blocking path. Use the asynchronous API in handlers.

```jvav
val cancel = cancellation_source()
val opening = tcp.connect_async(host_name("example.com"), 443, timeout: seconds(3), stop: cancel.token)
val peer = await opening
val limit = instant.now() + seconds(2)
val part = await peer.read_some_async(buffer, deadline: limit, stop: cancel.token)
```

Import `std.concurrency.async`, `std.time`, `std.io`, `std.network` and `std.network.tcp`. Connect timeouts include DNS and all attempts. Cancelling one caller leaves any shared resolver job running. A timed blocking connect requires a thread that can drive the event loop. For `read_some_async` and `write_some_async`, pass either a relative `timeout` or an absolute monotonic `deadline` with an optional `stop` token. An empty range succeeds immediately. Timeout and cancellation raise `async_error.timeout` and `async_error.cancelled` only before any bytes transfer. The buffer and direction are available again on return. Resume short transfers from the reported byte count. On Windows avoid synchronous transfers on the same socket during a limited operation.

### TCP counters and transfers

`peer.statistics()` reads a snapshot from the kernel or the selected virtual stack. RTT and its variation are durations. MSS and congestion window use bytes. Retransmitted segments and retransmitted bytes are separate counters. Delivery rate is in bytes per second. Unavailable fields are null. Enable probes with `keep_alive`. The properties `keep_alive_idle` and `keep_alive_interval` take positive whole seconds as durations and `keep_alive_count` takes a positive integer.

On the host stack, use `tcp.listen(endpoint, fast_open: true)` to opt into TCP Fast Open. Only submit replay-safe data to `tcp_connect_fast_open(endpoint, initial)`. The host decides whether to send it during the handshake. Check `result.socket.error` and resume at `result.bytes` on success. This count indicates acceptance by the socket, not delivery to the peer. The library never retries this operation.

`read_vectored(first.writable, second.writable)` and `write_vectored(header.bytes, body.bytes)` transfer a prefix of up to 16 nonempty spans and 2,147,483,647 bytes per call. Use disjoint writable ranges. The returned `tcp_transfer.bytes` counts bytes across all spans even on error. A short transfer may stop inside a span.

`peer.send_file(source, offset: 0, count: n)` accepts a path or an existing `std.io.filesystem.mapped_file`. Omit the count to send through EOF. Keep the file size stable. A supplied mapping includes private changes. Resume failures at the original offset plus the reported byte count. The macOS path overload uses sendfile. Linux and Windows use on-demand file mapping with ordinary socket writes.

## Host network state

On macOS, Linux and Windows, import `std.network` to read local network state. A route lookup asks the host to choose a path for a numeric address, including its IPv6 zone. A missing route returns null. A failed host query raises `network_error.interface_query_failed`.

```jvav
import std.network

fun outbound_speed(peer: ip_address): uint64? {
    val route = network_route.resolve(peer) ?: return null
    return route.nic.speed
}
```

`network_route.routes()` lists forwarding entries in host order. A direct path can have a null gateway. Each interface's `gateways` property reads the next hops of its current default routes. `network_neighbor.neighbors()` reads the existing ARP and IPv6 neighbor cache without probing any address.

Use `nic.statistics()` to sample cumulative byte, packet, error and drop counters in both directions. A counter can decrease after a reset. `receive_speed` and `send_speed` are link rates in bits per second or null if unavailable. `nic.speed` reads the outbound rate. Query a fresh interface after removal because the host can reuse indices.

Each `network_interface` snapshot exposes `kind`, `native_type`, `state`, `carrier`, `duplex` and administrative flags where reported. `assignments` follows `addresses` in the same order and adds prefix length, netmask, broadcast and point-to-point peer when known. `receive_speed` and `send_speed` read current statistics in bits per second.

`network_change.watch()` subscribes to interface and address changes. Call `watcher.wait(timeout_ms: 1000)` to wait up to one second for a batch. Zero polls, a negative value waits indefinitely and an empty batch means timeout. Compare `before` and `after` on each change. One is null on addition or removal. Changes to the link can produce `link_changed`. Address changes include prefix changes. Notifications can coalesce between snapshots. Use one waiter per watcher and release the last reference to unsubscribe.

`dns_configuration.current()` reads the default resolver on macOS, `/etc/resolv.conf` on Linux or active adapter settings on Windows. Servers can be local stubs. Per-domain policies may be absent. `network_connectivity.current()` distinguishes `offline`, `local_only`, `routed` and `unknown` using active, addressed, non-loopback interfaces and their default routes. It does not probe Internet reachability.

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
| `ttl` | IPv4 unicast TTL from 1 through 255. IPv6 unicast hop limit from 0 through 255, or -1 to request the system default. |
| `broadcast` | Permit IPv4 UDP broadcast. Use `ipv4.broadcast()` for the limited broadcast destination. |
| `multicast_ttl` | Separate UDP multicast limit from 0 through 255. Zero keeps traffic local to the host. Assign -1 for IPv6 to restore the default hop limit. |
| `multicast_interface` | Outgoing multicast interface. Null requests the bound interface or system default. |
| `multicast_address` | Specific outgoing IPv4 multicast address. Null restores the bound interface or system default. |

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

The group must match the socket family. Omit `via` to use the interface requested at bind time, or the system default if none was requested. An explicit interface cannot override a conflicting binding. With `via`, IPv4 uses the first nonzero IPv4 address from the snapshot. For a specific IPv4 address use `socket.join_group(group, local: address)` and `socket.leave_group(group, local: address)`. Select outgoing traffic separately with `socket.multicast_address = address`. IPv6 uses the interface index, which must agree with any explicit group zone. Reuse the same snapshot when leaving. Closing the socket releases its memberships. Use `socket.multicast_interface = nic` for outgoing multicast, or assign null to restore the bound interface or system default.

### UDP batches and receive metadata

Import `std.network.udp` and `std.collections`. Pass a `vector<udp_packet>` to `send_batch`. Each packet carries an endpoint and a byte array. Retry only the suffix after `result.count` completed entries. Pass distinct writable arrays in a `vector<byte[]>` to `receive_batch`. A nonempty call waits for one datagram then drains available packets. Each entry of `result.datagrams` describes the data copied to the corresponding buffer. A zero-length datagram occupies a slot. Both operations preserve progress on error. Linux uses native batch I/O. macOS and Windows submit individual operations in order.

`segment_size` sets the UDP payload bytes per segment on supported Linux and Windows sockets. Zero disables segmentation. Unsupported settings throw. Before receiving, use `enable_timestamps()` or `enable_drop_count()`. A false return indicates unavailable or refused support. Single and batch receives expose nullable `timestamp` (macOS and Linux wall time), `timestamp_ticks` (Windows native clock) and `dropped_packets` (Linux cumulative wrapping 32-bit count).

## Advanced IPv6 sockets

[Reported packet information and options in RFC 3542](https://www.rfc-editor.org/rfc/rfc3542.html) use the socket's existing lifetime. Import `std.network` for controls, `std.network.udp` for UDP, `std.network.raw` for IP sockets and extension helpers, and `std.network.ip6` for wire layouts, protocol numbers and masks.

Use `set_ipv6` to change a socket default. On a UDP or raw socket, pass `ipv6_controls` to `send_to` to override individual defaults for one message. After `connect(peer)`, use `send(data, controls)` and read `path_mtu` in bytes. TCP connections and listeners use persistent options only.

```jvav
import std.network
import std.network.udp
import std.memory.buffer

fun local_message(): ipv6_message {
    val local = ip_address.parse("::1")
    val receiver = udp_socket.bind(local, 0)
    val sender = udp_socket.bind(local, 0)
    if (receiver.error != 0 || sender.error != 0) throw network_error.socket_open_failed
    receiver.receive_ipv6(ipv6_field.packet_info)
    receiver.receive_ipv6(ipv6_field.hop_limit)
    val controls = ipv6_controls()
    controls.add(ipv6_control.integer(ipv6_field.hop_limit, 23))
    val payload = byte[](0)
    if (sender.send_to(ip_endpoint(local, receiver.port), payload.bytes, controls) != 0) throw network_error.write_failed
    if (!receiver.readable(1000)) throw network_error.read_failed
    return receiver.receive_message_from()
}
```

Call `message.controls.find(ipv6_field.packet_info)` and check for null before `as_packet_info()`. On receive, the address is the destination and the index identifies the incoming interface. On send, `ipv6_control.packet_info(address, interface_index)` requests a source and outgoing interface. The one-argument form uses the address zone. An unspecified address and index zero restore host selection. The kernel checks address ownership under [section 6.2](https://www.rfc-editor.org/rfc/rfc3542.html#section-6.2). Jvav does not enumerate adapters to enforce another policy.

| Field | Value and use |
| --- | --- |
| `hop_limit` | Per-message integer from −1 through 255. −1 requests the default. Use the socket's unicast or multicast setting for persistent limits. |
| `traffic_class` | Integer from −1 through 255. −1 restores the host default. |
| `next_hop` | `ipv6_control.next_hop(address)` carries a scoped next hop. Empty data clears it. |
| `hop_options`, `route_destination_options`, `routing_header`, `destination_options` | Complete extension header bytes. Empty data clears or suppresses the corresponding header. The first destination option position precedes a routing header and only applies with one present. |
| `minimum_mtu` | −1 follows the unicast/multicast default, 0 requests discovery and 1 requests the minimum MTU. |
| `dont_fragment` | Integer boolean controlling fragmentation. |
| `path_mtu` | Enable notifications with `receive_ipv6`. Read `as_endpoint()` and `as_mtu()` on the returned record. Check for notifications even when the payload is empty. |

A message owns the payload and control bytes. The default capacities are 65535 and 16384 bytes respectively. Supply larger or smaller sizes to `receive_message_from` as needed. Check `truncated` and `control_truncated` independently. Use `size()` and `at(i)` for repeated fields in delivery order. Unknown records retain their native level, type and bytes. The host handles IPv4-mapped addresses. A disabled receive switch does not remove metadata from packets already queued.

`cmsg_len`, `cmsg_space`, `cmsg_nxthdr` and `controls.encode()` operate on native ancillary storage. The first length excludes trailing padding. Start with `cmsg_nxthdr(bytes)` and pass the returned record as the next call's second argument. The `inet6_opt_*` functions instead operate on network-order extension headers. Start with an empty span to size the buffer, repeat with allocated storage and write each value at the returned offset minus its length. Iterate from offset zero with `inet6_opt_next` or `inet6_opt_find`. Both skip padding. The `inet6_rth_*` helpers cover the historical type 0 layout in memory, including overlapping reversal. [RFC 5095](https://www.rfc-editor.org/rfc/rfc5095.html) deprecated that routing type. The socket layer passes extension bytes to the host without a routing-type allowlist.

On ICMPv6 sockets the host supplies the checksum. Other raw IPv6 protocols can request a checksum at an even byte offset or disable it with −1. The `icmp_filter` property copies its filter on assignment and returns a snapshot on read. `icmp6_filter()` passes every type initially. Change the snapshot with `block`, `allow`, `block_all` or `pass_all` and assign it back.

### Host differences

The API uses the target socket ABI. An absent native mapping raises `network_error.protocol_not_supported`. An option rejected by the host raises `network_error.socket_option_failed`. UDP sends return native status, while raw sends throw on a write failure. The library does not emulate a per-message option by changing shared socket state.

- macOS uses the RFC 3542 option numbers. Complete IPv6 header injection via `send_packet` is separate from this API.
- Linux uses its own control alignment and ICMPv6 filter polarity. The Linux UAPI does not enable `IPV6_USE_MIN_MTU`.
- Windows uses `WSASendMsg` and provider-specific `WSARecvMsg`. `IPV6_MTU` supplies a connected path MTU. Packet information and hop limit use receive switches and per-message controls. The current Winsock bindings lack distinct mappings for a sticky source address, next hop, destination options, minimum MTU, path MTU notifications, hop-by-hop reception and the kernel ICMPv6 filter.
- Section 14 describes legacy system library entry points. Linux exposes `rresvport_af`, `rcmd_af` and `rexec_af` in `std.system.posix.netdb`. macOS exposes the first two in `std.system.posix.unistd`. No replacement remote-command protocol is supplied for missing host APIs.

## Link addresses and packet bytes

`network_interface.mac_address` still returns bytes of the original width. `ethernet_address` returns a `mac_address` only for six-octet addresses. `mac_address.parse("02:00:00:00:00:01")` also accepts consistent hyphens and uppercase digits. Invalid text throws `network_error.invalid_mac_address`.

The codecs in `std.network.raw` work on bytes in memory. `ethernet_frame.decode` expects Ethernet II or IEEE 802.3 without a preamble or FCS. Read the outer word as `type_or_length` (also exposed as `ether_type`). Values 0–1500 specify a byte count. The decoder splits off any trailing `padding`. Values 1536–65535 identify an EtherType, so any padding remains part of the payload. Values 1501–1535 and truncated data fail to decode. `icmpv4_message.decode` expects just the ICMPv4 message, verifies the checksum and preserves the type-specific fields in the body. Each decoder copies the payload and returns null on invalid framing. `encode()` returns a new byte array. These operations do not open a device or transmit packets.

Use `ethernet_frame.ieee8023` to derive the length from the payload. The length includes LLC and SNAP headers and excludes padding. Pass the payload of a decoded length frame directly to `llc_pdu.decode` or `snap_packet.decode`. The SNAP codec includes the LLC prefix. For a stack of tags, `tagged` adds one outer tag and `untagged` removes one.

```jvav
import std.network
import std.network.raw
import std.memory.buffer

fun wrap(destination: mac_address, source: mac_address, data: byte[]): ethernet_frame {
    val snap = snap_packet(0, 0x88b5, data)
    val frame = ethernet_frame.ieee8023(destination, source, snap.encode())
    return frame.tagged(23).tagged(42, tpid: 0x88a8)
}
```

## Transport and control messages in memory

On desktop targets, `std.network.raw` decodes a transport message from its first byte after the IP headers. Supply the IP source and final destination for pseudo-header checksums. A malformed message or bad checksum returns null. Decoded payloads own their bytes.

```jvav
import std.network
import std.network.raw

fun read_tcp(packet: ipv4_packet): tcp_segment? {
    if (packet.protocol != 6 || (packet.flags_offset & 0x3fff) != 0) return null
    return tcp_segment.decode(packet.payload.bytes, packet.source, packet.destination)
}
```

* `tcp_segment` keeps options as bytes and pads them to a four-byte boundary when encoding. `tcp_option.parse(segment.options.bytes)` reads through End, preserves unknown kinds and throws `network_error.protocol_error` for invalid lengths.
* `udp_header.decode` needs only the eight-byte header. Use `udp_header.datagram` and `udp_header.valid` to construct and check an entire datagram. Only IPv4 permits an omitted checksum here.
* `icmpv6_message` preserves the body following the checksum. `ndp_message` separates fixed fields from options for types 133–137. `igmp_message` checks version 3 query and report lengths. `gre_packet` supports version zero with optional checksum, key and sequence number.

Use one `ip_reassembler` per in-flight datagram. `push` accepts IPv4 or IPv6 fragments in any order, returns null while incomplete and returns the reconstructed packet on completion. The 60-second deadline starts on arrival of the first fragment. The next fragment that needs the slot expires stale state. Overlaps and inconsistent final lengths discard the assembly and raise `network_error.protocol_error`. A different datagram raises the same error while preserving the current assembly. Call `reset()` to discard it explicitly. Unfragmented packets and IPv6 atomic fragments leave pending state alone.

## Sending Ethernet frames and IP payloads

On desktop targets, choose the layer that owns the header. The Ethernet sender takes a complete frame without preamble or FCS. For IP, `send_to` takes the destination and the bytes following the host-supplied IP header. The static `raw_ip_socket.send_packet` takes a complete IP packet. The host selects the route, constrained by `via` when specified.

```jvav
import std.network
import std.network.raw
import std.memory.buffer

fun send_frame(nic: network_interface, destination: mac_address, payload: byte[]) {
    val link = raw_ethernet_socket.open(nic)
    val frame = ethernet_frame(destination, link.source, 0x88b5, payload)
    link.send(frame)
}

fun send_message(nic: network_interface, destination: ip_address, message: icmpv4_message) {
    val ip = raw_ip_socket.open(ip_protocol.icmp, via: nic)
    val payload = message.encode()
    ip.send_to(destination, payload.bytes)
}
```

Both senders release their resources automatically when the last reference goes away. An optional `close()` affects every alias and returns zero on success. A successful send means local acceptance only. A failed send throws. Neither operation waits for a reply.

On macOS, BPF sends the complete Ethernet header even when the interface has no IPv4 protocol attached. To inspect a failed system write, keep the exception binding. A short write without a system error has code zero and a static explanation. POSIX resolver errors use the `getaddrinfo` domain. Npcap send and receive failures use `Npcap`. Read either signed status with `e.code as int`. An Npcap open failure that provides only a temporary text buffer has no numeric cause.

```jvav
try {
    socket.send(frame)
} catch (e) {
    if (e != network_error.write_failed) throw e
    println(e.name, " ", e.domain, " ", e.code, " ", e.message)
}
```

Ethernet requires a nonzero interface index, a six-byte address and a backend that exposes Ethernet frames on that interface. The snapshot's `is_loopback` and `is_up` flags do not decide whether the device can open. `link.source` records the interface address for constructing frames. Both `send(frame)` and `send_frame(frame)` pass the frame's source address to the host without comparing it with that interface address. Acceptance and any source address rewriting follow host, driver and device rules. Linux uses packet sockets, macOS uses BPF, and Windows loads an existing Npcap installation only when opening an Ethernet socket. Missing Npcap raises `network_error.driver_unavailable`.

For IP, `ip_protocol.icmp` selects IPv4 and `ip_protocol.icmpv6` selects IPv6. The numeric overload passes 0 through 255 unchanged to the host for IPv4 (the default) or IPv6 (`ipv6: true`). Values outside that range throw `network_error.protocol_not_supported`. The host decides how to interpret each number, including 0 and 255, and whether to allow it for the selected family. macOS uses its restricted ICMPv4 datagram socket for requests such as echo. This socket adds no UDP header.

On macOS, Linux and Windows, `raw_ip_socket.send_to` passes the destination's IPv6 `scope_id` to the host for that datagram. The socket's `via` binding stays in effect. Where complete IPv6 sends are supported, `send_packet(ipv6_packet)` also carries the destination zone separately. Encoded packet bytes contain no zone index. Decoding them yields unscoped addresses.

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

`raw_ethernet_socket.open(nic)` is send-only. Select an outer EtherType with `receive_type`, untagged length frames with `receive_ieee8023: true`, or both. For VLAN and QinQ use the outer tag type. The default destination is the local unicast address. Add `broadcast: true` or `multicast: true` independently to include broadcast or other group destinations delivered by the host. These flags require a receive selection. They do not join a multicast group or enable promiscuous mode.

`receive()` blocks for a complete matching frame. The same type and destination checks apply to local and remote senders. A host may deliver a copy of an outgoing frame. Sending a frame to the interface's own MAC does not guarantee a copy, and receiving one does not confirm a round trip over the wire. A driver may remove tags or padding. Linux restores the outer VLAN tag when the kernel supplies its metadata. The original `send_frame()` and `receive_frame()` names remain available.

```jvav
import std.network
import std.network.raw
import std.memory.buffer

fun next_tag(nic: network_interface): vlan_tag? {
    val link = raw_ethernet_socket.open(nic, receive_type: 0x8100)
    val frame = link.receive()
    return vlan_tag.decode(frame.payload.bytes)
}

fun next_message(ip: raw_ip_socket): ip_datagram? {
    if (!ip.readable(1000)) return null
    return ip.receive_from()
}
```

The timeout is in milliseconds. Serialize reads and close operations. Each IP result owns its source address and payload. The host chooses which messages are delivered. Match a reply to the request in your protocol. For IPv4 the adapter removes the native header including options. IPv6 sockets supply the upper-layer payload directly. The returned `source.scope_id` preserves the IPv6 zone reported by the host, or zero when unspecified.

| In-memory codec | Input and result |
| --- | --- |
| `llc_pdu` | DSAP, SSAP, one control byte for U frames or two for I and S frames, and payload |
| `snap_packet` | LLC prefix AA AA 03, 24-bit OUI, 16-bit protocol ID and payload |
| `vlan_tag` | One tag following the outer EtherType, including priority, drop eligibility, VLAN ID 0–4094, inner Type/Length field, payload and any length-delimited padding |
| `arp_packet` | Ethernet/IPv4 request or reply, ignoring trailing padding |
| `ipv4_packet` | Header with checksum and up to 40 bytes of padded options, followed by payload |
| `ipv6_packet` | Base header and payload, including any extension headers, without jumbograms |

The IP codecs operate on complete wire packets. Pass only the upper-layer bytes to `raw_ip_socket.send_to`. The codecs do not reassemble fragments.

## QUIC streams without HTTP

```jvav
val connection = await quic.connect_async("example.com", 443, "echo/1")
connection.max_local_streams = 200
val stream = connection.open_stream()
stream.write_all(data)
stream.shutdown_write()
val count = await stream.read_some_async(buffer)
```

Each connection allows 100 live locally opened streams by default. A lower limit preserves live streams. Zero pauses new opens. The peer must also grant stream credit.

Use the same application protocol identifier with `quic.listen(address, port, identity, "echo/1")`. Await `listener.accept_async()`, then `connection.accept_stream_async()`. Clients use the first resolved address and authenticate the original host. Both peers must agree on the ALPN identifier. These connections carry application bytes directly without HTTP framing or early data.

Either side can call `open_stream()` for a bidirectional stream or `open_unidirectional_stream()` for a send-only stream. The peer accepts the latter with `accept_unidirectional_stream()`. The two kinds have separate credits. Check `can_read` and `can_write` for the direction of a handle. The transport’s `path` includes both endpoints. A native wildcard socket may lack the actual local destination. Its first write or FIN announces it to the peer. A write copies the data into the send queue. `shutdown_write()` queues FIN and `finish_async()` waits for acknowledgment. A nonempty read returning zero signals FIN. Use one reader and writer per stream. Closing the listener ends all connections sharing its UDP socket. Use asynchronous methods inside the event loop.

The transport selects the earliest deadline for loss recovery, pacing, path validation, idle expiry or shutdown. A datagram or application activity can wake it earlier. An empty listener waits for incoming traffic or shutdown.

## Experimental QUIC datagrams

The low-level `quic_connection` constructor accepts `datagrams: true` before the handshake. The [RFC 9221](https://www.rfc-editor.org/rfc/rfc9221.html) extension defaults to off. It applies to the transport only. HTTP/3 still uses its existing stream mapping.

After negotiation, `send_datagram(bytes)` queues one message for `flush()`. It returns false before the handshake finishes, without peer support, or when the output queue has 64 pending frames. The payload limit is 1156 bytes and the encoded frame must fit the advertised peer limit. Oversize messages throw `network_error.limit_exceeded`. The transport accounts for congestion but never retransmits a lost datagram. Drive packet processing as usual and poll `receive_datagram()` for a message or null. At most 64 incoming messages are queued. No early datagrams are accepted.

## Blocking application clients

Each client owns its connection resources. Serialize operations and use the protocol shutdown method when the peer should receive a final command.

| Import | Operation | Scope |
| --- | --- | --- |
| `std.network.mqtt` | `mqtt_client.connect(host, client_id)`, `subscribe(filter)`, `publish(topic, bytes)`, `receive()`, `disconnect()` | MQTT 3.1.1 clean session, QoS 0, no authentication or keepalive, 8 MiB default remaining-length limit. Implicit TLS on port 8883 by default. |
| `std.network.ftp` | `ftp_client.connect(host)`, `download(path)`, `quit()` | Anonymous plaintext FTP on port 21. Binary transfers with EPSV to the control peer only. Default download limit 8 MiB. |
| `std.network.smtp` | `smtp_client.connect(host, client_name)`, `send(sender, recipient, message)`, `quit()` | Implicit TLS on port 465 by default. Requires a relay that accepts unauthenticated mail. Supply headers and body as a complete 7-bit message, at most 8 MiB and 998 bytes per line. |
| `std.network.grpc` | `grpc_client().unary(target, bytes)` | [Unary gRPC over HTTP/2](https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md). Use a full `http_url` with the method path and supply serialized protobuf bytes. No compression, streaming or stub generation. |

Use `mqtt_client.connect(host, id, limits: mqtt_limits(max_message_bytes: 16777216, max_pending_messages: 128, max_pending_bytes: 33554432))` to adjust the packet and queue budgets. The defaults are 8 MiB per incoming packet or outgoing publication and 64 publications totaling at most 8 MiB while waiting for SUBACK. Byte counts use MQTT Remaining Length. Zero in either queue budget disables queuing. An incoming excess closes the connection. An oversized publication fails before transmission.

Pass an empty MQTT client ID to request a broker-assigned identifier for the clean session. A broker refusal raises `network_error.connect_failed`.

For plaintext MQTT and SMTP explicitly set both `port` and `secure: false`. No STARTTLS upgrade is attempted. Reconnect after a failed FTP transfer or SMTP transaction. Do not automatically repeat a submission after a lost final reply, since the relay might already have accepted it.

The gRPC client accepts `application/grpc` and `application/grpc+proto` case-insensitively with optional media type parameters. Other gRPC encoding suffixes raise `protocol_not_supported`. Malformed fields and unrelated types raise `invalid_response`.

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

Plain requests use TCP directly and require no CA file. String overloads and `send(request)` on `http_client` continue to require absolute HTTPS URLs. Use `http.send(request, max_response_bytes: 1048576)` to control a plain response limit.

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

On macOS, Linux and Windows, asynchronous HTTP/3 reads wake when a datagram arrives or a transport deadline expires. Streams on the same UDP socket share a readiness notification. A listener with no peers or retained close packets can sleep until input or shutdown. A failed readiness registration reports a read error. With connection reuse disabled, the client signals QUIC closure after the final response or when the application closes its body stream.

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

`dns.get_host_addresses(host)` uses the system resolver and returns all IPv4 and IPv6 results in resolver order. A terminal dot in `example.com.` suppresses DNS search suffixes. Both system and direct lookups accept the dot. System lookups report `name_not_found` for an absent name or empty address list, `dns_temporary_failure` for retryable failures, `dns_timeout` for explicit timeouts and `dns_failed` for other errors. Read `count` and call `try addresses.at(i)` for an address. For host names, asynchronous TCP and automatic HTTPS share outstanding lookups for the same name on the same event loop. The system resolver supplies no portable TTL, so completed results are not cached here.

`dns.lookup` sends a classic DNS query to a numeric server, defaulting to an A query on port 53. The result has `addresses` and `ttl_seconds`. The UDP operation timeout defaults to 3000 ms. Truncated replies are retried over blocking TCP. There is no DNSSEC validation. See the [wire APIs](tls/README.md#dns) for custom transports.

### DNS packets and resolver clients

`dns.query("example.com", dns_record.https)` asks configured DNS servers in order. Supply a numeric server to choose one explicitly. A truncated UDP response triggers a TCP retry. The UDP timeout excludes that retry. `dns_packet.query` encodes one question, `parse` decodes a packet, and `answer` additionally checks the question, transaction ID and response status. `encode()` writes all four sections without name compression. Unknown record data must be free of compression pointers.

| Record | Decoded field |
| --- | --- |
| A, AAAA | `address` |
| CNAME, NS, PTR, DNAME | `target` |
| HINFO, RP, NAPTR, URI | `hinfo`, `rp`, `naptr`, `uri` respectively |
| MX, SRV, SOA, CAA | `mx`, `srv`, `soa`, `caa` respectively |
| TXT, SPF, AVC, RESINFO | `txt` as binary chunks |
| HTTPS, SVCB | `binding` |
| Other and unknown types | `type_code` and raw `data` |

Use `dns_record.type_code` on a record kind to get its wire number. A packet can contain a known kind without a dedicated decoder. Its bytes are preserved. The `kind` property is null for unrecognized type numbers.

```jvav
val resolver = dns_client.over_https("https://resolver.example/dns-query", cache_capacity: 64)
val reply = await resolver.query_async("example.com", dns_record.aaaa)
```

Choose `over_udp` for a numeric resolver, `over_tls` for authenticated DNS over TLS (default port 853) or `over_https` for a DNS message POST to an absolute HTTPS URL. Encrypted transports can use the system resolver to locate the resolver host. They never fall back to plaintext DNS for the requested question. Use one client per event loop. Identical pending questions share one exchange. Each caller receives independently decoded records. A positive `cache_capacity` bounds the FIFO cache in questions. The default is zero. Empty answers, failures and expired records are never cached. Remaining TTL and HTTP freshness limit reuse. Use `clear_cache()` to drop stored answers.

## Local communication

`pipe()` provides an anonymous blocking stream with `reader` and `writer`. `socket_pair()` provides two full-duplex endpoints, `first` and `second`. Each endpoint closes on final release. A paired socket can signal EOF with `shutdown_write()` and keep reading.

Use `local.listen(name)` and `local.connect(name)` for unrelated processes. On macOS and Linux supply a Unix-domain socket path in a trusted directory. Binding preserves existing paths. On Windows supply a local named pipe name without the system prefix. The Windows-only `named_pipe` also exposes these operations. Accept one connection at a time. `accept_async()` runs on a worker. Timing out a wait leaves the accept pending. Accepted sockets outlive the listener. Serialize operations on an endpoint. `peer_credentials()` reports available process, user and group IDs. Missing IDs are null.

For shared bytes import `std.memory.mapping`. Keep the owner of `shared_memory.create(name, size)` alive until peers call `shared_memory.open(name, size)`. For an existing regular file use `file_view.open(path, mapping_access.read_write)` and call `flush()` to observe writeback errors. Read-only access is the default. A copy-on-write mapping keeps modifications private. Keep an owning reference while using any span and never resize a mapped file during use.

Coordinate processes with `named_mutex(name)` from `std.concurrency.sync`. Names are nonempty and limited to 110 bytes by default. Use `named_mutex(name, max_name_bytes: 1024)` for longer names. Short names keep their original identity. Longer names use a separate SHA-256 digest namespace. Keep the guard returned by `lock()` on its acquiring thread. Avoid recursive acquisition or suspension. `try_lock(timeout)` returns null on contention or timeout. On Windows check `guard.abandoned` and repair shared data as needed. The POSIX implementation uses a private persistent lock file in the shared temporary directory and cannot report abandonment.

## Failures and verification

Catch specific `network_error` values such as `invalid_url`, `identity_mismatch`, `unknown_authority`, `unexpected_eof` and `limit_exceeded`. Filesystem errors propagate from CA and key loading. Invalid UTF-8 throws `crypto_error.invalid_utf8` from `std.cryptography`.

Run the [loopback tests](../../mamba/tests/tls/easy/verify.py) on macOS or Linux with Python 3 and a local OpenSSL that supports X25519MLKEM768. The tests create temporary credentials and do not install trust anchors.

```sh
python3 -B src/mamba/tests/tls/easy/verify.py build/mamba -O2 --openssl /path/to/openssl
```
