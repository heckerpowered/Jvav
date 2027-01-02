# Saving and loading keys

Import `std.cryptography` on hosted targets. This example sends a message through a separately imported public key, then decrypts it after loading a saved private key.

```jvav
import std.cryptography

fun round_trip(password: secret_bytes): secret_bytes {
    val recipient = try hybrid_encryption.create()
    val public_key = try recipient.export_public_key()
    val saved = try recipient.export_encrypted_private_key(password)
    recipient.clear()

    val sender = try hybrid_public_key.import_public_key(public_key)
    val packet = try sender.encrypt("hello")
    val restored = try hybrid_encryption.import_encrypted_private_key(saved, password)
    return try restored.decrypt(packet)
}
```

Authenticate the public key before using it. A hybrid key stores its ML-KEM parameter set. The packet cipher is an application setting. Both imports accept a `cipher` argument, defaulting to `aead_algorithm.aes_256_gcm`. Pass `aead_algorithm.chacha20_poly1305` to both for the other packet suite.

## Common operations

The following table uses Ed25519 as an example. Other import prefixes are `x25519`, `ecdh`, `ecdsa`, `sm2`, `rsa`, `ml_dsa`, `slh_dsa`, `ml_kem` and `hybrid`.

| Export | Result | Import |
| --- | --- | --- |
| `key.export_spki()` | Public DER as `byte[]` | `key_format.ed25519_from_spki(data)` |
| `key.export_spki_pem()` | PUBLIC KEY as `string` | `key_format.ed25519_from_spki_pem(text)` |
| `key.export_pkcs8()` | Private DER as `secret_bytes` | `key_format.ed25519_from_pkcs8(data)` |
| `key.export_pkcs8_pem()` | PRIVATE KEY as `secret_bytes` | `key_format.ed25519_from_pkcs8_pem(text)` |
| `key.export_encrypted_pkcs8(password)` | Encrypted DER as `byte[]` | `key_format.ed25519_from_encrypted_pkcs8(data, password)` |
| `key.export_encrypted_pkcs8_pem(password)` | ENCRYPTED PRIVATE KEY as `string` | `key_format.ed25519_from_encrypted_pkcs8_pem(text, password)` |

Unencrypted private exports use independent wipe-on-release storage. Calling `to_utf8()` or `to_hex()` creates an immutable copy outside that storage. PEM input accepts a string or byte sequence, including `secret_bytes`. Each key import accepts a single block with matching boundaries and canonical Base64. DER keys are limited to 64 KiB and key PEM input to 128 KiB.

SPKI imports for Ed25519, X25519, ECDH and ML-DSA return raw `byte[]`. Other imports return the corresponding public-key object. Use `key_format.public_algorithm(data)` and `key_format.private_algorithm(data)` for envelope identification. Typed imports validate the key material and check embedded public keys. `key_format.public_key_info_from_pkcs8(data)` validates a private key and derives its SPKI. None of these operations establish who owns the key.

### Handling rejected keys

`key_format.try_import<T>` accepts private PKCS #8 DER in `secret_bytes`, encrypted PKCS #8 DER in a byte array with a password, or public SPKI DER in a byte array. Select an appropriate private or public object as `T`. An invalid encoding, wrong type or wrong password gives null. Errors from unavailable system services still propagate. Use the throwing imports when the application needs the reason.

```jvav
import std.cryptography

fun verify_document(public_der: byte[], message: byte[], signature: byte[]): bool {
    val verifier = (try key_format.try_import<ed25519_verifier>(public_der)) ?: return false
    return verifier.verify(message, signature)
}
```

For an agreement key call `key_format.try_import(key_algorithm.x25519, public_der)` or specify the exact NIST curve to obtain validated raw bytes. A generic hybrid import defaults to AES-256-GCM. Use `hybrid_public_key.try_import_public_key` and `hybrid_encryption.try_import_encrypted_private_key` to select the other supported cipher.

### Password protection

