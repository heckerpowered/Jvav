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
build/mamba -O2 -c main.jvav -o main.o
cc main.o -o demo
./demo
```

## Choose an entry point

| Task | Start here |
| --- | --- |
| Encrypt a message with a shared key | [Authenticated packets](AEAD.md) with `aes_gcm.create()` and `cipher.encrypt(message)` |
| Encrypt to a recipient | [Hybrid encryption](#public-key-encryption) with `recipient.encrypt(message)` or `recipient.public_key.encrypt(message)`, or [HPKE](HPKE.md) for an agreed suite |
| Sign and encrypt to one or more recipients | [Jvav signed messages and replay tracking](messages.md) |
| Exchange ordered messages with a known peer | [Noise KK sessions](SECURE_SESSION.md) with pre-authenticated X25519 keys |
| Read a large file or encrypt a stream | [Stream hashing and segmented encryption](STREAMS.md) |
| Store a password verifier or encrypt with a password | [Argon2id and password encryption](passwords.md) |
| Derive a key for a file format or check a stored bcrypt record | [PBKDF2](#passwords-tokens-and-one-time-codes) and [scrypt and bcrypt](scrypt-bcrypt.md) |
| Use hash-based post-quantum signatures | [SLH-DSA](SLH_DSA.md) with SHA-2 or SHAKE |
| Exchange data with an SM2, SM3 or SM4 implementation | [SM algorithms](SM.md) |
| Sign a document or agree on a key | [Signatures and key agreement](#signatures-and-key-agreement) |
| Transfer a key | [DER, PEM and password-protected PKCS #8](KEY_FORMATS.md) or [JWK and JWKS](jwk.md) |
| Work with certificates and signing requests | [X.509 and CSR](x509/README.md) |
| Save private keys or certificates | [PKCS #12](KEYSTORE.md) or [system credential storage](system_store/README.md) |
| Rotate or destroy a live encryption key | [Managed AEAD keys](managed_key.md) with optional memory locking |

These formats have different framing rules. Agree on the packet format, algorithms and associated data with the other endpoint. Distribute public keys through an authenticated channel.

## Hashes and message authentication

```jvav
import std.cryptography

fun digest(): string = sha256.hash_data("abc").to_hex()

fun check_message(): bool {
    val key = try random_number_generator.get_secret_bytes(32)
    val tag = try hmac_sha256.hash_data(key, "hello")
    return try hmac_sha256.verify_data(key, "hello", tag)
}
```

`digest()` returns `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`. Keep a MAC key secret. Share it only with the intended participants.

## Public-key encryption

Use [`hybrid_encryption`](hybrid_encryption.jvav) to send a message to a recipient without sharing a symmetric key in advance. This example keeps both parties in one process.

```jvav
import std.cryptography

fun private_message(): string {
    val recipient = try hybrid_encryption.create()
    val packet = try recipient.encrypt("你好，Jvav")
    val plaintext = try recipient.decrypt(packet)
    return try plaintext.to_utf8()
}
```

`recipient.encrypt(data, aad)` calls `recipient.public_key.encrypt(data, aad)`. Both accept text or bytes and optional associated data. Only decryption needs the private key.

For separate processes, authenticate the recipient's `public_key.encoded` and the chosen algorithms. Import those raw ML-KEM bytes on the sender with `hybrid_public_key(encoded)` for the defaults. Keep the recipient's `private_key` secret. Recreating a recipient generates a new key pair. To reuse a saved pair, construct `hybrid_encryption(public_key, private_key)` with the matching `hybrid_public_key` and `secret_bytes`.

```jvav
import std.cryptography
import std.memory.buffer

