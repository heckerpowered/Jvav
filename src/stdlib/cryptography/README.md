# Application cryptography

Use `import std.cryptography` on hosted native LLVM targets. These APIs manage output buffers. For example, `sha256.hash_data(text)` returns a `byte[]` digest.

If you already have input and output buffers, import the corresponding [primitive module](primitives/README.md). For example, `std.cryptography.primitives.sha2` provides `sha256(dst, data)`. The application types and the primitive functions have separate imports so callers can choose which names are in scope.

Save this example as `main.jvav`. It prints the SHA-256 digest of `abc` in lowercase hex and the recovered message.

```jvav
import std.cryptography
import std.io

fun main(): int {
    if (!println(sha256.hash_data("abc").to_hex())) return 1
    try {
        val cipher = aes_gcm.create()
        val packet = cipher.encrypt("你好，Jvav")
        val text = cipher.decrypt(packet).to_utf8()
        if (!println(text)) return 2
    } catch { return 3 }
    return 0
}
```

On macOS or Linux, run these commands from the repository root with an LLVM-enabled build.

```sh
build/project -O2 -c main.jvav -o main.o
cc main.o -o demo
./demo
```

## Hashes and message authentication

```jvav
import std.cryptography

fun digest(): string = sha256.hash_data("abc").to_hex()

fun check_message(): bool {
    val key = try random_number_generator.get_secret_bytes(32)
    val tag = hmac_sha256.hash_data(key, "hello")
    return hmac_sha256.verify_data(key, "hello", tag)
}
```

`digest()` returns `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`. Keep a MAC key secret. Share it only with the intended participants.

## Authenticated encryption

```jvav
import std.cryptography
import std.memory.buffer

fun encrypted_message(): string {
    val cipher = try aes_gcm.create()
    val header = "message-v1".to_utf8()
    val packet = try cipher.encrypt("你好", header)
    val plaintext = try cipher.decrypt(packet, header)
    return try plaintext.to_utf8()
}
```

