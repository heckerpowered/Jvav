# SM2, SM3 and SM4

Import `std.cryptography` for the application APIs. Text is encoded as UTF-8. For binary protocols, pass the exact bytes used by the other endpoint. SM2 and the SM4 packet classes require a hosted target.

## Sign and verify with SM2 and SM3

```jvav
import std.cryptography

fun check_signature(): bool {
    val signer = try sm2.create()
    val signature = try signer.sign("invoice 42", "sender@example.org")
    val verifier = try key_format.sm2_from_spki(try signer.export_spki())
    signer.clear()
    return verifier.verify("invoice 42", signature, "sender@example.org")
}
```

Authenticate the public key before relying on a successful verification. The signer and verifier must agree on the identity. SM2 hashes the identity, curve parameters and public key into a prefix before hashing the original message. Supply the original message once. The default identity is `1234567812345678`. If a protocol supplies a different one, pass it explicitly. Identities may be empty and can contain up to 8191 UTF-8 bytes. The identity stays outside the DER signature.

`sign` and `sign_data` produce a DER sequence of two positive integers. `sm2_public_key.verify`, `verify_data` and `sm2.verify_data(point, data, signature, identity)` return false for invalid signatures, including noncanonical DER. Key creation, signing and encryption use fresh system randomness. A random source failure throws `crypto_error.random_failed`.

The only supported curve is [curveSM2](https://www.rfc-editor.org/rfc/rfc8998.html#section-3.2.1). The raw point contains `04`, then two 32-byte big-endian coordinates. `sm2_public_key.from_point` validates and copies the point. `sm2.from_private_key` shares the supplied 32-byte big-endian scalar, which must lie between 1 and the group order minus 2 inclusive. Keep both fields unchanged. Clearing the key through any alias invalidates its private operations. Independent exports and public points remain usable. See [Saving and loading keys](KEY_FORMATS.md) for SPKI, SEC 1, PKCS #8 and PEM.

## Encrypt to a recipient

```jvav
import std.cryptography

fun exchange(): secret_bytes {
    val recipient = try sm2.create()
    val packet = try recipient.public_key.encrypt("hello")
    return try recipient.decrypt(packet)
}
```

Use a separate key pair for encryption. Anyone who has the public key can create a ciphertext. Authenticate the sender separately when needed. The plaintext must be nonempty. Agree on the encoding before sending and pass the same `sm2_ciphertext_format` at both ends.

| Format | Packet |
| --- | --- |
| `der` (default) | DER SEQUENCE of two INTEGER coordinates, the 32-byte SM3 checksum as an OCTET STRING and the encrypted message as an OCTET STRING |
| `c1_c3_c2` | 65-byte uncompressed ephemeral point, 32-byte checksum and encrypted message |

The default matches the [GM/T 0009 encoding used by OpenSSL](https://github.com/openssl/openssl/blob/master/test/sm2_internal_test.c). Decryption validates the point and checksum before returning plaintext in `secret_bytes`. Bound packet sizes before allocation. `try_decrypt` returns null on failure, including a cleared key or a malformed packet.

## Hash and authenticate

`sm3.hash_data(data)` returns a 32-byte digest. Use `hmac_sm3.hash_data(key, data)` and `hmac_sm3.verify_data(key, data, tag)` for a shared secret key and a full 32-byte authentication tag. A cleared HMAC key throws `crypto_error.invalid_key`.

```jvav
import std.cryptography

fun digest_parts(first: byte[], second: byte[]): byte[] {
    var hash = sm3.create()
    hash.append_data(first)
    hash.append_data(second)
    return hash.get_hash_and_reset()
}
```

`get_current_hash()` leaves the state intact. `reset()` discards the transcript. The total input must stay below 2⁶¹ bytes.

For incremental authentication, call `hmac_sm3.create(key)`. Append data in the same way, then use `get_hash_and_reset()` or `verify_and_reset(tag)`. Verification starts a new message even after a mismatch. Each copy retains its own keyed state, independent of the original key. Call `clear()` to wipe a transcript and its key.

## Authenticate and encrypt with SM4

Use `sm4_gcm.create()` or `sm4_ccm.create()` for a new key, or construct the cipher with an existing 16-byte `secret_bytes`. Both modes authenticate the associated data and append a full 16-byte tag. `encrypt` generates a 12-byte nonce for GCM. For CCM it uses the Jvav packet with a fresh salt and HKDF-SHA256. See [Authenticated encryption packets](AEAD.md) for the wire formats, size limits and per-key usage limits.

For protocols carrying an explicit nonce, `encrypt_with_nonce(nonce, message, aad)` returns `nonce || ciphertext || tag`. The nonce must be 12 bytes and unique for every encryption under that key. Reserve one key per mode and nonce policy. Pass the full packet and the same associated data to `decrypt`.

## Span APIs

| Import | Operations |
| --- | --- |
| [`std.cryptography.primitives.sm2`](primitives/sm2.jvav) | Key generation, validation, public derivation, raw signatures (32-byte `r` followed by 32-byte `s`) with explicit identity bytes, and encryption in `C1`, `C3`, `C2` order |
| [`std.cryptography.primitives.sm3`](primitives/sm3.jvav) | One-shot and incremental SM3 and HMAC-SM3. Wipe keyed state with `clear()` after use. |
| [`std.cryptography.primitives.sm4`](primitives/sm4.jvav) | SM4-GCM and SM4-CCM with separate nonces and a tag appended to the ciphertext as in [RFC 8998 Appendix A](https://www.rfc-editor.org/rfc/rfc8998.html#appendix-A). Raw block operations use 16 bytes and provide no authentication. |

The [native vector tests](../../mamba/tests/crypto/verify_sm.py) cover standard examples, invalid input, storage lifetime and optional OpenSSL interoperability. The runtime has no OpenSSL dependency.
