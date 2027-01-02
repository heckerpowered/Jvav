# Hybrid Public Key Encryption

Use [`hpke`](hpke.jvav) on hosted targets to exchange messages using [RFC 9180](https://www.rfc-editor.org/rfc/rfc9180.html). The default suite uses DHKEM(X25519, HKDF-SHA256), HKDF-SHA256 and AES-128-GCM. Both sides must agree on the algorithms and application context and authenticate the public keys they rely on.

## Send one message

```jvav
import std.cryptography

fun example(): string {
    val recipient = try hpke.create()
    val target = try hpke_public_key.from_bytes(recipient.public_key.encoded)
    val options = hpke_options(info: as_bytes("example/message/v1"))
    val sent = try target.seal("hello", options)
    val received = hpke_message(sent.enc, sent.ciphertext)
    val plaintext = try recipient.open(received, options)
    return try plaintext.to_utf8()
}
```

This example simulates the two endpoints in one process. In an application, only the recipient needs the private key. Give the sender the authenticated public key and KEM choice. Send the two fields of `hpke_message` using the application's framing. `enc` is the encapsulated key. `ciphertext` contains the encrypted message followed by its 16-byte authentication tag. The nonce is implicit. There is no embedded suite, mode or replay identifier.

Anyone with the public key can seal a Base-mode message. For Auth mode, generate a separate sender key with `hpke.create(kem)`, call `target.seal_auth(sender, plaintext, options)` and open with `recipient.open_auth(expected_sender_public_bytes, message, options)`. X25519 also accepts an `x25519` sender. Pin the sender public key independently. Compromise of the recipient key affects sender authentication in DHKEM Auth modes as described in [RFC 9180 §9.1](https://www.rfc-editor.org/rfc/rfc9180.html#section-9.1).

## Choose the KEM and key schedule

| `hpke_kem` | KEM ID | Public bytes | Private bytes | `enc` bytes | Modes |
| --- | --- | ---: | ---: | ---: | --- |
| `x25519` | `0x0020` | 32 | 32 | 32 | Base, PSK, Auth, AuthPSK |
| `p256` | `0x0010` | 65 | 32 | 65 | Base, PSK, Auth, AuthPSK |
| `p384` | `0x0011` | 97 | 48 | 97 | Base, PSK, Auth, AuthPSK |
| `p521` | `0x0012` | 133 | 66 | 133 | Base, PSK, Auth, AuthPSK |
| `x_wing` | `0x647a` | 1216 | 32 | 1120 | Base, PSK |

`hpke.create(kem)` uses the operating system random source. `hpke.from_private_key(key, kem)` copies the raw private key into independent secret storage. NIST keys use big-endian scalars and uncompressed points beginning with `04`. `hpke.derive_key_pair(ikm, kem)` implements deterministic derivation and requires at least the private key width in input bytes. Use independent, high-entropy input dedicated to the chosen KEM. Keep the key pair's byte fields unchanged. The `hpke_public_key` constructor shares its array, while `from_bytes` validates and copies it.

`hpke_options` selects the message algorithms. The KEM's internal KDF stays fixed by its ID. [RFC 9180 §7](https://www.rfc-editor.org/rfc/rfc9180.html#section-7) defines the wire identifiers.

- `hpke_kdf.hkdf_sha256`, `hkdf_sha384` and `hkdf_sha512` allow exports up to 8160, 12240 and 16320 bytes respectively.
- `hpke_aead.aes_128_gcm`, `aes_256_gcm` and `chacha20_poly1305` support encryption and export. `export_only` allows only export.
- Set `psk: hpke_psk(key, id)` on both endpoints to select PSK or AuthPSK. Use a dedicated key with at least 32 bytes of entropy and a nonempty public identifier. The library checks length and cleared state. Use random key material at least as long as the selected hash output.

## Send an ordered sequence

```jvav
import std.cryptography

fun authenticated_example(): bool {
    val recipient = try hpke.create(hpke_kem.p256)
    val sender_key = try hpke.create(hpke_kem.p256)
    val options = hpke_options(info: as_bytes("example/records/v1"), aead: hpke_aead.chacha20_poly1305)
    val sender = try recipient.public_key.setup_auth_sender(sender_key, options)
    val receiver = try recipient.setup_auth_recipient(sender.enc, sender_key.public_key.encoded, options)
    val aad = as_bytes("record 1")
    val record = try sender.seal("hello", aad)
    val opened = try receiver.open(record, aad)
    val label = as_bytes("example/export/v1")
    val local = try sender.export_secret(label, 32)
    val peer = try receiver.export_secret(label, 32)
    return (try opened.to_utf8()) == "hello" && local.fixed_time_equals(peer)
}
```

For Base or PSK mode, use `target.setup_sender(options)` and `recipient.setup_recipient(sender.enc, options)`. Send `enc` once, then deliver each record in order. Use `info` for shared setup context and `aad` for per-record metadata. Export requires the same label and output length at both endpoints and leaves the sequence number unchanged. Use distinct labels for distinct purposes.

Context aliases share one 96-bit sequence number. Serialize their use. The sequence advances only after successful encryption or authentication. A failed tag throws `crypto_error.authentication_failed` and leaves the current message number available for retry. The application must enforce its own replay policy across contexts and limit each key's use according to its protocol and AEAD. Start a fresh context before reaching those limits.

Invalid keys or cleared key owners throw `invalid_key`. Malformed lengths, excessively large exports and sequence exhaustion throw `invalid_length`. Unsupported mode combinations, attempts to encrypt with `export_only` and overlapping operations on one context throw `invalid_argument`. Entropy failures throw `random_failed`. Bound incoming lengths before allocating. A ciphertext must fit a `byte[]` of at most 2,147,483,647 bytes. Calling `clear()` wipes a context's secrets for all aliases. Clearing a long-term key disables new recipient setup while established contexts retain independent traffic keys.

## Use X25519 with ML-KEM-768

Select `hpke.create(hpke_kem.x_wing)` and import the public key on the sender with `hpke_public_key.from_bytes(encoded, hpke_kem.x_wing)`. The [IANA HPKE registry](https://www.iana.org/assignments/hpke/hpke.xhtml) assigns `0x647a` to X-Wing. The implementation follows [draft-connolly-cfrg-xwing-kem-11 §5](https://datatracker.ietf.org/doc/html/draft-connolly-cfrg-xwing-kem-11#section-5), an Internet-Draft subject to change.

For protocols that need only a KEM, [`x_wing`](hpke_xwing.jvav) exposes `create()`, `public_key()`, `x_wing_public_key.encapsulate()` and `decapsulate(ciphertext)`. Send the ciphertext and retain the shared secret privately. Use the protocol's authentication step to confirm the exchange. All correctly sized ciphertexts yield a secret. X-Wing uses raw X25519 inside its SHA3-256 combiner. DHKEM(X25519) independently checks for an all-zero DH result.

The [buffer API](primitives/xwing.jvav) lives in `std.cryptography.primitives.xwing`. The 32-byte private seed expands locally. Use only that seed for serialization. Keep X-Wing separate from [TLS hybrid key shares](primitives/hybrid.jvav) and the [Jvav hybrid packet](README.md#jvav-hybrid-packet-version-1). Each has its own key schedule and framing.

## Native checks

Run `python3 -B src/mamba/tests/crypto/verify_hpke.py build/mamba -O2` from the repository root with a compiler embedding these sources. The offline fixtures cover the [RFC 9180 vectors](https://github.com/cfrg/draft-irtf-cfrg-hpke/blob/5f503c564da00b0687b3de75f1dfbdfc4079ad31/test-vectors.json), P-384 and [X-Wing Appendix C](https://datatracker.ietf.org/doc/html/draft-connolly-cfrg-xwing-kem-11#appendix-C). To exercise the optional OpenSSL HPKE comparison, set `JVAV_TEST_LIBCRYPTO` to a local `libcrypto` with HPKE support. Only the test runner loads that library.
