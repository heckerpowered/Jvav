# An authenticated pair of message streams

Use `secure_session` when two endpoints already have each other's trusted, static X25519 public keys and can deliver complete messages in order. Use [TLS](../network/tls/README.md) for a connection that authenticates its server with a certificate. For asynchronous delivery to a recipient see [HPKE](HPKE.md) or [signed hybrid messages](messages.md).

The session implements the [Noise KK handshake](https://noiseprotocol.org/noise.html#interactive-handshake-patterns-fundamental) with X25519, ChaCha20-Poly1305 and SHA-256. This profile uses classical key agreement. It has no post-quantum component. The API performs no network I/O.

```jvav
import std.cryptography

fun round_trip(): string {
    val alice = try x25519.create()
    val bob = try x25519.create()
    val alice_public = try alice.public_key()
    val bob_public = try bob.public_key()

    val handshake = try secure_session.connect(alice, bob_public)
    val response = try secure_session.accept(bob, alice_public, handshake.request)
    val client = try handshake.finish(response.reply)
    val server = response.session

    val packet = try client.encrypt("你好")
    val message = try server.decrypt(packet)
    val answer = try server.encrypt(message)
    val echoed = try client.decrypt(answer)
    try client.clear()
    try server.clear()
    return try echoed.to_utf8()
}
```

## Exchange

1. Provision each endpoint with its own static key and the authenticated public key of the other party. Do not accept a replacement key from the request.
2. Decide on the same application context bytes. Pass these as the optional `context` argument to both `connect` and `accept`. The default is empty. The context is the Noise prologue and is not sent.
3. The initiator sends exactly `handshake.request`. The responder checks it and sends exactly `response.reply`. Each message contains a fresh 32-byte ephemeral public key and a 16-byte tag for the empty payload.
4. The initiator calls `finish(reply)` once. Failure consumes the pending handshake. Call `handshake.clear()` to cancel instead. Both endpoints have independent send and receive keys. The public `handshake_hash` is available for channel binding.
5. A valid initial request can be replayed. The responder uses fresh randomness for every reply. Wait for the first authenticated transport message before treating the initiator as live or performing an action on its behalf.

## Transport

The protocol name is `Noise_KK_25519_ChaChaPoly_SHA256`. Transport follows [Noise message processing](https://noiseprotocol.org/noise.html#the-cipherstate-object). One `encrypt` produces one ciphertext with a 16-byte tag and empty associated data. There is no external nonce or sequence field. Keep each plaintext within 65,519 bytes. On a byte stream, frame each resulting packet separately, for example with a two-byte big-endian length before the packet. The framing is the application's responsibility.

- Deliver each packet exactly once, in order. If delivery fails, abandon the session and start a fresh handshake. The API provides no retransmission, rekey or resumption mechanism.
- Copies refer to the same state. Serialize operations on an endpoint, including through aliases. A concurrent call throws `invalid_argument`. A retired session throws `invalid_key`.
- A failed tag or invalid incoming packet size closes both directions and wipes the transport keys. `try_decrypt` returns null in these cases. `decrypt` throws `authentication_failed` or `invalid_length`. An authenticated empty message returns an empty `secret_bytes`.
- `clear()` retires both directions. It leaves the caller's identity key intact. Retire that key separately. Establish a fresh session when changing identities or after a restart.

[Protocol tests](../../mamba/tests/crypto/verify_session.py) check the two handshake messages and the channel binding, then compare a digest of 258 messages in each direction against an independent [Node/OpenSSL calculation](../../mamba/tests/crypto/session_oracle.cjs). The test uses fixed synthetic keys. Production handshakes always request fresh ephemeral keys.