- `aes_gcm.create()` generates a fresh 32-byte key. Use `aes_gcm(key)` for an existing 16- or 32-byte key. Keep the key separate from the packet. Recreating a cipher with `create()` generates a different key.
- `encrypt(plaintext)` uses empty associated data. If you supply `aad`, pass exactly the same bytes to `decrypt(packet, aad)`. The packet contains the 12-byte nonce, ciphertext and 16-byte authentication tag in that order. Associated data is authenticated and stays outside the packet. An empty plaintext gives a valid 28-byte packet.
- Automatic AES-GCM nonces come from the system random source. Limit use to at most 2³² encryptions per key across all writers, including other processes and devices. Use a separate key for the explicit nonce method. See [NIST SP 800-38D, sections 8.2 and 8.3](https://csrc.nist.gov/pubs/sp/800/38/d/final).
- For protocols that supply a unique 12-byte nonce per encryption under a key, call `encrypt_with_nonce(nonce, plaintext, aad)`. All three ciphers return the same packet layout and use `decrypt(packet, aad)`. For [ChaCha20-Poly1305](https://www.rfc-editor.org/rfc/rfc8439.html#section-2.8) use a protocol-managed sequence such as a counter. Never repeat a nonce for the same key, including after a restart.
- [TLS records](primitives/README.md) have their own nonce and framing rules. Use the underlying `*_seal` and `*_open` APIs for those records.

| Cipher | Key bytes | Maximum plaintext bytes per packet | Nonce |
| --- | ---: | ---: | --- |
| `aes_gcm` | 16 or 32 | 2³⁶ − 32 | Automatic or explicit |
| `aes_ccm` | 16 | 2²⁴ − 1 | Explicit |
| `chacha20_poly1305` | 32 | (2³² − 1) × 64 | Explicit |

Each cipher's `create()` generates a key of the largest supported size. All lengths must also fit the target and its available memory.

## Inputs, results and lifetime

Pass `byte[]`, `secret_bytes`, UTF-8 text, or a byte span directly to synchronous message operations. They borrow the input for the duration of the call. Use `sha256.hash_data(span<view byte>(raw))` for a fixed array. Existing `uint8` arrays and spans are also accepted. Text preserves embedded zeros and excludes a terminator.

Use `byte[]` for digests, tags, signatures, public keys, nonces, ciphertext, associated data and public HKDF parameters. Use `secret_bytes` for private keys, seeds, HMAC keys, HKDF input key material and results, and shared secrets. Authenticated decryption returns `secret_bytes`.

| Operation | Result |
| --- | --- |
| `byte[](n)`, `copy_of(input.bytes)` | A zero-filled array or an independent copy. Import `std.memory.buffer` for the copy and the array extensions. |
| `as_bytes(message)` | Shares a `byte[]` or copies text, a legacy array or a byte span. |
| `secret_bytes.create(n)`, `secret_bytes.copy_from(input.bytes)`, `secret_bytes.from_array(raw)` | Zero-filled or independently copied secret storage. |
| `secret_bytes.from_utf8(text)`, `secret_bytes.from_hex(text)` | Secret bytes from text. Hex accepts pairs of upper- or lowercase digits without separators. |
| `value.size()`, `value.to_hex()`, `value.to_utf8()` | Byte count, lowercase hexadecimal string or strictly decoded UTF-8 text. |
| `value.fixed_time_equals(other)` | Compares all bytes when lengths match. Lengths are public. |
| `random_number_generator.get_bytes(n)`, `random_number_generator.get_secret_bytes(n)` | Fresh system randomness in a `byte[]` or a `secret_bytes` allocation. |
| `random_number_generator.fill(destination)` | Fills a `byte[]`, `secret_bytes` or writable span. If the system request fails, the entire destination is wiped before `random_failed` is thrown. |

Assigning either type shares its allocation. Key objects retain their inputs. Keep keys unchanged throughout use. For low-level calls, `value.bytes` and `value.writable` borrow the same storage. Keep a named owner alive while using either span.

The last owner of a `secret_bytes` allocation wipes it before freeing it. `secret.clear()` wipes shared contents immediately, including through aliases. Discard all aliases and any key object using them after clearing. Ordinary arrays, strings created by conversions, independent copies, stack slots and registers have separate lifetimes. Avoid converting secrets to strings for logging.

## Hashing and key derivation

```jvav
import std.cryptography

fun incremental_example(): bool {
    var hash = sha256.create()
    hash.append_data("a")
    val first = hash.get_current_hash()
    hash.append_data("bc")
    val all = hash.get_hash_and_reset()
    return first.fixed_time_equals(sha256.hash_data("a")) && all.fixed_time_equals(sha256.hash_data("abc"))
}
```

| Operation | Algorithms |
| --- | --- |
| `hash_data(data)`, `create()` for incremental hashing | `sha224`, `sha256`, `sha384`, `sha512`, `sha512_224`, `sha512_256` |
| `hash_data(data)` | `sha3_224`, `sha3_256`, `sha3_384`, `sha3_512` |
| `hash_data(data, length)` | `shake128`, `shake256` |
| `hash_data(key, data)`, `verify_data(key, data, tag)` | `hmac_sha256`, `hmac_sha384`, `hmac_sha512` with full-length tags |
| `derive_key(ikm, length, salt, info)` | `hkdf_sha256` up to 8160 bytes, `hkdf_sha384` up to 12240 bytes |

All lengths are byte counts. Copy an incremental hash to continue on different suffixes. `reset()` wipes the pending state. Call it before discarding a partial transcript that may contain sensitive input.

[HKDF](https://www.rfc-editor.org/rfc/rfc5869.html) runs Extract and Expand. Supply high-entropy input key material. Both `salt` and `info` default to empty bytes. A named argument such as `hkdf_sha256.derive_key(secret, 32, info: context)` lets the protocol specify the context separately.

## Signatures and key agreement

Use [`ml_dsa`](ml_dsa.jvav) on hosted targets for post-quantum signatures. Verification takes the public key alone. For a complete authenticated connection, use the [TLS or HTTPS client](../network/README.md#reuse-configuration).

```jvav
import std.cryptography

fun signed_text(): bool {
    val key = try ml_dsa.create()
    val signature = try key.sign_data("你好", "app")
    return ml_dsa.verify_data(key.public_key, "你好", signature, "app")
}
```

`create()` defaults to ML-DSA-65. Select `ml_dsa_algorithm.ml_dsa_44` or `ml_dsa_algorithm.ml_dsa_87` explicitly for the other parameter sets. Restore a signing key with `ml_dsa.from_seed(seed, algorithm)` using a secret 32-byte seed. Signing draws fresh randomness. The optional context defaults to empty, takes at most 255 UTF-8 bytes and must match on verification. Keep the expanded private key secret and clear it when retired.

```jvav
import std.cryptography

fun signed_message(): bool {
    val signer = try ed25519.create()
    val public_key = try signer.public_key()
    val signature = try signer.sign_data("hello")
    return ed25519.verify_data(public_key, "hello", signature)
}
```

- `ed25519(seed)` takes a 32-byte seed. `sign_data` returns a 64-byte signature. Verification needs only the 32-byte public key.
- `ecdsa.verify_data(public_key, data, signature, curve)` takes an uncompressed point and a DER signature. `named_curve.p256`, `.p384` and `.p521` use SHA-256, SHA-384 and SHA-512 respectively. P-256 is the default.
- `rsa_public_key(modulus, exponent).verify_data(data, signature, hash, padding)` takes a minimal unsigned big-endian modulus. The supported `rsa_hash` variants are `sha256`, `sha384` and `sha512`. Select `rsa_signature_padding.pss` or `.pkcs1` as specified by the protocol. The defaults are SHA-256 and PSS.
- ECDSA and RSA offer verification only. Use `verify_hash` with an existing SHA-256, SHA-384 or SHA-512 digest to avoid hashing it twice.

```jvav
import std.cryptography

fun agreement(): bool {
    val alice = try x25519.create()
    val bob = try x25519.create()
    val alice_public = try alice.public_key()
    val bob_public = try bob.public_key()
    val a = try alice.derive_raw_secret(bob_public)
    val b = try bob.derive_raw_secret(alice_public)
    return a.fixed_time_equals(b)
}

fun encapsulation(): bool {
    val recipient = try ml_kem.create()
    val sent = try recipient.public_key.encapsulate()
    val received = try recipient.decapsulate(sent.ciphertext)
    return received.fixed_time_equals(sent.shared_secret)
}
```

Authenticate peer keys and feed raw shared secrets to the protocol's key derivation function. The examples keep both peers in one process to show the matching results.

- `x25519(private_key)` takes exactly 32 bytes. Agreement rejects an all-zero shared secret.
- `ecdh.create(curve)` and `ecdh.from_private_key(private_key, curve)` return a NIST key pair with `public_key` and `derive_raw_secret(peer_public_key)`. P-256 is the default. The private scalar is fixed-width and big-endian.
- `ml_kem.create()` defaults to `ml_kem_algorithm.ml_kem_768`. The other choices are `.ml_kem_512` and `.ml_kem_1024`. Send the authenticated `recipient.public_key.encoded` bytes to the sender, who can reconstruct `ml_kem_public_key(algorithm, encoded)`. Send only `sent.ciphertext` back. [FIPS 203](https://csrc.nist.gov/pubs/fips/203/final) decapsulation produces a secret even for a rejected ciphertext of the expected length. Use the protocol's authentication step to confirm the exchange.

## Failure handling

`try` before a call propagates the error. Catch the specific `crypto_error` value when recovery is possible.

```jvav
import std.cryptography

fun authentic(cipher: aes_gcm, packet: byte[]): bool {
    try {
        val plaintext = cipher.decrypt(packet)
        return true
    } catch (crypto_error.authentication_failed) {
        return false
    } catch (crypto_error.invalid_length) {
        return false
    }
}
```

MAC and signature verification return `false` on mismatch. Authenticated decryption returns plaintext only after verification. Handle an invalid tag separately from a valid empty message.

| Error | Meaning |
| --- | --- |
| `invalid_hex`, `invalid_utf8` | Malformed encoded input. |
| `invalid_length` | Invalid nonce or packet length, excessive payload or excessive HKDF output. |
| `invalid_key` | Unsupported key length or invalid key material for the operation. |
| `random_failed` | Random generation failed. Discard the output. |
| `authentication_failed` | A well-sized packet could not be authenticated with the supplied key and associated data. |

The native allocator stops execution on allocation failure. Bound untrusted sizes before allocating. The [native vector tests](primitives/README.md#native-vector-tests) exercise these APIs, including simulated randomness failures. The implementations are experimental. Only the underlying functions marked `constant_time` pass through that checker.

On Linux, link against a libc providing `getentropy`. On macOS, `libSystem` provides CommonCrypto’s `CCRandomGenerateBytes`. On Windows, link `Bcrypt.lib` for `BCryptGenRandom`.
