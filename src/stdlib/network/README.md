# HTTP, HTTPS, TLS and DNS

Use `import std.network` on hosted native targets. The HTTPS client resolves the host, connects, checks the certificate chain and service identity, transfers the request and closes the connection. Use a server that supports the [TLS profile](tls/README.md). This implementation is experimental.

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
| `get_bytes()` | `get_bytes_async()` | Body bytes |
| `get_json()`, `get_json<T>()` | `get_json_async()`, `get_json_async<T>()` | JSON tree or decoded value |
| `post(body)` | `post_async(body)` | Full response |
| `post_string(body)` | `post_string_async(body)` | UTF-8 string |

The body-only operations throw `network_error.http_status` outside 200–299 before decoding the body. Call `get` or `post` to inspect a failed response.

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

Pass a typed URL to `http_client` to apply a reusable policy to either scheme. The header receiver runs on the caller. The asynchronous methods suspend on the same socket events as TCP and TLS. `http_client(timeout: 10.seconds)` limits the asynchronous wait only. The operation can still send the request after that wait expires. Avoid blindly retrying a request with side effects.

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

Both listeners bind IPv4 loopback by default. Pass a numeric `address` to select an interface. Port zero selects an available port, exposed as `server.port`. For HTTPS load an identity with `tls_server.from_ed25519_files("leaf.pem", "seed.bin")` and substitute `https.listen(port: 8443, identity: identity)`. The listener uses the same [TLS profile](tls/README.md) as the other server APIs.

Register `get`, `post`, `put`, `patch` and `delete` once. An `_async` handler returns an `awaitable<void>`. The server waits for it before sending the response. Alternatively, build an `http_router` separately and pass it to `run_async(router)`. Invalid or duplicate method/path pairs raise `http_server_error.invalid_route` at startup. Paths match literally and case sensitively. The query is separate and both components retain percent encoding. HEAD uses GET and omits the body. Missing paths return 404 and unsupported methods on a known path return 405 with Allow.

Read `this.request.header("X-Name")`, `body`, `text()` or `read_json<T>()`. Catch decoding errors in the handler to choose a client error response. Use `this.response.header(name, value)` for application headers. Select one body with `text`, `html`, `json` or `bytes`, optionally passing a status code. The default empty response is 204. The server supplies framing and content type. An invalid response or a failed handler task produces 500 and closes that connection.

HTTP/1.1 accepts origin-form targets, one Host field, and fixed-length or chunked request bodies. Each request is buffered before dispatch. Limits are 8 KiB per line, 64 KiB of fields including trailers and 8 MiB of decoded body. Expect requests receive 417. Connections run concurrently on the calling scheduler, with up to `max_connections` active peers (default 128). Keep-alive requests on one connection run in order. Each request read, including an initial TLS handshake, and each response write has a 30 second deadline. Handler execution has no implicit deadline.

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
val buffer = byte_array(4096)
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

`response.status_line` preserves the final HTTP version, status code, spaces and reason phrase without the terminating CRLF. `response.headers` holds the raw field lines including their CRLFs. `response.body` contains the bytes. `try response.header("Location")` returns the first matching field or an empty string. Redirects are returned to the caller. No automatic decompression, retries, cookies or credentials are applied.

## Plain HTTP

Plain requests use TCP directly and require no CA file. The string shortcuts `http.get_string("http://localhost:8080/")` and `https.get_string("https://example.com/")` still enforce their respective schemes, including the `_async` variants. String overloads and `send(request)` on `http_client` continue to require HTTPS. Use `http.send(request, max_response_bytes: 1048576)` to control a plain response limit.

A failed TLS connection never triggers a cleartext retry. Both transports use the same HTTP parser. A connection-delimited body ends at TCP EOF for HTTP or authenticated close_notify for HTTPS. Premature EOF within a declared length or a chunk fails on either transport.

## Reuse configuration

```jvav
import std.network

fun fetch(url: string_view): string {
    val client = try http_client.with_ca_file("root.pem")
    client.max_response_bytes = 1048576
    return try client.get_string(url)
}
```

Reuse a client to load the trust bundle once. Each request opens a fresh connection. `try http_client.create()` and the one-shot calls use `/etc/ssl/cert.pem` on macOS and `/etc/ssl/certs/ca-certificates.crt` on Linux. Supply a CA file on Windows or when the platform file is unavailable. The library reads files directly and does not consult Keychain or the Windows certificate store. An explicit file replaces the default bundle. Only use roots from a trusted source.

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

`options.group` and `options.suite` accept the identifiers in `std.cryptography.primitives.hybrid` and `std.network.tls`. The profile offers one combination and has no automatic fallback or HelloRetryRequest. Certificate checking uses the original DNS name or IP address, the system clock, an ordered leaf-first chain and the selected roots. The [path validator](../cryptography/primitives/x509/path.jvav) does no path discovery, revocation checks or intermediate downloads. To check a chain separately, use `val chain = try certificates.load("leaf.pem")` followed by `try chain.verify(host, roots)`. Load roots independently with `certificates.load` or `certificates.system`. Files may contain PEM blocks or concatenated DER.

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

The client sends HTTP/1.1 and accepts HTTP/1.0 and HTTP/1.1 responses with ASCII fields. It handles [body lengths](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3), chunked transfers, informational responses and bodies terminated by TLS close_notify. It rejects conflicting framing and ignores trailers after parsing them. The default body limit is 8 MiB after dechunking. Lines are limited to 8192 bytes and field sections share a 64 KiB budget. The client has no connection pool, HTTP/2, HTTP/3 or transport deadline.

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
