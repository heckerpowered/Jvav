# Authenticated encryption packets

Use `encrypt` to choose a fresh nonce automatically. Pass the whole packet to `decrypt` with the same key and the same associated data. The associated data is authenticated and stays outside the packet. It defaults to an empty byte array.

```jvav
import std.cryptography
import std.memory.buffer

fun example(): string {
    val cipher = try chacha20_poly1305.create()
    val header = "message-v1".to_utf8()
    val packet = try cipher.encrypt("Hello", header)
    val data = try cipher.decrypt(packet, header)
    return try data.to_utf8()
}
```

`create()` generates a fresh key of the largest supported size. For an existing key, pass a `secret_bytes` to the constructor, for example `chacha20_poly1305(key)`. Reserve a separate key for each cipher and nonce policy. Keep the key unchanged while it is in use.

| Cipher | Key bytes | Explicit nonce bytes | Automatic packet prefix | Automatic overhead |
| --- | ---: | ---: | --- | ---: |
| `aes_gcm` | 16 or 32 | 12 | Random nonce | 28 |
| `aes_gcm_siv` | 16 or 32 | 12 | Random nonce | 28 |
| `aes_ccm` | 16 | 12 | Jvav v1 marker and salt | 48 |
| `sm4_gcm` | 16 | 12 | Random nonce | 28 |
| `sm4_ccm` | 16 | 12 | Jvav v1 marker and salt | 48 |
| `chacha20_poly1305` | 32 | 12 | Jvav v1 marker and salt | 48 |
| `xchacha20_poly1305` | 32 | 24 | Random nonce | 40 |

All packet sizes are in bytes. Every packet ends in a full 16-byte tag. The complete packet must fit a `byte[]` of at most 2,147,483,647 bytes. Both CCM profiles allow at most 16,777,215 plaintext bytes. Bound untrusted packet lengths before allocating.

## Interoperating with a nonce-based protocol

`encrypt_with_nonce(nonce, message, aad)` returns `nonce || ciphertext || tag` for every cipher. The same layout applies to automatic AES-GCM, SM4-GCM, AES-GCM-SIV and XChaCha20-Poly1305 packets. Use the corresponding [span primitives](primitives/README.md) when the protocol carries its nonce separately. The [SM4 primitives](primitives/sm4.jvav) use the parameters in [RFC 8998, Appendix A](https://www.rfc-editor.org/rfc/rfc8998.html#appendix-A). For the extended nonce construction see [XChaCha20-Poly1305](primitives/xchacha20_poly1305.jvav) and [the XChaCha draft](https://datatracker.ietf.org/doc/html/draft-irtf-cfrg-xchacha-03#section-2).

Use every caller-managed nonce only once per key across all senders and restarts. For [ChaCha20-Poly1305](https://www.rfc-editor.org/rfc/rfc8439.html#section-2.8) and [AES-CCM](https://www.rfc-editor.org/rfc/rfc3610.html#section-2.1), use a protocol that guarantees uniqueness, such as a persistent sequence with disjoint ranges for each writer.

Limit automatic AES-GCM and SM4-GCM to 2³² encryptions per key across all writers. The basic cipher object keeps no shared usage counter. See [NIST SP 800-38D, sections 8.2 and 8.3](https://csrc.nist.gov/pubs/sp/800/38/d/final). For [AES-GCM-SIV](https://www.rfc-editor.org/rfc/rfc8452.html#section-9), keep choosing fresh nonces even though the algorithm provides some protection against accidental reuse.

## Automatic AES-CCM, SM4-CCM and ChaCha20-Poly1305

These `encrypt` methods use a Jvav-specific packet. Each encryption derives a one-message key and nonce from a fresh 24-byte random salt. Writers sharing a key need no shared in-memory counter.

| Offset | Length | Value |
| ---: | ---: | --- |
| 0 | 6 | ASCII `JvavAE` |
| 6 | 1 | Version byte `01` |
| 7 | 1 | Algorithm byte `01` for AES-128-CCM, `02` for ChaCha20-Poly1305 or `03` for SM4-CCM |
| 8 | 24 | Salt from the system random source |
| 32 | Plaintext length | Ciphertext |
| End − 16 | 16 | Authentication tag |

1. Use the configured cipher and its expected marker. The marker is the first eight bytes including the version and algorithm.
2. Run [HKDF-SHA256](https://www.rfc-editor.org/rfc/rfc5869.html#section-2) with the original key as input key material, the 24-byte salt as salt and the marker as `info`. Request 28 bytes for either CCM mode or 44 bytes for ChaCha20-Poly1305.
3. Take the first 16 or 32 bytes as the message key and the remaining 12 bytes as the nonce. Pass the caller's associated data unchanged to the AEAD.
4. The key derivation binds both the marker and salt. Accept plaintext only after checking the entire tag.

`decrypt` also accepts packets created with `encrypt_with_nonce`. A caller-supplied 12-byte nonce can start with the same marker. If both interpretations fit and the derived-key check fails, the original nonce layout still requires an independently valid tag under the original key.

### Interoperability examples

Both examples encrypt the UTF-8 bytes of `Hello` with associated data `header` and salt `202122232425262728292a2b2c2d2e2f3031323334353637`. All other values are hexadecimal. The keys and fixed inputs below are for testing only.

| Field | AES-128-CCM | ChaCha20-Poly1305 |
| --- | --- | --- |
| Original key | `000102030405060708090a0b0c0d0e0f` | `000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f` |
| Marker | `4a76617641450101` | `4a76617641450102` |
| Message key | `7a82ab95b0482cd99f69839aab873a63` | `060f5cdad3f143e81eee6f9d02cf1fb18a4e39426b901abb43b70c0b47051940` |
| Nonce | `30e2df198db547e3d5058a9d` | `47b3b1898e831d38c60a920e` |
| Ciphertext and tag | `eb511b953705c594995acf432116c5845c6618ef22` | `627c2e3b446c5b4a4dbd4215f297dc2ca2514b92dd` |

The [packet tests](../../mamba/tests/crypto/verify_aead_packets.py) check these values against fixtures generated with Python HMAC and OpenSSL EVP. The XChaCha20-Poly1305 tests include an optional comparison with a locally installed libsodium.

## Failure and key lifetime

`decrypt` returns a `secret_bytes` after authentication. A tag mismatch throws `crypto_error.authentication_failed`. Invalid lengths, invalid keys and random source failures throw `invalid_length`, `invalid_key` and `random_failed` respectively. Use `try_decrypt(packet, aad)` for a nullable result. It returns `null` on failure and a present, zero-length secret for a valid empty message.

`cipher.clear()` wipes the shared key and invalidates every cipher using that same `secret_bytes`. Both `cipher.was_cleared` and `key.was_cleared` remain true even if an alias writes new bytes into the old storage. Create a new key object to resume encryption. A separately copied key or previously decrypted plaintext has its own lifetime.
