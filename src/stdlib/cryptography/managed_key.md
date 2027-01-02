# Managed AEAD keys

Use `managed_aead_key` for an in-process AES-256-GCM or ChaCha20-Poly1305 key. The handle exposes encryption and decryption without exposing its backing bytes. Copies share one key, its nonce policy and its lifetime.

```jvav
import std.cryptography

fun example(): string {
    val key = try managed_aead_key.create()
    val alias = key
    val packet = try key.encrypt("message")
    val text = try alias.decrypt(packet)
    try key.rotate()
    try alias.destroy()
    return try text.to_utf8()
}
```

The example recovers the message before rotating. **Rotation discards the old key.** Both handles switch to the replacement. Old packets require a separately retained key. To migrate stored data, keep two handles and retire the old one only after re-encryption succeeds. Packets carry no managed key identifier. Applications that select among keys can authenticate an external identifier as associated data.

## Ownership and export

- `managed_aead_key.create()` generates 32 bytes from the operating system. The default is `aead_algorithm.aes_256_gcm`. Pass `aead_algorithm.chacha20_poly1305` to select the other cipher.
- `managed_aead_key.from_key(source, algorithm)` copies an uncleared, 32-byte `secret_bytes`. The caller owns `source` and may clear it immediately after import. A cleared source or an unsupported size throws `crypto_error.invalid_key`. Keep the source unchanged during import.
- Both factories deny export by default. `export_key()` throws `key_error.export_denied` unless the factory received `exportable: true`. Each permitted export returns an independent `secret_bytes` in ordinary memory. The caller can clear it separately. Anyone holding a handle with export permission can export subsequent generations as well.
- `rotate()` generates a replacement in a second slot, wipes the old key, installs the new one and wipes the staging slot. A `crypto_error.random_failed` leaves the current key and its usage limits intact. The algorithm, export permission and locking policy stay fixed.
- `destroy()` wipes and releases the shared key storage. Repeated calls are safe. `is_destroyed()` then returns true. Encryption, decryption, rotation and export throw `key_error.destroyed`. Dropping the last handle also wipes and releases the storage.
- Overlapping calls on aliases fail with `key_error.busy`. Serialize operations when both must succeed. In particular, retry a busy `destroy()` once the other operation has completed.

The export policy controls this API. It provides no hardware isolation. Importing the same bytes again creates an independent handle. Destruction cannot revoke imported sources, exported copies, recovered plaintext or keys saved separately.

## Packets and nonces

`encrypt(message, aad)` and `decrypt(packet, aad)` use the [selected cipher's packet format](README.md#authenticated-encryption). Associated data defaults to empty bytes. `decrypt` reports authentication failures. `try_decrypt` returns null on any error, including a busy or destroyed handle. A valid empty message yields a present, zero-length secret.

The first successful encryption selects automatic or explicit nonces for this generation. Switching methods throws `key_error.nonce_mode_mismatch`. Decryption accepts either packet format. A successful rotation resets the choice.

- Automatic encryption stops after 2³² successful calls per generation with `key_error.rotation_required`. For AES-GCM, enforce the [global limit in NIST SP 800-38D §8.3](https://nvlpubs.nist.gov/nistpubs/Legacy/SP/nistspecialpublication800-38d.pdf) across every writer. Independent imports, exports, processes and restarts do not share the handle's counter.
- `encrypt_with_nonce(nonce, message, aad)` takes exactly 12 bytes. The caller must ensure each nonce is unique for this key across all writers and restarts. The handle does not remember individual nonce values. Reserve a separate key for this method.

## Optional memory locking

Pass `lock_memory: true` to either factory to require a dedicated locked mapping. The implementation requests [POSIX memory locking](https://man7.org/linux/man-pages/man2/mlock.2.html) on Linux, Android and [Apple platforms](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/mlock.2.html), or [VirtualLock](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtuallock) on Windows. It never changes system limits. A failed mapping or lock throws `key_error.lock_failed` before generation or import. No ordinary-memory fallback occurs.

One dedicated mapping holds the key and its rotation slot. Both are wiped before the mapping is released. Caller-owned buffers, temporary cipher state, stack slots and registers remain outside the lock. Recreate locked handles in a child process after a fork.

## Native regression checks

Run `python3 -B src/mamba/tests/crypto/verify_managed_key.py build/mamba -O2` with the embedded standard library. The fixtures use synthetic keys, a controlled entropy provider and an instrumented heap. A separate mapping fixture checks refusal, cleanup, rotation and erasure. The host locking case reports a skip if the OS denies the request.
