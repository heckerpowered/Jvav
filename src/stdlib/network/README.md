# HTTP, HTTPS, TLS and DNS

Use `import std.network` on hosted native targets. The HTTPS client resolves the host, connects, checks the certificate chain and service identity, transfers the request and closes the connection. Use a server that supports the [TLS profile](tls/README.md). This implementation is experimental.

## Component URLs and asynchronous GET

Use one argument per path segment. The builder encodes UTF-8 and reserved characters inside each component. A slash in a segment becomes `%2F`. Repeated query names keep their insertion order. A URL produced by `/` leaves the original value unchanged. For external text use `http_url.parse(input)`.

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

A typed target selects either HTTP or HTTPS explicitly. The existing string overloads of `http_client` still require HTTPS. `get_async` returns the full response. `get_string_async` and `get_bytes_async` check the status first. A worker performs the blocking network operation and the calling scheduler receives completion. A timeout on the wait does not interrupt the worker. Limit parallel requests to bound thread use.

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

Use one event thread to start I/O and close handles. Each asynchronous device operation uses one blocking worker. A socket permits one pending read and one pending write. A listener permits one pending accept. Do not mix synchronous access to the same direction with a pending operation. Await outstanding I/O before calling `close()`. Closing while a worker still uses a handle reports failure. The last reference releases the handle. Closing the listener leaves established connections open.

## Get a string or send a body

```jvav
import std.network

fun download(url: string_view): string = try https.get_string(url)

fun submit(url: string_view, json: string_view): string = try https.post_string(url, json)
```

Use `try https.get_bytes(url)` for binary data. Both string shortcuts decode UTF-8 after receiving the whole body. POST accepts text or bytes and defaults to `application/json`. Pass the media type as a third argument to send other formats. The caller supplies the serialized data.

The shortcuts throw `network_error.http_status` outside 200–299. Use `get` or `post` when you want the status, headers or error body.

```jvav
import std.network

fun lookup(url: string_view): string {
    val response = try https.get(url)
    if (response.status_code == 404) return ""
    try response.ensure_success()
    return try response.text()
}
```

`response.status_line` preserves the final HTTP version, status code, spaces and reason phrase without the terminating CRLF. `response.headers` holds the raw field lines including their CRLFs. `response.body` contains the bytes. `try response.header("Location")` returns the first matching field or an empty string. Redirects are returned to the caller. No automatic decompression, retries, cookies or credentials are applied.

## Plain HTTP

Use `try http.get_string("http://localhost:8080/")` for an intentionally unencrypted request. The `http` and `https` shortcuts have matching `get`, `get_string`, `get_bytes`, `post` and `post_string` operations. Use `try http.send(request, max_response_bytes: 1048576)` to control the plain HTTP response limit. Plain requests use TCP directly and require no CA file.

`http` accepts only `http://`. The existing `https` and `http_client` APIs require `https://`. A failed TLS connection never triggers a cleartext retry. Both transports use the same HTTP parser. A connection-delimited body ends at TCP EOF for HTTP or authenticated close_notify for HTTPS. Premature EOF within a declared length or a chunk fails on either transport.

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

Use absolute URLs with an ASCII hostname, IPv4 address or bracketed IPv6 literal. Percent-encode non-ASCII path and query bytes. Fragments are omitted. Credentials in URLs, header line breaks, CONNECT, TRACE and caller-specified framing or routing headers are rejected. Use `set_body` to set both data and media type. Never add Content-Length yourself.

The client sends HTTP/1.1 and accepts HTTP/1.0 and HTTP/1.1 responses with ASCII fields. It handles [body lengths](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3), chunked transfers, informational responses and bodies terminated by TLS close_notify. It rejects conflicting framing and ignores trailers after parsing them. The default body limit is 8 MiB after dechunking. Lines are limited to 8192 bytes and field sections share a 64 KiB budget. The client has no connection pool, HTTP/2, HTTP/3 or application deadline.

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
