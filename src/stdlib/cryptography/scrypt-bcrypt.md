# scrypt and bcrypt

Use [`scrypt`](scrypt.jvav) to reproduce a key for a format that specifies scrypt. Use [`bcrypt`](bcrypt.jvav) to work with legacy password records. For new password storage, see [`password_hasher` and Argon2id](passwords.md). Both APIs accept UTF-8 text and `secret_bytes`. Text is used as supplied, without normalization. The byte limits below apply after UTF-8 encoding.

## Derive a key with scrypt

```jvav
import std.cryptography

fun derive(password: secret_bytes, salt: view byte[]): secret_bytes =
    try scrypt.derive_key(password, salt, 32)
```

Generate a fresh salt with `try random_number_generator.get_bytes(16)` for each new key. Save the salt, costs and requested key length so another reader can reproduce the result. The password and salt can contain zero bytes. The returned `secret_bytes` allocation is wiped on last release. Calling `clear()` on a password or its alias invalidates it for future derivation and causes `crypto_error.invalid_key`.

The three-argument call uses `n = 131072`, `r = 8` and `p = 1`. These [OWASP scrypt settings](https://cheatsheetseries.owasp.org/cheatsheets/Password_Storage_Cheat_Sheet.html#scrypt) require just over 128 MiB of mixing storage. For existing data, supply the exact parameters in [RFC 7914 §6](https://www.rfc-editor.org/rfc/rfc7914.html#section-6) order.

```jvav
import std.cryptography

fun derive_existing(password: secret_bytes, salt: view byte[], n: uint32, r: uint32, p: uint32, length: usize): secret_bytes =
    try scrypt.derive_key(password, salt, n, r, p, length, max_memory_bytes: 268435456)
```

| Parameter | Accepted values |
| --- | --- |
| `n` | A power of two greater than 1 and less than 2^(16 × r) |
| `r`, `p` | Positive block size and lane count with `n × r × p ≤ 2^24` |
| `length` | 1–1,048,576 output bytes |
| `max_memory_bytes` | Caller budget for mixing buffers, default 256 MiB. A separate hard limit of 2,147,483,647 bytes applies. |

The implementation evaluates the `p` lanes sequentially and reuses one table. The table, two scratch rows and all lanes occupy `128 × r × (n + p + 2)` bytes. Input, output and allocator overhead are separate. Invalid costs, lengths or excess mixing storage throw `crypto_error.invalid_length` before the mixing buffers are allocated. Keep the budget local when reading costs from a file and account for concurrent requests. The table is wiped after mixing. ROMix uses data-dependent memory accesses.

## Verify a legacy bcrypt record

```jvav
import std.cryptography

fun verify_legacy(password: secret_bytes, stored: string_view): bool =
    bcrypt.verify(password, stored)
```

Pass the complete 60-character record. Verification accepts canonical `$2b$`, `$2y$` and corrected `$2a$` encodings. It rejects unsupported prefixes, malformed fields, nonzero unused encoding bits, cleared passwords and passwords containing NUL or exceeding 72 bytes. It returns `false` for these cases, a mismatch or a cost above the local `max_cost` (default 14, hard limit 16). The checksum comparison reads all 23 bytes. The [EksBlowfish key schedule](https://www.usenix.org/legacy/events/usenix99/provos/provos_html/node4.html) uses data-dependent S-box lookups.

After successful verification, a service can migrate the password by storing a new `password_hasher.hash(password)` record. If a peer still requires bcrypt, `bcrypt.needs_rehash(stored, cost)` flags records with a legacy prefix or a cost below the requested minimum. It also flags malformed records. Never replace a password record on this signal alone.

`try bcrypt.hash(password)` creates an [OpenBSD-style record](https://man.openbsd.org/crypt.3) with a fresh 16-byte salt, the `$2b$` prefix and a default logarithmic cost of 12. The accepted cost range is 4–16. A cost of 15 or 16 also requires passing the corresponding higher `max_cost` to `verify`. Hashing throws `crypto_error.invalid_argument` for an unsupported cost, `invalid_length` for overlong passwords, `invalid_key` for NUL or a cleared password, and `random_failed` on entropy failure.

For caller-owned buffers, import [`std.cryptography.primitives.bcrypt`](primitives/bcrypt.jvav). `bcrypt_hash(dst, password, salt, cost)` takes disjoint spans, a 16-byte salt and an exact 23-byte output. A failed parameter check returns `false` without modifying the destination. This produces just the raw checksum.

## Reproduce the checks

Run from the repository root with an LLVM-enabled Mamba build, Python with `hashlib.scrypt` and a C linker. The suite checks [RFC 7914 §12](https://www.rfc-editor.org/rfc/rfc7914.html#section-12) examples within the default budget, binary and UTF-8 inputs, resource limits, canonical encoding, entropy failure and public Apache bcrypt fixtures. If `htpasswd` is installed, it also checks a freshly generated record.

```sh
python3 -B src/mamba/tests/crypto/verify_scrypt_bcrypt.py build/mamba -O2
```

For [matched CPU measurements](../../mamba/tests/crypto/benchmark/README.md), choose a new output directory. The driver compares complete Jvav calls with OpenSSL `EVP_PBE_scrypt`, including allocation and cleanup. The Jvav fixture also copies the password and salt into managed storage and exports the result. Each timing covers one derivation. Each pair compares the full 32-byte output. The first two profiles use equal `n × r × p` with 1 MiB and 16 MiB tables. The last uses the default 128 MiB table. The shared random-device fixture serves only the bcrypt test entry points.

```sh
python3 -B src/mamba/tests/crypto/benchmark/run.py build/mamba build/scrypt-comparison --driver src/mamba/tests/crypto/benchmark/scrypt.c --source src/mamba/tests/crypto/scrypt_derivation.jvav
```
