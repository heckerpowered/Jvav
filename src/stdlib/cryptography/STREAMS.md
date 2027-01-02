# Hashing and encrypting streams

Import `std.cryptography.streams` alongside `std.cryptography`. Stream operations use synchronous [`std.io`](../README.md) devices on hosted targets. The path helpers are available on desktop targets.

```jvav
import std.cryptography
import std.cryptography.streams
import std.io
import std.io.buffer
import std.memory.buffer

fun example(): bool {
    val message = memory_buffer(16)
    try write(message, "hello")
    val encrypted = memory_buffer(0)
    val decrypted = memory_buffer(0)
    val cipher = try aes_gcm.create()
    val aad = as_bytes("document 7")
    try cipher.encrypt_stream(message, encrypted, aad)
    try cipher.decrypt_stream(encrypted, decrypted, aad)
    val digest = try hash_data<sha256>(decrypted)
    return digest.fixed_time_equals(sha256.hash_data("hello"))
}

fun digest_file(path: string_view): byte[] = try hash_file<sha256>(path)
```

The reader starts at its current position and advances through EOF. Short reads and short writes are handled automatically. Use independent input and output streams with separate storage. The caller retains both devices and handles any final flush or close errors. File hashing opens one regular file, reads it sequentially in a 64 KiB buffer and closes the handle before returning. Keep the file stable throughout the operation.

## Hashes and authentication codes

| Call | Supported algorithms |
| --- | --- |
| `hash_data<Hash>(input)`, `hash_file<Hash>(path)` | SHA-2, SHA-3, SM3, BLAKE2b, BLAKE2s, BLAKE3 |
| `hash_data<Hash>(input, length)`, `hash_file<Hash>(path, length)` | SHAKE128, SHAKE256, BLAKE2b, BLAKE2s, BLAKE3 |
| `hmac_data<Hash>(key, input)`, `hmac_file<Hash>(key, path)` | `hmac_sha256`, `hmac_sha384`, `hmac_sha512` |

All results are `byte[]`. Supply a `secret_bytes` key to HMAC. Output lengths are bytes. SHAKE requires an explicit length. BLAKE2b accepts 1 through 64 bytes and BLAKE2s accepts 1 through 32, defaulting to their respective maxima. BLAKE3 defaults to 32 bytes. SHAKE and BLAKE3 can return up to 2,147,483,647 bytes in one array. An out-of-range length or an explicit length for a fixed-size digest throws `crypto_error.invalid_length`.

## Authentication and completion

Use `encrypt_stream(input, output, aad)` and `decrypt_stream(input, output, aad)` for AES-GCM, ChaCha20-Poly1305 or a `hybrid_encryption` recipient. Senders can call `recipient.public_key.encrypt_stream` with only the public key. Authenticate that public key separately. Anyone who has it can encrypt for the recipient. Associated data defaults to an empty byte array and must match at both ends. Use separate symmetric keys for these stream profiles and [one-shot packets](AEAD.md).

**Publish decrypted output only after the call succeeds.** Each segment is authenticated before it reaches the writer. A later failure can leave an authenticated prefix in the destination. To publish a file atomically, write to a private temporary file and replace the destination only after decryption and close both succeed. Discard partial results on failure.

A missing or malformed header, failed tag, mismatched associated data, reordered segment or missing final segment throws `crypto_error.authentication_failed`. Device failures propagate independently. A cleared key throws `crypto_error.invalid_key`. Clearing a hybrid recipient retires its private key while leaving the public key usable.

## Wire formats

Each stream represents exactly one message. Give the reader a bounded view when a transport carries multiple messages. The reader needs one byte of lookahead, including at an exact segment boundary. Empty messages contain one authenticated tag with no plaintext. Both profiles cap the segment count at 2³² and reject a longer message with `crypto_error.invalid_length`.

### AES-GCM

The [Tink AES-GCM-HKDF Streaming](https://developers.google.com/tink/streaming-aead/aes_gcm_hkdf_streaming) profile uses RAW output, SHA-256, 4,096-byte ciphertext segments and a derived key the same size as the 16- or 32-byte input key. The first segment includes a 24- or 40-byte header. The maximum first plaintext size is 4,056 or 4,040 bytes respectively. Subsequent segments hold up to 4,080 bytes each.

### ChaCha20-Poly1305

Jvav prefixes the [age v1 binary payload](https://c2sp.org/age#payload) with a 16-byte random salt in place of the age text header. This format requires a 32-byte symmetric key. An age file reader expects the separate age header and recipient stanzas.

1. Compute `info = SHA256("Jvav ChaCha20-Poly1305 stream v1" || aad)`. Strings here are UTF-8 without terminators.
2. Derive a 16-byte file key with HKDF-SHA256 using the symmetric key, the salt and `info`.
3. Write the age payload after the salt. Its fresh 16-byte nonce is the salt for HKDF-SHA256 with the file key and info `"payload"`. The result is a 32-byte payload key.
4. Encrypt up to 65,536 plaintext bytes per segment with ChaCha20-Poly1305, empty segment associated data and a 16-byte tag. The nonce contains the zero-based index in 11 big-endian bytes, followed by one byte equal to 1 for the final segment and 0 otherwise.

### Hybrid recipients

The Jvav hybrid stream starts with one ML-KEM ciphertext. Both parties select the suite in advance. ML-KEM-512, ML-KEM-768 and ML-KEM-1024 use 768, 1,088 and 1,568 bytes respectively. The remainder is the selected AES-256-GCM or ChaCha20-Poly1305 stream above, with the caller's associated data.

Derive its 32-byte symmetric key from the encapsulated secret with HKDF-SHA256, empty salt and `SHA256("Jvav hybrid stream v1" || kem || cipher || ciphertext || public_key)` as info. The labels are the exact ASCII names `ML-KEM-512`, `ML-KEM-768` or `ML-KEM-1024` and `AES-256-GCM` or `ChaCha20-Poly1305`. Use the raw encoded recipient key.

The [stream tests](../../mamba/tests/crypto/verify_streams.py) check fixed vectors and failure handling. With a local Node runtime they also regenerate ciphertexts through OpenSSL. Hybrid comparisons require Node's ML-KEM decapsulation API.
