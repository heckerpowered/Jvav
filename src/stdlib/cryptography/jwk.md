# JSON Web Keys

Import `std.cryptography` and `std.cryptography.jwk` on hosted targets. This module reads and writes [JWK and public JWK Sets](https://www.rfc-editor.org/rfc/rfc7517.html). It handles key material and identifiers. Applications choose the cryptographic operation and authenticate the source of each key.

```jvav
import std.cryptography
import std.cryptography.jwk

fun exchange(): bool {
    val signer = try ed25519.create()
    val public_text = try json_web_key.export_public(signer)
    val id = try json_web_key.thumbprint(public_text)

    val keys = json_web_key_set()
    try keys.add(public_text, id)
    val received = try json_web_key_set.parse(keys.to_string())
    val selected = received.find(id) ?: return false
    val public_key = try json_web_key.import_ed25519_public(selected)
    val signature = try signer.sign("hello")
    return ed25519.verify_data(public_key, "hello", signature)
}

fun main(): int {
    try { return exchange() ? 0 : 1 }
    catch { return 2 }
}
```

## Import and export

Pass UTF-8 text, a byte array, a byte span or `secret_bytes` to the import operations. Public imports reject private fields. Private imports check that each public component matches its private counterpart. For the asymmetric keys below, `json_web_key.export_public(pair)` returns a string and `json_web_key.export_private(pair)` returns `secret_bytes`.

| JWK | Private import | Public import and result |
| --- | --- | --- |
| [OKP](https://www.rfc-editor.org/rfc/rfc8037.html), Ed25519 | `import_ed25519` | `import_ed25519_public` returns 32 verification bytes |
| OKP, X25519 | `import_x25519` | `import_x25519_public` returns 32 agreement bytes |
| [EC](https://www.rfc-editor.org/rfc/rfc7518.html#section-6.2), P-256, P-384 or P-521 | `import_ecdsa` | `import_ecdsa_public` returns `ecdsa_public_key` |
| EC, same curves | `import_ecdh` | `import_ecdh_public` returns an uncompressed point including the 04 prefix |
| [RSA](https://www.rfc-editor.org/rfc/rfc7518.html#section-6.3) | `import_rsa` | `import_rsa_public` returns `rsa_public_key` |
| [AKP](https://www.rfc-editor.org/rfc/rfc9964.html), ML-DSA-44, ML-DSA-65 or ML-DSA-87 | `import_ml_dsa` | `import_ml_dsa_public` returns the encoded public key bytes |

Use `export_public` for typed public keys and verifiers. For raw public bytes use `export_ed25519_public`, `export_x25519_public`, `export_ecdh_public` or `export_ml_dsa_public`. For a symmetric `oct` key use `import_symmetric` and `export_symmetric`. Both return `secret_bytes`.

**Private and symmetric JWK exports are plaintext.** Keep them in secret storage and protect them before saving or transmitting. Calling `to_utf8()` on a secret creates an independent string that `clear()` cannot wipe. Secret inputs are accessed in place during parsing. The decoded key has independent storage. Treat all metadata, including custom properties, as public.

```jvav
import std.cryptography
import std.cryptography.jwk

fun restore(key: ed25519): ed25519 {
    val encoded = try json_web_key.export_private(key)
    val imported = try json_web_key.import_ed25519(encoded)
    encoded.clear()
    return imported
}
```

## Supported profile

- Base64url fields require the URL-safe alphabet, no padding and zero unused bits. JSON names must be unique after decoding escapes. Each JWK is limited to 65,536 UTF-8 bytes, 128 object members and array elements in total, and eight levels of nesting.
- NIST coordinates and scalars are fixed-width big-endian values of 32, 48 or 66 bytes. X25519 public values must be canonical and pass the agreement key check.
- RSA requires minimal unsigned integers, a 2048–8192-bit modulus and a public exponent fitting in `uint64`. Private import requires two balanced primes and all CRT fields (`p`, `q`, `dp`, `dq`, `qi`) alongside `d`. Primality checks use the system random source.
- ML-DSA requires `alg` and `pub`. Its private `priv` value is the original 32-byte seed. A key imported only from expanded private bytes cannot export a private JWK.
- The reader checks `alg`, `use` and `key_ops` for compatibility when present. Single-key exports contain only the required key fields. Retain and enforce application restrictions separately, including the specific algorithm expected by the protocol. Certificate-bound JWKs with `x5c`, `x5u`, `x5t` or `x5t#S256` require separate certificate processing and are rejected.
- Unsupported or malformed input, invalid key material, a cleared secret or an absent required seed throws `crypto_error.invalid_key`. Failure to draw randomness for RSA parameter validation throws `crypto_error.random_failed`.

## Thumbprints and public sets

`json_web_key.thumbprint(data)` returns the unpadded Base64url [SHA-256 thumbprint](https://www.rfc-editor.org/rfc/rfc7638.html). The public and private encodings of an asymmetric key have the same thumbprint. Optional metadata such as `kid` is excluded. A symmetric thumbprint depends directly on the secret key, so keep it private.

`json_web_key_set.parse(data)` validates every entry. A set can contain up to 128 public keys and 1 MiB of UTF-8. Any unsupported entry, private key, symmetric key or repeated explicit `kid` rejects the set. `add(data, kid)` adds a public JWK and optionally supplies a missing ID. `find(kid)` matches IDs exactly and returns a complete public JWK or null. `at(index)` uses zero-based insertion order and throws `invalid_key` for a missing entry. `to_string()` keeps the individual keys' metadata and omits set-level extensions.

## Native checks

Run `python3 -B src/mamba/tests/crypto/verify_jwk.py build/mamba -O2` with a compiler that embeds this module. The offline vectors cover RFCs 5903, 7517, 7638, 8037 and 9964. When Node.js 18 or newer is available, the suite also checks two-way JWK conversion with its native crypto API.