fun binary_message(data: byte[]): secret_bytes {
    val recipient = try hybrid_encryption.create(kem: ml_kem_algorithm.ml_kem_1024, cipher: aead_algorithm.chacha20_poly1305)
    val sender = hybrid_public_key(recipient.public_key.encoded, ml_kem_algorithm.ml_kem_1024, aead_algorithm.chacha20_poly1305)
    val aad = "record 1".to_utf8()
    val packet = try sender.encrypt(data, aad)
    return try recipient.decrypt(packet, aad)
}
```

- Send the complete `byte[]` packet. Every call encapsulates a fresh secret and generates a 12-byte nonce. Optional associated data (`aad`) is authenticated separately. Both sides must provide exactly the same bytes.
- A packet shorter than the configured overhead throws `crypto_error.invalid_length`. A header mismatch, wrong recipient key of the same type, altered ciphertext or incorrect associated data throws `crypto_error.authentication_failed`. Discard rejected packets. Random source failures throw `crypto_error.random_failed`.
- Anyone with the public key can send a message. The application must handle sender authentication and replay protection. For authenticated connections, use the [TLS or HTTPS client](../network/README.md).

### Jvav hybrid packet version 1

This is a Jvav-specific message format. Use the same suite on both sides. The recipient checks the header against local settings before decapsulation.

| Field in wire order | Encoding |
| --- | --- |
| Version | One byte, 1 |
| KEM | One byte, 1 for ML-KEM-512, 2 for ML-KEM-768 (default), 3 for ML-KEM-1024 |
| Cipher | One byte, 1 for AES-256-GCM (default), 2 for ChaCha20-Poly1305 |
| ML-KEM ciphertext | 768, 1088 or 1568 bytes respectively |
| Nonce | 12 bytes |
| Encrypted message | Same byte length as the plaintext, possibly zero |
| Authentication tag | 16 bytes |

The default overhead is 1119 bytes. The packet must fit in a `byte[]` (at most 2147483647 bytes). Let `prefix` include the first four fields. Compute `info = SHA-256(UTF8("Jvav hybrid_encryption") || prefix || raw_public_key)` without a string terminator. Derive a 32-byte AEAD key using [HKDF-SHA256](https://www.rfc-editor.org/rfc/rfc5869.html) with the ML-KEM shared secret, empty salt and that `info`. Use the supplied `aad` directly, defaulting to empty bytes.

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
- For a protocol that supplies a unique nonce, use `encrypt_with_nonce(nonce, plaintext, aad)` with a key dedicated to that protocol. Packet layout is `nonce || ciphertext || tag`. Never reuse a nonce with the same key, including after a restart.
- Use `try_decrypt(packet, aad)` when any failure should yield `null`. An authenticated empty message returns a zero-length secret. Use `decrypt` to distinguish error cases.

The [packet guide](AEAD.md) lists key and nonce lengths, automatic packet layouts and limits for AES-GCM, AES-GCM-SIV, AES-CCM, ChaCha20-Poly1305, XChaCha20-Poly1305 and SM4. Automatic CCM and ChaCha20-Poly1305 packets carry a versioned header and salt. [TLS records](primitives/README.md) use separate framing and protocol-managed nonces.

For a format that specifies AES key wrapping, use `aes_kw(key).wrap(secret)` or `aes_kwp(key).wrap(secret)` and the corresponding `unwrap` method. [AES-CBC with PKCS #7 padding](aes_cbc.jvav) and [AES-XTS for storage units](aes_xts.jvav) provide confidentiality only. An application requiring authenticated messages should use a packet cipher.

## Inputs, results and lifetime

Pass `byte[]`, `secret_bytes`, UTF-8 text, or a byte span directly to synchronous message operations. They access the input in place for the duration of the call. Use `sha256.hash_data(span<view byte>(raw))` for a fixed array. Existing `uint8` arrays and spans are also accepted. Text preserves embedded zeros and excludes a terminator.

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

Assigning either type shares its allocation. Key objects retain their inputs. Keep keys unchanged throughout use. For low-level calls, `value.bytes` and `value.writable` refer to the same storage. Keep a named owner alive while using either span.

The last owner of a `secret_bytes` allocation wipes it before freeing it. `secret.clear()` wipes shared contents immediately, including through aliases. The shared `was_cleared` flag records this event. Discard all aliases and any key object using them after clearing. Ordinary arrays, strings created by conversions, independent copies, stack slots and registers have separate lifetimes. Avoid converting secrets to strings for logging.

## Hashing and key derivation

SHA-2, SHA-3, SHAKE and HMAC accept plain values as messages. For example, `sha3_512.hash_data(114514)` hashes the four bytes of the `int`. Use `sha3_512.hash_data("114514")` for the six UTF-8 digits. The same conversion applies to `append_data` and HMAC `verify_data`. HMAC keys still require `secret_bytes`.

Scalars use their native width and byte order. Integers, floating-point values, characters, booleans, ordinary enums and distinct numeric types must have no padding bits. Fixed arrays contribute their elements in index order. Trivially copyable, standard-layout records contribute public instance fields in declaration order, recursively skipping alignment gaps. Private fields, references, pointers and managed fields such as strings are rejected at compile time.

No type tags, lengths or field boundaries are added. For a portable format or a protocol that must distinguish different layouts, encode the message explicitly before hashing.

```jvav
import std.cryptography

