# Passwords

On hosted native targets, import `std.cryptography`. Pass a `secret_bytes` password or UTF-8 text. Text is encoded exactly as supplied, including embedded zeros. If an application normalizes passwords, apply the same normalization when creating and checking them. Clearing a `secret_bytes` alias invalidates it for all password operations. Verification then returns false and key derivation, hashing, encryption and decryption throw `crypto_error.invalid_key`.

## Store and verify a password

```jvav
import std.cryptography

fun register(password: secret_bytes): string = try password_hasher.hash(password)

fun authenticate(password: secret_bytes, stored: string_view): bool =
    try password_hasher.verify(password, stored)
```

Store the entire returned string. Each call to `hash` uses a fresh 16-byte salt and a 32-byte tag. The [Argon2 PHC encoding](https://github.com/P-H-C/phc-winner-argon2/blob/master/src/encoding.c) includes the algorithm, version, costs, salt and tag. It uses the standard Base64 alphabet without padding.

```text
$argon2id$v=19$m=65536,t=3,p=4$<salt>$<tag>
```

`verify` rejects a mismatched password, a malformed or unsupported record, and costs outside the limits below. It accepts canonical version 19 strings up to 256 bytes with an 8–64 byte salt and a 16–64 byte tag. The tag comparison reads the entire expected tag. Argon2id itself uses data-dependent memory accesses.

After successful verification, check `password_hasher.needs_rehash(stored)`. This checks the record against the exact target costs and field lengths. It also returns true for unsupported or malformed records. To migrate an account, call `hash` again with the verified password and replace the stored record only once the new hash is available. Use the same optional `parameters` argument for both `hash` and `needs_rehash` when customizing costs.

## Encrypt a message

```jvav
import std.cryptography
import std.memory.buffer

fun round_trip(password: secret_bytes): secret_bytes {
    val aad = "record 1".to_utf8()
    val packet = try password_encryption.encrypt("Hello", password, aad)
    return try password_encryption.decrypt(packet, password, aad)
}
```

Store the complete `byte[]` packet. Each encryption generates a new salt and nonce. Optional associated data stays outside the packet. Supply the exact same bytes to decrypt. An empty message is valid. The plaintext is returned in `secret_bytes` after authentication. The last owner wipes that storage. Converting the result to a string creates an independent copy.

A short packet throws `crypto_error.invalid_length`. A wrong password, mismatched associated data, unsupported header, invalid cost or authentication failure throws `crypto_error.authentication_failed`. Discard rejected packets. Hashing and encryption throw `crypto_error.random_failed` if system randomness is unavailable.

### Jvav password packet version 1

This application-specific format has 60 bytes of overhead. The complete packet must fit in a `byte[]`. All integer fields use unsigned little-endian encoding.

| Offset | Bytes | Value |
| ---: | ---: | --- |
| 0 | 4 | ASCII `JPE` followed by the byte 1 |
| 4 | 4 | Memory in KiB |
| 8 | 4 | Iterations |
| 12 | 4 | Parallelism |
| 16 | 16 | Random salt |
| 32 | 12 | Random nonce |
| 44 | Variable | AES-256-GCM ciphertext |
| End minus 16 | 16 | Full authentication tag |

Derive a 32-byte key with Argon2id version 19 using the password, salt and encoded costs. Use an empty secret and the first 16 packet bytes as Argon2 associated data. This binds the version and costs to the key and separates it from a password verifier with the same salt. Use the packet nonce and the caller's optional `aad` directly with AES-256-GCM.

## Derive a key or choose costs

`argon2id.derive_key(password, salt, length)` returns `secret_bytes`. Generate a new 16-byte salt with `random_number_generator.get_bytes(16)` and keep it with the costs. The minimum salt length is 8 bytes. The output length is 4–2147483647 bytes. Optional `secret` and `associated_data` supply the additional inputs defined in [RFC 9106 §3](https://www.rfc-editor.org/rfc/rfc9106.html#section-3). Keep the secret private. Reproducing the key requires every input.

`argon2_parameters()` defaults to 65536 KiB, 3 iterations and 4 lanes, the second recommended profile in [RFC 9106 §4](https://www.rfc-editor.org/rfc/rfc9106.html#section-4). Lanes are evaluated serially. For example, `argon2_parameters(memory_kib: 131072, iterations: 3, parallelism: 4)` doubles the memory cost. Pass the value as `parameters` to key derivation, hashing or encryption. Verification and decryption read costs from the stored record.

The managed APIs accept 1–16 lanes and 1–10 iterations. The memory range is 8 times the lane count through 262144 KiB, and memory in KiB times iterations cannot exceed 786432. These bounds are checked before allocating the matrix. Keep low costs for compatibility and tests. Limit concurrent operations and request rates according to available memory and CPU. Invalid caller-selected costs throw `crypto_error.invalid_argument`. Invalid key derivation lengths throw `crypto_error.invalid_length`.

For caller-owned storage, import [`std.cryptography.primitives.argon2`](primitives/argon2.jvav) and `std.memory`. Supply disjoint spans and reserve 128 `uint64` words per KiB. The primitive uses the RFC parameter ranges. Bound untrusted input sizes and costs in the caller. A failed parameter check returns false before writing. Success wipes the used matrix words before returning.

## Run the checks

With an LLVM-enabled compiler, Python 3 and a C linker, run the fixed vectors, malformed records, tampered packets, entropy failures and storage checks from the repository root. The runner also compares outputs with the local OpenSSL CLI when it provides Argon2id.

```sh
python3 -B src/mamba/tests/crypto/verify_passwords.py build/mamba -O2
```

For [matched CPU measurements](../../mamba/tests/crypto/benchmark/README.md), use an OpenSSL build with Argon2id support and a new output directory. Both sides use one worker. The four-lane case reproduces the default profile. The 1 MiB case measures a smaller working set and is intended only for the benchmark.

```sh
python3 -B src/mamba/tests/crypto/benchmark/run.py build/mamba build/argon2-comparison --driver src/mamba/tests/crypto/benchmark/argon2.c --source src/mamba/tests/crypto/argon2_vectors.jvav
```
