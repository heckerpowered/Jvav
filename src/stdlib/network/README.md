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

### Reusing HTTP/2 and HTTP/3 connections

Requests to one origin can share a connection on the calling scheduler. HTTP/2 waits for the peer's concurrent stream limit before opening a stream. HTTP/3 requests can share the handshake and wait for QUIC stream credit. The scheduler continues to process control frames while a pooled connection is idle. Calling `close_idle_connections()` sends GOAWAY on idle HTTP/2 and HTTP/3 sessions on that scheduler. A later HTTP/3 connection can still resume with a matching, unexpired session ticket. Changing the origin, alternate port or TLS policy prevents that ticket from being reused. A TLS HelloRetryRequest rules out early data for the current handshake. After requesting a different key share, a Jvav server issues a ticket for 1-RTT resumption only. QUIC Retry validates the network path and is separate from a TLS HelloRetryRequest.

Call `await client.migrate_http3_async(target, address)` with a new local IP address to probe another path for an existing connection. The address family must match. Migration requires a confirmed handshake, a spare connection ID and permission from the peer. A false result means that the new path was not selected. A server can also advertise a preferred port on the connected IP. The client validates that path before switching and keeps the original authority. On supported platforms the UDP receiver reports ECN counts in acknowledgments. QUIC tests ECT(0) on each path and stops marking when feedback is missing or inconsistent. Larger transfers use padded PING probes before increasing the UDP payload above 1200 bytes.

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

Each client manages separate HTTP/1.1, HTTP/2 and HTTP/3 caches. The default entry limit is eight per cache. The client checks expiration before reuse. While the scheduler runs, an HTTP/3 task also services acknowledgments, loss recovery and idle expiry. HTTP/1.1 has no background timer. Set `max_idle_connections` to zero or `idle_timeout` to a nonpositive duration to disable reuse. The separate `timeout` limits asynchronous waits. Calling `close_idle_connections()` closes the current idle set. Active requests can finish and return connections afterwards.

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
