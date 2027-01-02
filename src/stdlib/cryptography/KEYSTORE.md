# Password-protected PKCS #12 key stores

Use `std.cryptography.keystore` on hosted targets to keep private keys and X.509 certificates under case-sensitive aliases. On desktop, `std.cryptography.keystore.files` adds file loading and saving.

```jvav
import std.cryptography
import std.cryptography.keystore
import std.cryptography.keystore.files

fun save_recipient(destination: string_view, password: secret_bytes, recipient: hybrid_encryption) {
    val store = key_store.create()
    try store.set("server", recipient)
    try store.save(destination, password)
}

fun load_recipient(source: string_view, password: secret_bytes): hybrid_encryption {
    val store = try open_key_store(source, password)
    return try store.get_hybrid_encryption("server")
}
```

For in-memory exchange, use `store.export_pkcs12(password)` and `key_store.from_pkcs12(bytes, password)`. Changes stay in memory until export or save. The store never retains the password. To change it, load with the old password and save with the new one.

## Managing entries

| Operation | Effect |
| --- | --- |
| `store.set(name, key)` | Replaces the entire entry with a snapshot of a supported [PKCS #8 key](KEY_FORMATS.md). |
| `store.set(name, key, leaf)` | Replaces the entry with a key and matching [certificate](x509/README.md). |
| `store.set_pkcs8(name, der, leaf)` | Copies and validates unencrypted DER from `secret_bytes`. The leaf is optional. |
| `store.set_certificate(name, leaf)` | Adds or replaces a certificate, keeping a matching key if present. |
| `store.get_certificate(name)` | Returns the certificate without establishing trust. |
| `store.get_pkcs8(name)` | Returns an independent, unencrypted private key in `secret_bytes`. |
| `store.remove(name)` | Removes the key and certificate together. Returns false for an unknown alias. |
| `store.clear()` | Releases all stored secrets. Earlier snapshots remain independent. |

Use `get_ed25519`, `get_x25519`, `get_ecdh`, `get_ecdsa`, `get_sm2`, `get_rsa`, `get_ml_dsa`, `get_slh_dsa`, `get_ml_kem` or `get_hybrid_encryption` for typed private keys. Missing or incompatible keys raise `crypto_error.invalid_key`. Failed replacements preserve the previous entry.

A hybrid recipient uses a standard ML-KEM private key. The default cipher is AES-256-GCM. Jvav records ChaCha20-Poly1305 in an optional bag attribute with OID `2.25.126257953714820816715014353091148846322`. External tools can discard the attribute. Supply `get_hybrid_encryption(name, cipher)` when the application specifies the cipher separately.

Enumerate aliases with `size()` and `name_at(index)` for indices in `[0, size())`. Order can change after export. Check individual aliases with `contains`, `has_private_key` and `has_certificate`. Aliases must be nonempty BMP text without NUL, up to 3072 UTF-8 bytes. Unnamed imports use the local key identifier in lowercase hex, or `entry-N` with a one-based entry number. Alias collisions and contradictory key identifiers are rejected.

## Format and protection

The writer uses [PKCS #12 v3](https://www.rfc-editor.org/rfc/rfc7292.html) with definite lengths. It authenticates the safe contents with SHA-256 MacData, encrypts each private key as a shrouded key bag and encrypts the certificate collection separately. [PBES2](https://www.rfc-editor.org/rfc/rfc8018.html) uses PBKDF2-HMAC-SHA256, AES-256-CBC, fresh 16-byte salts and fresh 16-byte IVs. Private-key aliases and local key identifiers remain visible.

- Supply a strong UTF-8 password as `secret_bytes`, up to 65535 bytes. For interoperability use the same normalization on both sides and avoid embedded NUL. The optional `iterations` argument to save and export defaults to 600000 for each derivation. The accepted range is 1 through 10000000. Low counts are for compatibility.
- Import verifies the MAC before processing safe bags. Missing MACs and incorrect passwords raise `crypto_error.authentication_failed`. Imports accept SHA-256/384/512 MacData and the [PBES2 variants](KEY_FORMATS.md#password-protection) supported by the key format API. Legacy PBE, cleartext private keys in unencrypted contents and unsupported bag types are rejected. Unrecognized bag attributes are discarded.
- The limit is 16 MiB per encoded store and 4096 aliases. The underlying key and certificate format limits also apply. File errors propagate unchanged. Save writes a fresh sibling file, closes it and publishes it by a single rename. Use a private directory and coordinate concurrent writers.
- Key store references share mutations. Keep a store and its inputs stable during calls. Certificate import and key pairing do not establish identity, validity or trust. Verify the certificate path separately.