struct sample(val tag: byte, val count: int)

fun digest_sample(): byte[] = sha256.hash_data(sample(1, 114514))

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
| `hash_data(data)`, `create()` | `sha3_224`, `sha3_256`, `sha3_384`, `sha3_512`, `sm3` |
| `hash_data(data, length)`, `create()`, `create_keyed(key)` | `blake2b`, `blake2s`, `blake3` |
| `hash_data(data, length)`, `create()` | `shake128`, `shake256` |
| `hash_data(key, data)`, `verify_data(key, data, tag)` | `hmac_sha256`, `hmac_sha384`, `hmac_sha512`, `hmac_sm3` with full-length tags |
| `derive_key(ikm, length, salt, info)` | `hkdf_sha256` up to 8160 bytes, `hkdf_sha384` up to 12240 bytes, `hkdf_sha512` up to 16320 bytes |

Lengths are byte counts. Copy an incremental hash to continue on different suffixes. `reset()` discards the pending message. To reuse an HMAC key, call `hmac_sha256.create(key)`, then `append_data` and `get_hash_and_reset`. HMAC with SHA-384, SHA-512 and SM3 supports the same sequence. Call `clear()` on the HMAC state to wipe the saved key as well. Copies have their own state.

[HKDF](https://www.rfc-editor.org/rfc/rfc5869.html) runs Extract and Expand. Supply high-entropy input key material. Both `salt` and `info` default to empty bytes. A named argument such as `hkdf_sha256.derive_key(secret, 32, info: context)` lets the protocol specify the context separately.

## Passwords, tokens and one-time codes

Use [`password_hasher.hash` and `verify`](passwords.md) to save and check a password. The encoded Argon2id record includes its parameters and salt. `password_encryption.encrypt(message, password)` and `decrypt(packet, password)` handle key derivation and authenticated encryption together. Keep the packet as a whole.

For a format with a prescribed password KDF, use its exact parameters. [PBKDF2](https://www.rfc-editor.org/rfc/rfc8018.html#section-5.2) returns `secret_bytes`. The default is HMAC-SHA-256. Other choices are `pbkdf2_hash.sha384`, `.sha512` and `.sha1`. Bound externally supplied costs and lengths before calling. Require a positive iteration count and output length.

```jvav
import std.cryptography

fun derive_for_format(password: secret_bytes, salt: byte[], iterations: uint32): secret_bytes {
    return try pbkdf2.derive_key(password, salt, iterations, 32)
}
```

The [WinZip AES adapter](../io/archive/aes.jvav) uses the same implementation with the format's SHA-1 and 1,000 iterations. Reserve those parameters for that format. [`scrypt.derive_key`](scrypt.jvav) accepts a memory limit. [`bcrypt.verify`](bcrypt.jvav) checks existing bcrypt records and bounds the cost.

- `secure_random.next_int(min, max)` includes the lower endpoint and excludes the upper endpoint. `secure_random.token(32)` encodes 32 random bytes as unpadded Base64url. Returned strings cannot be wiped.
- `hotp.generate(key, counter)` uses a caller-managed counter. `totp.generate(key)` reads the system clock. Pass Unix seconds explicitly to agree on a time source. The default profile uses six digits, SHA-1 and 30-second steps.
- The verification calls are stateless. To prevent replay, persist an accepted counter or the result of `totp.match_step` atomically and reject reuse. Bound attempts and the allowed clock window.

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
    val verifier = try signer.verifier()
    val signature = try signer.sign("hello")
    signer.clear()
    return verifier.verify("hello", signature)
}
```

Each signing key supports `sign(message)`, `verify(message, signature)` and `verifier()`. The verifier can outlive the private key. Existing `sign_data` and `verify_data` entry points are also available. Use separate keys for signing and encryption.

- `ed25519(seed)` takes a 32-byte seed. `sign_data` returns a 64-byte signature. Verification needs only the 32-byte public key.
- `ecdsa.verify_data(public_key, data, signature, curve)` takes an uncompressed point and a DER signature. `named_curve.p256`, `.p384` and `.p521` use SHA-256, SHA-384 and SHA-512 respectively. P-256 is the default.
- `rsa_public_key(modulus, exponent).verify_data(data, signature, hash, padding)` takes a minimal unsigned big-endian modulus. The supported `rsa_hash` variants are `sha256`, `sha384` and `sha512`. Select `rsa_signature_padding.pss` or `.pkcs1` as specified by the protocol. The defaults are SHA-256 and PSS.
- For repeated verification, use `val verifier = try public_key.prepare()` once and call `verifier.verify(data, signature)`. Preparation snapshots the public integers and computes the modulus constants. Changes to the original byte array cannot change this verifier. For repeated OAEP encryption prepare a separate encryption key the same way. Each call to `encrypt_oaep` still uses fresh randomness.
- `ecdsa.create(curve)` generates a signing key. Use `key.sign_data(message)` and `key.public_key.verify_data(message, signature)`. Signing uses [RFC 6979](https://www.rfc-editor.org/rfc/rfc6979.html) and returns DER. Use `sign_hash` and `verify_hash` for a precomputed SHA-256, SHA-384 or SHA-512 digest.
- `rsa.create()` defaults to 3072 bits. Use `key.sign_data(message)` and `key.public_key().verify_data(message, signature)`. Keep a separate key for `public_key().encrypt_oaep(message)` and `decrypt_oaep(ciphertext)`. OAEP accepts at most `modulus_bytes - 2 * digest_bytes - 2` message bytes. Use the same hash and label on both sides.
- Reuse the same `rsa` object for repeated private operations. Generation and import prepare Montgomery constants once. Each operation uses fresh blinding randomness and its own scratch space. `key.clear()` wipes the private components and precomputed values for all aliases. Exported parameters omit the cache.

```jvav
import std.cryptography

fun agreement(): bool {
    val alice = try x25519.create()
    val bob = try x25519.create()
    val alice_public = try alice.public_key()
    val bob_public = try bob.public_key()
    val a = try alice.derive_key(bob_public, "chat v1 / alice to bob")
    val b = try bob.derive_key(alice_public, "chat v1 / alice to bob")
    return a.fixed_time_equals(b)
}

fun encapsulation(): bool {
    val recipient = try ml_kem.create()
    val sent = try recipient.public_key.encapsulate()
    val received = try recipient.decapsulate(sent.ciphertext)
    return received.fixed_time_equals(sent.shared_secret)
}
```

Authenticate peer keys first. The examples keep both peers in one process to show the matching results.

For X25519 and NIST ECDH, `derive_key(peer_public_key, context)` produces 32 bytes using HKDF-SHA256. Both parties supply the same context for a given direction and purpose. Change the context for the reverse direction. The [Jvav agreement format](ecdh.jvav) binds the curve, both encoded public keys and the context. If your protocol defines its own key schedule, pass the result of `derive_raw_secret` to that schedule. For an authenticated two-way channel with pinned keys, use [`secure_session`](SECURE_SESSION.md).

- `x25519(private_key)` takes exactly 32 bytes. Agreement rejects an all-zero shared secret.
- `ecdh.create(curve)` and `ecdh.from_private_key(private_key, curve)` return a NIST key pair with `public_key` and `derive_raw_secret(peer_public_key)`. P-256 is the default. The private scalar is fixed-width and big-endian.
- `ml_kem.create()` defaults to `ml_kem_algorithm.ml_kem_768`. The other choices are `.ml_kem_512` and `.ml_kem_1024`. Send the authenticated `recipient.public_key.encoded` bytes to the sender, who can reconstruct `ml_kem_public_key(algorithm, encoded)`. Send only `sent.ciphertext` back. [FIPS 203](https://csrc.nist.gov/pubs/fips/203/final) decapsulation produces a secret even for a rejected ciphertext of the expected length. Use the protocol's authentication step to confirm the exchange.

For hash-based signatures use [`slh_dsa.create`](SLH_DSA.md) and its matching verifier. For signatures with an explicit SM2 identity see [`sm2`](SM.md). You can save a public verification key separately with `export_spki()` and load it with the corresponding [`key_format` method](KEY_FORMATS.md).

## Failure handling

For incoming keys see [`key_format.try_import<T>`](KEY_FORMATS.md#handling-rejected-keys). For authenticated packets, an empty plaintext is a present, zero-length `secret_bytes`. A rejected packet yields null from `try_decrypt`. The hybrid and password-based versions still surface invalid local keys. `rsa.try_decrypt_oaep` also propagates a failure to obtain blinding randomness. Use the throwing methods to handle errors individually.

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

See the [native test guide](../../mamba/tests/crypto/README.md) for interoperability, failure handling and arithmetic checks. The [Apple M3 comparison with OpenSSL](../../mamba/tests/crypto/benchmark/MEASUREMENTS.md) covers CPU time, generated instructions and verification limits.
