# TLS 1.3 and DNS primitives

Import `std.network.tls` and `std.memory` for record and handshake processing. The protocol, certificate checks and [cryptography](../../cryptography/primitives/README.md) are implemented in Jvav. Hosted exchange functions obtain randomness from `std.cryptography.primitives.random`. The application drives I/O and provides the verification time, identity, trust anchors and buffer storage. OpenSSL and GnuTLS are test peers only.

This experimental [TLS 1.3](https://www.rfc-editor.org/rfc/rfc9846.html) profile authenticates the server with certificates. It supports the three [RFC 10024](https://www.rfc-editor.org/rfc/rfc10024.html) hybrid groups and explicitly selected X25519, P-256 or P-384. ClientHello selects one group and one suite. There is no implicit classical fallback. A server can send one HelloRetryRequest for an advertised group that lacks a share. The Jvav client offers a share for its only group, so it can accept a cookie challenge but cannot switch groups on a retry. Client certificates, post-handshake authentication and certificate compression are outside this profile.

TLS over TCP performs a full handshake and discards validated session tickets. The [QUIC integration](../quic_session.jvav) separately supports resumption with a fresh key share, SHA-256 or SHA-384 PSK binders and opt-in HTTP/3 early data. It excludes AES-128-CCM-8. QUIC carries handshake messages in CRYPTO frames and updates its own packet keys instead of using TLS records. See the [early data contract](../README.md#reusing-an-http3-connection) before enabling it.

For automatic DNS, CA file loading, authenticated streams and HTTPS requests, use the hosted [`std.network` APIs](../README.md).

## Buffers and ownership

All sizes are byte counts. Use `span<byte>` for outputs, `span<view byte>` for inputs and disjoint storage. A [`wire_range`](../wire.jvav) refers to the original bytes by offset and length. Keep those bytes unchanged while using a range. Check status before reading any output.

| Storage | Required size |
| --- | --- |
| Client private storage | Exactly `tls_client_private_size(group)` |
| Plaintext record content | At most 16384 |
| Complete received record including header | At most 16645 |
| Handshake reassembly | Caller-selected cap for a whole handshake message, including its four-byte header |
| Certificate scratch | Sum of received DER certificate lengths, bounded by the encoded Certificate message length |
| CertificateVerify input | 130 for SHA-256, 146 for SHA-384 |
| Fatal alert record | Up to 24 |

Use one mutable `tls_state` per connection. Initialize it with `tls_init()`. Never copy a live state, reset its counters, reuse an ephemeral key or reinstall a used traffic secret. Keep unique ownership of outgoing bytes until all bytes are written. Retry a partial write from its unsent suffix. Generating another record advances the sequence number again.

| Group | Client share | Server share | Private storage |
| --- | ---: | ---: | ---: |
| `x25519_mlkem768` | 1216 | 1120 | 2432 |
| `secp256r1_mlkem768` | 1249 | 1153 | 2432 |
| `secp384r1_mlkem1024` | 1665 | 1665 | 3216 |
| `tls_group_x25519` | 32 | 32 | 32 |
| `tls_group_secp256r1` | 65 | 65 | 32 |
| `tls_group_secp384r1` | 97 | 97 | 48 |

Import `std.cryptography.primitives.hybrid` for the first three identifiers and `std.network.tls` for the last three.

The [record module](record.jvav) supports AES-128-GCM, AES-256-GCM, ChaCha20-Poly1305, AES-128-CCM and AES-128-CCM-8. The hash is SHA-384 for AES-256-GCM and SHA-256 for the rest. A hybrid key exchange can authenticate with a traditional or ML-DSA certificate. The default `tls_signature_policy.supported` permits both. Pass `tls_signature_policy.mldsa_only` as the final argument to `tls_begin_client` or `tls_write_client_hello` to offer only ML-DSA and require it on CertificateVerify and every presented certificate. The local trust bundle remains an independent input.

## Handshake order

The [Hello codecs](hello.jvav), [authentication messages](authentication.jvav) and [record protection](record.jvav) are available separately. The following order uses the [hosted exchange](exchange.jvav) and [handshake state](state.jvav). A handshake message includes its four-byte header. A record includes its five-byte header. Pass only complete handshake messages to transcript operations. Never add a record header, CCS, application data or post-handshake message to the transcript.

### Client

1. Call `tls_begin_client(state, dst, storage, name, protocols, suite, group)`. A positive result is the ClientHello size. Keep the most recently sent ClientHello through EncryptedExtensions. Pass an ASCII DNS name for SNI or empty input for a binary IP identity. The ALPN list is a sequence of one-byte lengths followed by protocol bytes. Empty input omits ALPN.
2. Frame ClientHello with `tls_plaintext` and send it. If the first reply is a HelloRetryRequest (`tls_is_hello_retry`), use `tls_echo_cookie(state, dst, client, retry)` to validate the challenge and produce a new ClientHello. A zero result means failure. Send the replacement in a plaintext record and use it as `client` for subsequent calls. Receive the plaintext ServerHello and call `tls_accept_server_hello(state, client, server, storage)`. This erases the client's private storage even on failure. On earlier cancellation erase it yourself.
3. Process protected handshake records. Call `tls_commit_extensions(state, client, message)`. Check `valid` and the selected protocol in the returned range. Enforce any application requirement for ALPN before using the connection.
4. Call `tls_accept_certificate(state, message, storage, roots, reference, ip, now)`. Size storage with `tls_certificate_size(message)`. On `x509_status.short_buffer`, allocate the returned `length` and retry the same message. Require `x509_status.success` before proceeding. Keep the indicated SubjectPublicKeyInfo bytes in certificate storage through the next step.
5. Call `tls_commit_certificate_verify(state, spki, message)` and `tls_accept_finished(state, message)` in that order. Both must succeed. Each uses the transcript from before its own message.
6. Call `tls_send_finished(state, dst)` and transmit the resulting complete ciphertext record. The state must reach `tls_phase.application` before application I/O.

### Server

1. To support peers that advertise your group without a key share, first call `tls_write_hello_retry(state, dst, client, suite, group)` with space for the reply. When it returns a positive length, send that many bytes in a plaintext handshake record and retain both ClientHello messages. Require `tls_accept_retry_client_hello(state, first, second)` and use the second message as `client` thereafter. Inspect ClientHello with `tls_read_client_hello(client, suite, group)`. Check `valid` before using its SNI, ALPN or signature lists. Select a compatible local certificate and protocol. Call `tls_reply_server_hello(state, dst, client, suite, group)` and send the result in a plaintext record.
2. Create EncryptedExtensions with `tls_write_extensions` and commit it with `tls_commit_extensions`. Pass a single raw protocol identifier or empty input to omit ALPN. Acknowledge SNI only when offered.
3. Encode the local leaf-first chain with `tls_write_certificate`. Call `tls_commit_local_certificate(state, message, storage)` and keep the indicated public key. This local operation is restricted to the server role.
4. Call `tls_sign_server(state, dst, spki, scheme, key)` with an Ed25519 seed or an expanded ML-DSA private key. It signs and commits CertificateVerify. An external signer can instead use `tls_signature_input`, `tls_write_certificate_verify` and `tls_commit_certificate_verify`.
5. Send the committed messages in order using `tls_seal(state.outbound, dst, tls_handshake, content, padding)`. Then send the complete protected record from `tls_send_finished`. Verify the client's protected Finished with `tls_accept_finished` before application I/O.

Both directions derive application secrets from the transcript through the server Finished. The server traffic direction switches at that message. The client direction switches at the client Finished. Handshake traffic keys never protect application data in this profile.

## Records, failure and shutdown

- Read five bytes and call `tls_record_size`. A zero result is invalid. Read the rest exactly. Check complete plaintext records with `tls_plaintext_valid`. Ignore a standalone compatibility CCS only when `tls_ignore_ccs` permits it and no handshake fragment is pending.
- Call `tls_receive_record(state, dst, record, buffered)` with the number of partial handshake bytes held. Only `success` exposes authenticated content. On `short_buffer`, retry the same record with more output space. On other errors stop processing.
- For a Handshake record, pass the remaining fragment to [`tls_collect`](handshake.jvav). Start at zero buffered bytes. On `incomplete`, keep the prefix and await another record under the same keys. On `complete`, handle that message, advance by `consumed` and restart at zero for any remaining bytes. Reject interleaved content and messages that cross a key change. A reassembly limit is a local resource policy.
- Use `tls_send_data` for application data. A zero byte count from a writer means no usable output. The conservative per-direction limit is 2²⁰ protected records per key. Send `tls_send_key_update` before exhaustion. Process authenticated post-handshake messages with `tls_accept_post_handshake`. If `update_requested` is true, reply with `request=false` before sending more application data.
- On a local fatal protocol error, `state.fail(description)` prepares an alert when possible, erases keys and records the error. Retrieve pending bytes once with `tls_take_alert`. A received fatal alert terminates the connection without a response. A transport error requires discarding the connection and calling `state.clear()`.
- Send the complete protected record from `tls_send_close` to close the write direction. Require authenticated `close_notify` when relying on TLS for end-of-stream integrity. A bare TCP EOF cannot supply that guarantee. Retire the state with `clear()`.

## Certificate profile

[`std.cryptography.primitives.x509`](../../cryptography/primitives/x509/path.jvav) accepts an ordered path of up to 16 peer certificates and a separate, locally configured bundle of trust anchors. Both use concatenated DER. Convert a local [RFC 7468](https://www.rfc-editor.org/rfc/rfc7468.html) certificate bundle with [`x509_decode_pem(dst, pem)`](../../cryptography/primitives/x509/pem.jvav). Keep the returned byte count and discard the whole output on zero. The decoder accepts only CERTIFICATE blocks, blank lines and inter-block comments. A root sent by the peer grants no trust. A final cross-signed CA can match an independent local anchor by exact DER subject and SubjectPublicKeyInfo. The validator checks the local anchor's validity, usage, path length and name constraints against the chain below that CA. See [RFC 5280 section 6.1.1](https://www.rfc-editor.org/rfc/rfc5280.html#section-6.1.1) for the trust anchor inputs. Supply the verification time in UTC Unix seconds. The verifier checks validity intervals inclusively, issuer signatures, CA constraints, path length, key usage and server authentication purpose.

Use the original reference identity from the application. DNS references are ASCII names without a terminal dot. Convert internationalized names to A-labels before calling. Only a complete leftmost wildcard is accepted and it matches exactly one label with at least two fixed labels. IP references are four or sixteen binary network-order bytes. Only matching subjectAltName entries count. See [RFC 9525](https://www.rfc-editor.org/rfc/rfc9525.html).

This is a restricted [RFC 5280](https://www.rfc-editor.org/rfc/rfc5280.html) profile. It requires v3 certificates and byte-identical issuer and subject name encodings. Critical DNS and IP [name constraints](../../cryptography/primitives/x509/constraints.jvav) apply to all corresponding alternate names on the path. A leading dot requires a subdomain. An excluded name covered by a wildcard disqualifies the wildcard. Each constraint list may contain up to 64 subtrees and each constrained certificate up to 256 alternate names. The profile rejects duplicate extensions, unsupported critical extensions, other name or policy constraints and paths beyond these bounds. It does no path discovery, AIA fetching, revocation checking, certificate transparency enforcement or system trust loading.

Signature verification supports Ed25519, ECDSA on P-256, P-384 and P-521, SHA-2 RSA-PSS and [ML-DSA](../../cryptography/primitives/README.md#ml-dsa). RSA PKCS#1 v1.5 is restricted to certificates. TLS CertificateVerify binds the previously authenticated leaf key, the offered signature algorithms and the role-specific transcript.

## DNS

[`std.network.dns`](../dns.jvav) supports IN A and AAAA questions. `dns_query` encodes an explicit transaction ID. On hosted targets prefer [`dns_random_query`](../dns_hosted.jvav), which obtains an unpredictable ID from the system. Supply an ASCII hostname with an optional terminal dot. The query needs 18 bytes plus the name length excluding the terminal dot.

1. Send the query to a numeric resolver endpoint with `dns_exchange_udp`. It opens a fresh connected socket and uses a positive per-operation timeout in milliseconds. This classic DNS transport has a 512-byte limit.
2. On `truncated`, send the same query with `dns_exchange_tcp` on an exclusively held, connected [TCP socket](https://www.rfc-editor.org/rfc/rfc7766.html). The operation handles the two-byte length prefix. Close that socket after framing or I/O errors.
3. Check `dns_addresses(dst, packet, name, id, kind)` against the original question. On success read `count` packed addresses in wire order. Each A result uses four bytes and each AAAA result uses sixteen. Pass a single four- or sixteen-byte result to `tcp_connect(address, port)` without converting it to text. The TTL is the minimum in seconds across followed aliases and returned addresses.

The [DNS parser](../dns.jvav) checks [message bounds and compression pointers](https://www.rfc-editor.org/rfc/rfc1035.html#section-4), follows at most 16 CNAMEs in the answer section and ignores addresses in unrelated sections. It supplies no cache, search suffixes, EDNS, DNSSEC validation or operating system resolver configuration. Preserve the original TLS service identity across CNAME resolution.

## Verification

Run from the repository root on macOS or Linux with an LLVM-enabled compiler, Python 3 and a C linker. The first command uses only checked-in vectors. The full suite requires loopback access and a local OpenSSL build with the three hybrid groups and ML-DSA. The runner reports unavailable TLS signature schemes and optional CCM suites.

```sh
python3 src/mamba/tests/tls/verify.py build/project -O2 --vectors-only
python3 src/mamba/tests/tls/verify.py build/project -O2 --openssl /path/to/openssl
python3 src/mamba/tests/tls/verify.py build/project -O0 --openssl /path/to/openssl
```

The [tests](../../../mamba/tests/tls/verify.py) use the [RFC 8448 section 3](https://www.rfc-editor.org/rfc/rfc8448.html#section-3) record trace and 75 [NIST ACVP key generation vectors](https://github.com/usnistgov/ACVP-Server/tree/master/gen-val/json-files/ML-DSA-keyGen-FIPS204). The compact fixture stores each input seed and SHA-256 digests of the decoded public and expanded private key. The source Git blob IDs are `c26a23ea20906da1d8de3722f0a0058af8b56797` for the prompts and `12bb207f4000ce5476d26ac04d80acc4f358c47c` for expected results.

The full suite also generates temporary local certificates, checks rejected inputs and exercises Jvav in both roles against OpenSSL. These are functional and interoperability checks. There is no independent security audit, certification or end-to-end timing proof.