The password is a `secret_bytes` byte string. For text, agree on the same UTF-8 encoding and normalization at each end. Encrypted exports use [PBES2](https://www.rfc-editor.org/rfc/rfc8018.html) with PBKDF2-HMAC-SHA256, a fresh 16-byte salt, AES-256-CBC and a fresh 16-byte IV. The default is 600000 iterations. An optional `iterations` argument selects the count. Import also accepts AES-128/192-CBC and HMAC-SHA1/384/512. The accepted range is 1 through 10000000 iterations with an 8–1024 byte salt. Low counts are for compatibility with existing keys.

CBC encryption provides no integrity protection. Authenticate stored files separately and avoid exposing decryption failures to remote senders. Wrong passwords and malformed decrypted keys throw `crypto_error.authentication_failed`. An unsupported or malformed outer format can fail before decryption.

### Raw and algorithm-specific formats

`export_raw_public_key()` and `export_raw_private_key()` return independent copies. Choose the matching raw import according to the table. For validated raw public bytes, use `key_format.import_raw_public_key(algorithm, data)`. To wrap them directly, use `key_format.export_spki(algorithm, data)`.

| Family | Raw public / private | Raw private import |
| --- | --- | --- |
| Ed25519 | Encoded point / 32-byte seed | `ed25519.from_seed` |
| X25519 | Encoded coordinate / 32 private bytes | `x25519.from_private_key` |
| ECDH, ECDSA | Uncompressed point / fixed-width big-endian scalar | `ecdh.from_private_key`, `ecdsa.from_private_key` with the curve |
| [SM2](SM.md) | 65-byte uncompressed point / 32-byte big-endian scalar | `sm2.from_private_key` |
| RSA | PKCS #1 DER RSAPublicKey / RSAPrivateKey | `key_format.rsa_from_pkcs1` |
| [SLH-DSA](SLH_DSA.md) | FIPS 205 public key / full private key | `slh_dsa.from_private_key` with the parameter set |
| ML-DSA, ML-KEM | FIPS public key / expanded private key | `ml_dsa.from_private_key`, `ml_kem.from_private_key` |
| Hybrid | ML-KEM public key / expanded private key | `hybrid_encryption.from_private_key` with the suite |

- Ed25519 and X25519 use [RFC 8410](https://www.rfc-editor.org/rfc/rfc8410.html) with absent algorithm parameters. PKCS #8 imports accept [OneAsymmetricKey](https://www.rfc-editor.org/rfc/rfc5958.html) with the optional public key. Attribute values are opaque and are discarded on typed import.
- P-256, P-384 and P-521 use `id-ecPublicKey` with a named curve. Select the intended role when importing and dedicate separate keys to signing and agreement. For standalone [SEC 1](https://www.rfc-editor.org/rfc/rfc5915.html), use `export_sec1()`, `key_format.ecdh_from_sec1` or `key_format.ecdsa_from_sec1`.
- SM2 uses `id-ecPublicKey` with curveSM2 (`1.2.156.10197.1.301`). Use `export_sec1()` and `key_format.sm2_from_sec1` for standalone ECPrivateKey. Keep separate key pairs for signing and encryption.
- RSA supports two-prime keys accepted by `rsa.from_parameters`. The public [PKCS #1](https://www.rfc-editor.org/rfc/rfc8017.html) import is `key_format.rsa_public_from_pkcs1`. Both key types provide `export_pkcs1()`.
- [SLH-DSA](https://www.rfc-editor.org/rfc/rfc9909.html#section-4) preserves the parameter set through the algorithm identifier. The parameters are absent. SPKI contains the raw public key in the BIT STRING. PKCS #8 contains the raw private key directly in the privateKey OCTET STRING. These imports use the twelve pure SLH-DSA identifiers. Select any message prehash separately when signing or verifying.
- [ML-DSA](https://www.rfc-editor.org/rfc/rfc9881.html) and [ML-KEM](https://www.rfc-editor.org/rfc/rfc9935.html) use the retained seed by default or the expanded key when no seed is available. `export_pkcs8(ml_private_key_format.both)` writes both forms. The explicit `seed` and `both` choices require a retained seed. Importing both forms verifies the entire expanded key against regeneration from the seed. Expanded ML-KEM and private RSA imports require fresh system randomness for validation.
