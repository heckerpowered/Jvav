# HTTP protocol coverage

The [network API](README.md) uses the standard library's HTTP/2, QUIC v1 and HTTP/3 implementations in both roles. External implementations below are test peers. They are not runtime dependencies. The tests provide reproducible evidence for particular RFC requirements. No single result establishes comprehensive compliance or independent certification.

## Run the complete profile

Rebuild the compiler first. It embeds the standard library, so changing `.jvav` library sources without rebuilding it tests the previous implementation. Use a POSIX host with IPv4 and IPv6 loopback, TCP, UDP and ECN ancillary data support. Run from the repository root with Python 3.11 or newer and assertions enabled. The runners create a temporary CA and leaf certificate and leave system roots untouched.

- Install the OpenSSL CLI with TLS 1.3, Ed25519 and `s_server -stateless` support. Supply a GnuTLS shared library with TLS 1.3 AES-128-CCM-8. If the OpenSSL regression peer omits this suite, the full runner requires the same X25519MLKEM768 combination with GnuTLS. The reference build uses GnuTLS 3.8.13 with `--with-leancrypto` and [leancrypto 1.9.1](https://github.com/smuellerDD/leancrypto/releases/tag/v1.9.1). A non-hybrid GnuTLS build can run the narrower HTTP/2 checks.
- Use Go 1.27 with the [test module](../../mamba/tests/tls/easy/peer/go.mod) cached or available. The runner builds the test peer with `-mod=readonly`.
- Put [h2spec and h2specd 2.6.0](https://github.com/summerwind/h2spec/tree/v2.6.0/cmd) and [h3spec 0.1.15](https://github.com/kazu-yamamoto/h3spec/releases/tag/v0.1.15) on PATH or specify paths with `--h2spec`, `--h2specd` and `--h3spec`.
- The tested Python environment uses `aioquic==1.10.0`, `pylsqpack==1.2.1` and `curl-cffi==0.17.1`. The libcurl build must support HTTP/3.
- Pass source archives as tar.gz files without extracting them. The reference corpora are [http2jp/hpack-test-case at 8a1406e](https://github.com/http2jp/hpack-test-case/tree/8a1406e7d14bfcb6c046021f13cc15cfb162726d) and [qpackers/qifs at da52cd9](https://github.com/qpackers/qifs/tree/da52cd936b3e34dac7ac12aa8066fc57676af106).

```sh
python3 src/mamba/tests/tls/easy/verify_rfc.py build/project -O 0 \
    --gnutls /path/to/libgnutls.so \
    --hpack-corpus /path/to/hpack-test-case.tar.gz \
    --qpack-corpus /path/to/qifs.tar.gz \
    --regressions --impaired-runs 60 --output build/http-reports
```

Repeat with `-O 2` for optimized code. The optimization flag belongs to the Jvav compiler. Each run creates a fresh directory containing `summary.json`, separate server JUnit reports for cleartext and TLS, four client logs, an h3spec log and the suite transcripts. The summary records input hashes, package versions, counts and any OpenSSL capability limit. Require a successful process exit and `status` equal to `passed`. A running, failed or missing report is incomplete. Compare compiler and test hashes before combining evidence.

The runner checks the independent tools' reported outcomes, including skips and pending examples. In particular, h2specd can return zero on test failures. The strict HTTP/2 server and client suites target RFC 7540 and 7541. They replay the same cases in different modes. Do not count these repetitions as additional RFC 9113 requirements. Some suite clients disable certificate verification for the temporary fixture. Separate peers verify the test root, host and negotiated protocol. Explicit protocol selection prevents a successful fallback from concealing a failed exchange.

For shorter iterations, run individual suites. These commands omit optional peers and corpora unless enabled with the flags shown by each script's `--help`.

```sh
python3 src/mamba/tests/tls/easy/verify_h2.py build/project --report build/h2spec.xml --tls-report build/h2spec-tls.xml --h2specd h2specd
python3 src/mamba/tests/tls/easy/verify_multiplex.py build/project
```

## Requirements exercised

Files in the following tables are relative to [the test directory](../../mamba/tests/tls/easy/). Section references identify the behavior under test. A row does not imply complete coverage of its listed sections.

### HTTP/2 and field compression

| Specification | What the tests check | Evidence |
| --- | --- | --- |
| [RFC 9113 §§3–6](https://www.rfc-editor.org/rfc/rfc9113#section-3) | Cleartext preface, TLS ALPN, SETTINGS and ACK sequencing, continuation, stream states, flow control, PING while idle, GOAWAY and shutdown | `verify_h2.py`, `h2_client.jvav`, `h2_server.jvav`, h2spec, h2specd |
| [RFC 9113 §§6.1, 6.2 and 7](https://www.rfc-editor.org/rfc/rfc9113#section-6.1) | Unknown reset code followed by a successful request, padded HEADERS and DATA, credit for the full DATA payload in both receive windows and an exact echo without padding | `h2_frames.py` |
| [RFC 9113 §6.8](https://www.rfc-editor.org/rfc/rfc9113#section-6.8) | Two-stage server shutdown, matching PING acknowledgment, in-flight HEADERS on both idle and active connections, refusal above the final stream ID, completion of a delayed POST after other handlers finish, timeout for an abandoned upload and TLS close notification | `h2_frames.py`, `h2_gnutls.py`, `h2_server.jvav` |
| [RFC 9113 §§5–8](https://www.rfc-editor.org/rfc/rfc9113#section-5) | Errors at the correct stream or connection scope, concurrent-stream credit including zero, rejection of idle stream IDs, late data and compression state after reset, push promises on half-closed streams, early responses, informational headers and trailers | `h2_frames.py`, `h2_wire.jvav` |
| [RFC 7541 §§4–6 and Appendix C](https://www.rfc-editor.org/rfc/rfc7541#appendix-C) | Integers, all byte symbols, Huffman padding, static and dynamic references, never-indexed literals, table size changes and eviction across field sections | `hpack.jvav`, `field_corpus.jvav`, `peer/corpus.go`, http2jp and Go HPACK |
| [RFC 9204 §§2–5 and Appendix B](https://www.rfc-editor.org/rfc/rfc9204#appendix-B) | Dynamic entries, relative and post-base indexes, required insert count wrap, blocked sections, acknowledgments, cancellations, eviction and instruction errors | `qpack.jvav`, `qpack_peer.jvav`, `qpack_cross.py`, `peer/corpus.go`, QIF, Go QPACK and ls-qpack |

### QUIC v1 and TLS

| Specification | What the tests check | Evidence |
| --- | --- | --- |
| [RFC 9000 §§2–4, 19](https://www.rfc-editor.org/rfc/rfc9000#section-2) | Sparse and overlapping stream data, final size, connection and stream credit, implicit stream creation, blocked notifications, recycling stream slots and critical stream credit | `quic_packet.jvav`, `quic_frames.jvav`, `peer/credit.go`, `peer/requests.go` |
| [RFC 9000 §§5–10](https://www.rfc-editor.org/rfc/rfc9000#section-5) | Version Negotiation, Retry, address validation and amplification budget, CID issuance and retirement, duplicate suppression, path validation, rebinding, preferred addresses, reset tokens and idle timeout | `quic_datagram.jvav`, `quic_ids.jvav`, `quic_frames.jvav`, `h3_aioquic.py`, `udp_path.py` |
| [RFC 9000 §9.6](https://www.rfc-editor.org/rfc/rfc9000#section-9.6) | All four IPv4/IPv6 source and preferred address combinations, with success, loss of the first challenge and timeout. Checks probe padding, connection IDs, the original authority and connection reuse | `quic_parameters.jvav`, `quic_frames.jvav`, `h3_aioquic.py` |
| [RFC 9000 §§10.2–10.3](https://www.rfc-editor.org/rfc/rfc9000#section-10.2) | Rate-limited close retransmission, amplification budget, late packets from another port, transition to silent draining on stateless reset and minimum packet size for a reset response | `quic_datagram.jvav`, `quic_ids.jvav` |
| [RFC 9000 §§12–20](https://www.rfc-editor.org/rfc/rfc9000#section-12) | Coalesced packets, minimum Initial size, no-fragment socket options, frame types at each encryption level, packet numbers, transport parameters and encrypted close codes | `quic_levels.jvav`, `quic_datagram.jvav`, `quic_parameters.jvav`, `quic_frames.jvav` |
| [RFC 9001 §§4–6 and Appendix A](https://www.rfc-editor.org/rfc/rfc9001#appendix-A) | Client and server Initial, Retry integrity, ChaCha20 short header, handshake message boundaries, key phase changes, reordered packets, key discard and usage limits | `quic_packet.jvav`, `quic_parameters.jvav`, `quic_frames.jvav`, `h3_aioquic.py` |
| [RFC 8446 §4](https://www.rfc-editor.org/rfc/rfc8446#section-4), [RFC 9001 §4.6](https://www.rfc-editor.org/rfc/rfc9001#section-4.6), [RFC 8470](https://www.rfc-editor.org/rfc/rfc8470) | Group and cookie HelloRetryRequest, transcript and binder checks, TLS resumption, remembered parameters, opt-in early data acceptance, rejection and 425 retry | `hello_messages.jvav`, `hello_retry.jvav`, `quic_early.jvav`, `multiplex.jvav`, `peer/main.go`, `h2_gnutls.py` |
| [RFC 9000 §§19.12–19.13](https://www.rfc-editor.org/rfc/rfc9000#section-19.12) | Alternate connection and stream limits, check DATA_BLOCKED and STREAM_DATA_BLOCKED on the wire, resume at the expected offsets and verify the final FIN | `quic_frames.jvav` |
| [RFC 9002 §§6.2.2.1 and 7](https://www.rfc-editor.org/rfc/rfc9002#section-6.2.2.1) | Handshake probes with only 0-RTT packets outstanding, Initial padding and encryption level, backoff and congestion credit for 0-RTT with long address tokens, including Retry | `quic_recovery.jvav`, `quic_frames.jvav`, `quic_early.jvav` |
| [RFC 9000 §§8.1 and 13.3](https://www.rfc-editor.org/rfc/rfc9000#section-13.3), [RFC 9002 §6](https://www.rfc-editor.org/rfc/rfc9002#section-6) | With Jvav in both roles, drop a selected Retry, token-bearing Initial, Initial, Handshake, short-header datagram or three large datagrams. Duplicate Initials and swap two large datagrams in separate runs. Verify the selected event and an exact 100,000-byte echo each time | `udp_path.py`, `verify_multiplex.py`, `http_peer.jvav`, `peer/main.go` |
| [RFC 9000 §14](https://www.rfc-editor.org/rfc/rfc9000#section-14), [RFC 8899 §§5–6](https://www.rfc-editor.org/rfc/rfc8899#section-5) | Padded MTU probes, retry and raise timers, loss without a congestion penalty, lower MTU after migration, resegmentation with preserved offsets and FIN, full transfers across a sudden drop to 1200 bytes | `quic_recovery.jvav`, `udp_path.py`, `peer/main.go` |
| [RFC 9002 §7.4](https://www.rfc-editor.org/rfc/rfc9002#section-7.4) | Before handshake confirmation, lose a packet after the first ACK in each packet number space and check retransmission, bytes in flight and congestion window reduction | `quic_recovery.jvav` |
| [RFC 9002 §§5.1 and 7.7](https://www.rfc-editor.org/rfc/rfc9002#section-7.7) | A full flight acknowledged while more data waits, one pacing budget per send turn, and receipt of queued acknowledgments before the next application burst | `quic_frames.jvav` |
| [RFC 9002 §§5–7](https://www.rfc-editor.org/rfc/inline-errata/rfc9002.html), [RFC 9000 §13.4](https://www.rfc-editor.org/rfc/rfc9000#section-13.4) | RTT and ACK delay, packet and time thresholds, probe timers, loss recovery, persistent congestion, congestion windows, pacing, ECN receive counters and ACK_ECN over IPv4 and IPv6, ECT(0) validation in both roles, CE response, reordered ACKs and fallback when marks are cleared or changed or marked packets are dropped, including after successful validation | `quic_recovery.jvav`, `quic_frames.jvav`, `quic_ecn.py`, `udp_path.py` |

### HTTP/3 and shared semantics

| Specification | What the tests check | Evidence |
| --- | --- | --- |
| [RFC 9114 §§3–5](https://www.rfc-editor.org/rfc/rfc9114#section-3) | ALPN, multiplexing, request cancellation, rejected versus processed requests, ordered GOAWAY and in-flight responses during shutdown | `multiplex.jvav`, `peer/requests.go`, `peer/responses.go`, `peer/shutdown.go`, h3spec |
| [RFC 9114 errata 7014 and 7780](https://www.rfc-editor.org/rfc/inline-errata/rfc9114.html) | Preserve leading empty path segments and distinguish query delimiters. Accept repeated and decreasing GOAWAY push IDs and reject an increase with H3_ID_ERROR | `peer/requests.go`, `peer/conformance.go` |
| [RFC 9114 §§6–8](https://www.rfc-editor.org/rfc/rfc9114#section-6) | Unidirectional streams, critical stream closure, SETTINGS placement and duplicates, forbidden and unknown frames, truncated push IDs, stream and connection error codes | `quic_frames.jvav`, `peer/conformance.go`, `peer/responses.go`, h3spec |
| [RFC 9114 §7.2.4.2](https://www.rfc-editor.org/rfc/rfc9114#section-7.2.4.2), [RFC 9204 §3.2.3](https://www.rfc-editor.org/rfc/rfc9204#section-3.2.3) | Accepted and rejected early data, remembered settings, increases from zero versus nonzero QPACK capacity, omitted and reduced limits, connection errors observed by quic-go | `quic_early.jvav`, `http_peer.jvav`, `peer/responses.go` |
| [RFC 9110 §10.1.1](https://www.rfc-editor.org/rfc/rfc9110#section-10.1.1), [RFC 9113 §8.1](https://www.rfc-editor.org/rfc/rfc9113#section-8.1), [RFC 9114 §4.1](https://www.rfc-editor.org/rfc/rfc9114#section-4.1) | Clients wait for 100 before uploading on HTTP/2 and HTTP/3. Check final status and echo, 417 and 501 while the request is still open, the direction and error code of cancellation and reuse of the connection | `peer/expect.go` |
| [RFC 9110](https://www.rfc-editor.org/rfc/rfc9110), [RFC 7838 §§3–5](https://www.rfc-editor.org/rfc/rfc7838#section-3) | Pseudo-fields, authority, cookies, body length, HEAD and bodyless responses, alternative ports, Alt-Used, 421 handling and persistence | `h2_frames.py`, `peer/alternatives.go`, `peer/requests.go`, `peer/responses.go`, `curl_peer.py` |
| [RFC 9113 §3](https://www.rfc-editor.org/rfc/rfc9113#section-3), [RFC 9114 §§3–5](https://www.rfc-editor.org/rfc/rfc9114#section-3) | Simultaneous HTTP/1.1, HTTP/2 and HTTP/3 on one port with a trusted test root. Reuse each connection for 11 binary echoes from zero to 8 MiB and request shutdown over HTTP/3 with the TCP sessions still open | `curl_peer.py` |
| [RFC 9113 §6.7](https://www.rfc-editor.org/rfc/rfc9113#section-6.7), [RFC 9000 §13.2.1](https://www.rfc-editor.org/rfc/rfc9000#section-13.2.1) | Idle PING and control frames on the event thread. A synchronous worker reuses its HTTP/2 session without starting a competing reader. A queued QUIC packet stays with its worker while the event loop advances | `multiplex.jvav`, `h2_frames.py`, `h3_aioquic.py` |
| [RFC 9112 §§9.3–9.6](https://www.rfc-editor.org/rfc/rfc9112#section-9.3) | HTTP/1.1 fallback regressions including synchronous reuse after an informational response and chunked body with trailers, asynchronous reuse and explicit connection closure | `client.jvav`, `server.jvav`, `verify.py` with the full runner's `--regressions` flag |

## Profile and limits

- HTTP/2 supports TLS and cleartext prior knowledge. There is no HTTP/1.1 Upgrade to h2c. Clients disable push. The high-level API does not implement push delivery or CONNECT tunnels.
- HTTP/3 uses QUIC v1. The initial connection receive window is 16 MiB. Servers initially allow 100 bidirectional request streams and each endpoint allows 16 peer unidirectional streams. Credit advances as data and streams are released. HTTP/3 bodies are limited to 8 MiB and caller policy can reduce this further. The QPACK decoder advertises 4096 bytes and up to eight blocked streams.
- The [TLS profile](tls/README.md) determines available groups, signatures and suites. HTTP/3 early data is opt-in and restricted to eligible GET and HEAD requests. A group retry on the Jvav server limits the resulting ticket to 1-RTT resumption.
- The UDP endpoint uses polling. The initial UDP payload budget is 1200 bytes. After handshake confirmation, large transfers can probe up to 1472 bytes for IPv4 or 1452 for IPv6, subject to the peer limit. The sender tests ECT(0) on ordinary 1-RTT packets. It sends unmarked packets when validation fails or the platform cannot send the marking. The client can validate a preferred server address in the same network scope, including a change of address family. Local migration requested by the caller requires a matching address family.
- The impaired loopback peer deterministically drops, duplicates and reorders datagrams and changes the source port. This exercises recovery and address validation under a known schedule. It does not measure congestion fairness or reproduce every NAT, route, packet ordering or platform. Platform object compilation alone does not exercise socket or scheduler behavior.
