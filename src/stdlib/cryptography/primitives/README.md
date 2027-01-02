# Cryptographic primitives

For application code, [`std.cryptography`](../README.md) accepts text and binary inputs, allocates results and provides a single import. Use the span APIs below for protocol formats and caller-provided buffers.

These native Jvav modules include the building blocks for HTTPS over [TLS 1.3](https://www.rfc-editor.org/rfc/rfc9846.html). For handshake messages, record state and certificate processing see [`std.network.tls`](../../network/tls/README.md). The implementations are experimental. They have functional tests and selected `constant_time` checks. They have no end-to-end timing proof, independent security audit or certification.

Additional primitives for other protocols include the following.

| Application | Modules |
| --- | --- |
| Password-based key derivation and compatibility | [PBKDF2](pbkdf2.jvav), [Argon2id](argon2.jvav), [bcrypt](bcrypt.jvav), [SHA-1 and HMAC-SHA-1](legacy.jvav) |
| Hashing and authentication | [BLAKE2](blake2.jvav), [BLAKE3](blake3.jvav), [SM3](sm3.jvav) |
| Authenticated encryption | [AES-GCM-SIV](aes_gcm_siv.jvav), [XChaCha20-Poly1305](xchacha20_poly1305.jvav), [SM4-GCM and SM4-CCM](sm4.jvav) |
| Key wrapping, storage and format compatibility | [AES-KW and AES-KWP](aes_kw.jvav), [AES-XTS](aes_xts.jvav), [AES-CBC](aes_cbc.jvav) |
| Public-key encryption and signing | [RSA](rsa_private.jvav), [NIST curves](nist.jvav), [SM2](sm2.jvav), [SLH-DSA](slhdsa.jvav), [X-Wing](xwing.jvav) |

Import `std.memory` to construct spans. All sizes below are in bytes. Use `span<byte>` for destinations and `span<view byte>` for inputs. Supply separate, live buffers. Check every boolean or status before consuming an output. Use `std.cryptography.primitives.secure_zero` on sensitive buffers once their contents are no longer needed. Copies in registers or other storage can survive.

## Record protection

| [Cipher suite](https://www.rfc-editor.org/rfc/rfc9846.html#appendix-B.4) | Import | Key | Tag | Hash | Digest |
| --- | --- | ---: | ---: | --- | ---: |
| `TLS_AES_128_GCM_SHA256` | [`std.cryptography.primitives.aes_gcm`](aes_gcm.jvav) | 16 | 16 | SHA-256 | 32 |
| `TLS_AES_256_GCM_SHA384` | [`std.cryptography.primitives.aes_gcm`](aes_gcm.jvav) | 32 | 16 | SHA-384 | 48 |
| `TLS_CHACHA20_POLY1305_SHA256` | [`std.cryptography.primitives.chacha20_poly1305`](chacha20_poly1305.jvav) | 32 | 16 | SHA-256 | 32 |
| `TLS_AES_128_CCM_SHA256` | [`std.cryptography.primitives.aes_ccm`](aes_ccm.jvav) | 16 | 16 | SHA-256 | 32 |
| `TLS_AES_128_CCM_8_SHA256` | [`std.cryptography.primitives.aes_ccm`](aes_ccm.jvav) | 16 | 8 | SHA-256 | 32 |

- The function prefixes are `aes_gcm`, `chacha20_poly1305`, `aes_ccm` and `aes_ccm_8`. Call the negotiated suite's `*_seal(dst, key, nonce, aad, plaintext)` to write ciphertext followed by its tag. Supply exactly `plaintext.length + tag_size` bytes.
- `*_open(dst, key, nonce, aad, sealed)` requires exactly `sealed.length - tag_size` bytes. It verifies the full tag before releasing plaintext. Invalid lengths or authentication failures return `false` without writing.
- Select [CCM](https://www.rfc-editor.org/rfc/rfc5116.html#section-5.3) or [CCM_8](https://www.rfc-editor.org/rfc/rfc6655.html#section-6.1) from the negotiated suite. The tag size enters the MAC computation. Never truncate a tag or retry authentication with a shorter tag.
- Use a unique 12-byte nonce for each record under a key. The caller manages sequence numbers, key updates and usage limits. [RFC 9846 §5](https://www.rfc-editor.org/rfc/rfc9846.html#section-5) specifies the five-byte outer header as additional authenticated data (AAD), the inner content type, padding and record size limits.

The following example expects an already encoded TLSInnerPlaintext and its corresponding outer header. The caller must reserve a fresh sequence number for each encryption.

```jvav
import std.memory
import std.cryptography.primitives.tls13
import std.cryptography.primitives.aes_gcm

nodiscard fun seal_record(dst: span<byte>, key: span<view byte>, iv: span<view byte>, sequence: uint64, header: span<view byte>, inner: span<view byte>): bool {
    var nonce: byte[12] = {}
    if (header.length != 5 || !tls13_record_nonce(span<byte>(nonce), iv, sequence)) return false
    return aes_gcm_seal(dst, key, span<view byte>(nonce), header, inner)
}
```

For lower-level uses, [`std.cryptography.primitives.aes`](aes.jvav) also exposes `aes_expand_key` and `aes_encrypt_expanded`. Treat the expanded schedule as secret. [`std.cryptography.primitives.chacha20`](chacha20.jvav) supplies `chacha20_block` and `chacha20_xor` with IETF counters. [`std.cryptography.primitives.poly1305`](poly1305.jvav) requires a unique 32-byte one-time key per message. Prefer the combined authenticated operations above for records.

## Hashing and key derivation

For a running transcript, feed the encoded handshake messages in protocol order, including their handshake headers. Follow the [transcript rules](https://www.rfc-editor.org/rfc/rfc9846.html#section-4.1) for HelloRetryRequest. Record headers are excluded.

```jvav
import std.memory
import std.cryptography.primitives.sha2

fun hello_hash(dst: span<byte>, client: span<view byte>, server: span<view byte>) {
    var transcript = sha256_init()
    transcript.update(client)
    transcript.update(server)
    transcript.digest(dst)
    transcript.clear()
}
```

Every [SHA-2](sha2.jvav) variant has a matching `*_init()`. A digest snapshot leaves the state ready for further updates. [`std.cryptography.primitives.hmac`](hmac.jvav) has the same state operations via `hmac_sha256_init(key)`, `hmac_sha384_init(key)` and `hmac_sha512_init(key)`. Single-message calls take `(dst, key, data)`. Provide at least the full digest length. Compare full tags with `constant_time_equal`. Discard a cleared state.

[`std.cryptography.primitives.hkdf`](hkdf.jvav) provides [RFC 5869](https://www.rfc-editor.org/rfc/rfc5869.html) Extract and Expand with SHA-256 and SHA-384. For example, `hkdf_extract_sha256(prk, salt, ikm)` writes 32 bytes. `hkdf_expand_sha256(dst, prk, info)` requires a PRK of at least 32 bytes and fills the destination. The limit is 255 digest blocks. An empty salt is allowed.

Use [`std.cryptography.primitives.tls13`](tls13.jvav) for the [TLS key schedule](https://www.rfc-editor.org/rfc/rfc9846.html#section-7.1). Check each result. The stage secrets and transcript hashes have the suite's full digest length.

| Call | Meaning |
| --- | --- |
| `tls13_early_secret(early, psk)` | The length of `early` selects SHA-256 or SHA-384. Pass an empty input when no PSK is used. |
| `tls13_advance_secret(handshake, early, shared_secret)` | Supply the validated key agreement output. An empty input is reserved for negotiated PSK-only mode. |
| `tls13_advance_secret(main, handshake, empty)` | Use an empty span in the last argument for the main secret. |
| `tls13_derive_secret(dst, secret, label, transcript_hash)` | Pass a `string_view` such as `"s hs traffic"` and a full transcript digest. For an empty transcript pass its hash. |
| `tls13_expand_label_sha256(dst, secret, label, context)` or `tls13_expand_label_sha384(...)` | For other expansions, pass 1–249 ASCII label bytes without the `tls13 ` prefix and up to 255 context bytes. The destination determines the expansion length. |
| `tls13_traffic_keys(key, iv, secret)` | Supply the traffic secret for one direction, a key buffer matching the negotiated suite and a 12-byte IV buffer. |
| `tls13_update_traffic_secret(next, current)` | Derive the next application traffic secret for one direction. Follow [KeyUpdate](https://www.rfc-editor.org/rfc/rfc9846.html#section-4.7.3) to switch keys, reset that sequence number and clear the old material. |
| `tls13_finished(dst, base_key, transcript_hash)` | Write verify_data using the transcript immediately before Finished. |
| `tls13_verify_finished(received, base_key, transcript_hash)` | Verify the peer's full value. Abort the handshake on failure. |
| `tls13_record_nonce(dst, iv, sequence)` | Combine the 12-byte write IV with the direction's 64-bit record number in network order. Start at zero with each new traffic key. |

## Randomness and key exchange

[`std.cryptography.primitives.random`](random.jvav) provides `secure_random(dst)` on hosted targets. It uses [getentropy](https://man7.org/linux/man-pages/man3/getentropy.3.html) on Linux with a compatible libc, `CCRandomGenerateBytes` from CommonCrypto on macOS, `arc4random_buf` on iOS and Android, and [BCryptGenRandom](https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/nf-bcrypt-bcryptgenrandom) on Windows. Link `Bcrypt.lib` on Windows. A source failure clears the destination and returns `false`. Do not continue with the zeroed bytes or fall back to `std.math.random`.

Use [`std.cryptography.primitives.keygen`](keygen.jvav) for fresh ephemeral key pairs on hosted targets. Keep the private output secret and never reuse it across handshakes. Generation returns `false` without writing either output on a size or source failure, including 16 consecutive invalid NIST scalars.

| Key generation `(pk, private_key)` | Public | Private | Agreement `(dst, private_key, peer)` | Shared |
| --- | ---: | ---: | --- | ---: |
| `x25519_keygen` | 32 | 32 | [`x25519_shared_secret`](x25519.jvav) | 32 |
| `p256_keygen` | 65 | 32 | [`p256_shared_secret`](nist.jvav) | 32 |
| `p384_keygen` | 97 | 48 | `p384_shared_secret` | 48 |
| `p521_keygen` | 133 | 66 | `p521_shared_secret` | 66 |

Import `std.cryptography.primitives.x25519` for X25519 or `std.cryptography.primitives.nist` for the NIST curves. The latter accept exact-width big-endian scalars, uncompressed points (`04 || X || Y`) and exact output lengths. The corresponding `*_public_key(dst, private_key)` derives a public point. Check the result of key agreement and abort on failure, including an all-zero X25519 result.

### Hybrid groups

[`std.cryptography.primitives.hybrid`](hybrid.jvav) implements the [RFC 10024](https://www.rfc-editor.org/rfc/rfc10024.html) TLS 1.3 encodings. Sizes are exact. Use these combined secrets only in the TLS key schedule with transcript authentication.

| Group constant | Client share | Server share | EC private | ML-KEM dk | Combined secret |
| --- | ---: | ---: | ---: | ---: | ---: |
| `x25519_mlkem768` | 1216 | 1120 | 32 | 2400 | 64 |
| `secp256r1_mlkem768` | 1249 | 1153 | 32 | 2400 | 64 |
| `secp384r1_mlkem1024` | 1665 | 1665 | 48 | 3168 | 80 |

1. The client calls `tls13_hybrid_client_share(group, dst, dk, private_key, seed)` with a fresh 64-byte seed independent of its EC private key. Retain the two private keys for step 3.
2. The server calls `tls13_hybrid_server_share(group, dst, secret, private_key, client, coins)` with its own ephemeral EC key and 32 independent fresh random bytes. Send the server share in `dst`.
3. The client calls `tls13_hybrid_finish(group, secret, private_key, dk, server)`. The last two steps return `hybrid_status`. Continue only on `success`. Abort with the corresponding alert on `illegal_parameter` or `internal_error`. Correct-length ML-KEM ciphertexts retain implicit rejection.

## Signature verification

Use the original signed bytes with the named verification functions. For [TLS CertificateVerify](https://www.rfc-editor.org/rfc/rfc9846.html#section-4.5.2), call `tls13_certificate_verify_input(dst, signer, transcript_hash)` with `tls13_role.server` or `tls13_role.client` according to who signed the message. Hash the transcript up to but excluding CertificateVerify. The output is exactly 130 bytes with SHA-256 or 146 with SHA-384. Pass these bytes to the negotiated signature scheme. For a certificate, verify the DER bytes of TBSCertificate with the issuer's key.

- [`std.cryptography.primitives.nist`](nist.jvav) provides `ecdsa_p256_sha256_verify`, `ecdsa_p384_sha384_verify` and `ecdsa_p521_sha512_verify` with arguments `(signature, pk, message)`. Supply a DER SEQUENCE of two positive INTEGERs and an uncompressed public point.
- [`std.cryptography.primitives.rsa`](rsa.jvav) provides `rsa_pss_sha256_verify`, `rsa_pkcs1_sha256_verify` and their SHA-384 and SHA-512 counterparts. Supply `(signature, modulus, exponent, message)`. The unsigned big-endian modulus must be 2048–8192 bits without leading padding. The public exponent is an odd `uint64` of at least 3. The signature has the modulus byte length. PSS uses MGF1 with the same hash and a digest-length salt. PKCS#1 v1.5 is for certificates only.
- For prehashed input use `ecdsa_verify_digest`, `rsa_pss_verify_digest` or `rsa_pkcs1_verify_digest` with a SHA-256, SHA-384 or SHA-512 digest as the final argument. Validate the declared algorithm, key type, curve and parameters before dispatch.
- [`std.cryptography.primitives.ed25519`](ed25519.jvav) uses the original message with `ed25519_verify(signature, pk, message)`.
- [`std.cryptography.primitives.mldsa`](mldsa.jvav) uses the original message and context with `mldsa_verify(signature, pk, message, context)`.

ECDSA verification uses wide modular arithmetic for the signature, public point and message digest. The joint multiplication uses [homogeneous coordinates](https://www.hyperelliptic.org/EFD/g1p/auto-shortw-projective-3.html), a six-bit generator window and a five-bit signed window for the supplied public key. The latter depends only on the public signature components. The joint multiplication and inversion are verification-only operations outside the compiler's `constant_time` checks. ECDH and public-key derivation keep separate checked operations for private scalars. Run `python3 src/mamba/tools/nist_tables.py --check` from the repository root to recompute the generator tables.

X25519 and Ed25519 share [field arithmetic](field25519.jvav) with five 51-bit limbs. Portable multiplication splits the multiplier into three 13-bit pieces and one 12-bit piece. The accelerated implementation uses 128-bit products. Both paths retain the `constant_time` checks. Ed25519 public-key decoding combines inversion and square-root extraction as described in [RFC 8032 §5.1.3](https://www.rfc-editor.org/rfc/rfc8032.html#section-5.1.3). Verification checks the canonical encoding, excludes the identity and checks membership in the prime-order subgroup.

## ML-DSA

[`std.cryptography.primitives.mldsa`](mldsa.jvav) implements the pure [FIPS 204](https://csrc.nist.gov/pubs/fips/204/final) operations. Exact buffer lengths select a parameter set. All lengths in the table are bytes.

| Parameter set | Public key | Expanded private key | Signature | TLS scheme |
| --- | ---: | ---: | ---: | --- |
| ML-DSA-44 | 1312 | 2560 | 2420 | `0x0904` |
| ML-DSA-65 | 1952 | 4032 | 3309 | `0x0905` |
| ML-DSA-87 | 2592 | 4896 | 4627 | `0x0906` |

1. Fill a 32-byte seed with `secure_random`. Check for success, call `mldsa_keygen(pk, sk, seed)` with separate buffers, then erase the seed.
2. Call `mldsa_sign(signature, sk, message, context, randomness)` with an expanded private key from a trusted source and 32 fresh random bytes. All-zero randomness selects deterministic signing. A failed call leaves the signature buffer unchanged. Erase randomness and retire private keys with `secure_zero`.
3. Call `mldsa_verify(signature, pk, message, context)` with the identical message and context. The context is 0–255 bytes. There is no HashML-DSA prehash API.

Signing uses rejection sampling and can take a variable number of attempts. The implementation caps attempts at 814 and returns failure on exhaustion. It makes no constant-time guarantee for signing or key generation. These operations use stack scratch space, including several polynomial vectors.

The [TLS ML-DSA draft](https://datatracker.ietf.org/doc/draft-ietf-tls-mldsa/) defines the scheme numbers above. TLS CertificateVerify and [RFC 9881](https://www.rfc-editor.org/rfc/rfc9881.html) certificate signatures use an empty ML-DSA context. TLS still includes its role-specific context in the signed message. ML-DSA authenticates signatures independently of the negotiated hybrid key exchange.

## Server certificates

Use [`std.cryptography.primitives.x509`](x509/path.jvav) with an ordered, leaf-first bundle of DER certificates and a separate local bundle of DER trust anchors. [`x509_decode_pem(dst, pem)`](x509/pem.jvav) decodes one or more CERTIFICATE blocks to this format. `x509_read(data, offset)` returns offsets into that input. Check `valid` before consuming them. `x509_verify_chain(chain, roots, reference, ip, now)` checks trust, time, constraints and [service identity](https://www.rfc-editor.org/rfc/rfc9525.html). Only `x509_status.success` establishes a valid path for this profile. See the [supported certificate profile](../../network/tls/README.md#certificate-profile) for restrictions.

[`x509_verify_signature`](x509/keys.jvav) checks a signature against a DER SubjectPublicKeyInfo. It cannot establish trust in the supplied key. During TLS use `tls_accept_certificate` followed by `tls_commit_certificate_verify` to bind the key, offered schemes and transcript.

## Native acceleration

Hosted LLVM builds with SIMD enabled select CPU-specific implementations of private operations in the bundled library. No application changes are required. The [standard library dispatcher](../../detail/kernels/crypto.cpp) checks optional CPU features on first use and caches the result for each operation. Missing features or a failed platform query leave the portable operation in use.

| Operation | AArch64 | x86-64 |
| --- | --- | --- |
| AES key schedule and blocks | AES | AES-NI |
| GHASH | PMULL | PCLMULQDQ |
| SHA-1 for compatibility | SHA1 | Portable |
| SHA-224 and SHA-256 | SHA256 | SHA extensions |
| SHA-384 and SHA-512 variants | SHA512 on Apple and Linux targets | Portable |
| Keccak-f for SHA-3, SHAKE, ML-KEM and ML-DSA | SHA3 on Apple and Linux targets | Portable |
| ChaCha20 | Scalar rounds and NEON groups | SSE2 |
| Poly1305 and combined ChaCha20-Poly1305 encryption | Integer multiplication and NEON with DIT | Portable |
| ML-KEM forward and inverse NTT and product accumulation | NEON with DIT | Portable |
| SM4 key expansion and block transforms | NEON register tables with DIT, plus EOR3 when SHA3 is available | Portable |
| X25519 and Ed25519 | Integer multiplication with DIT | Portable |
| ECDH and ECDSA private operations on P-256, P-384 and P-521, SM2 | Integer multiplication with DIT | Portable |
| ECDSA verification on P-256, P-384 and P-521 | MUL, UMULH, ADDS, ADC | MUL, ADD, ADC |

For ML-KEM, the public matrix sampler uses two independent SHAKE128 streams. [`keccak_f1600_x2`](sha3.jvav) permutes two adjacent 25-word states in place. On AArch64 with SHA3 it processes the corresponding lanes together. The portable code applies the same permutation to each state separately. Each stream stops after 256 accepted coefficients. The number of blocks depends only on the public seed and matrix indices.

For AES-GCM, [the native path](../../detail/kernels/crypto.cpp) uses separate checks for counter encryption and GHASH. AArch64 processes eight blocks per group and can interleave encryption and authentication when AES, PMULL and SHA3 are all available. The x86-64 kernels process four blocks at a time. AAD and ciphertext are padded independently. Both AES-GCM and ChaCha20-Poly1305 authenticate the entire ciphertext before writing plaintext.

AES-128-CCM and CCM_8 interleave CBC-MAC with counter encryption on complete blocks. Opening recovers each block in private scratch to compute the MAC. Only after the full negotiated tag matches does a second pass write plaintext, processing four counters together on supported CPUs. A failed check leaves the destination unchanged.

The [ECDSA verification kernels](../../detail/kernels/big_integer.cpp) use 64-bit integer instructions. The public curve selects the field representation. P-256 and P-384 use Montgomery multiplication. P-521 uses ordinary residues and folds high bits at bit 521. Private scalar operations do not call these kernels.

For NIST private-key operations the [field kernels](../../detail/kernels/big_integer.cpp) use the same fixed Montgomery radices as [Jvav](nist.jvav), with 256, 384 and 544 bits respectively. The dispatcher selects a kernel from the bound public curve parameters. The kernels cover products, inverses and scalar multiplication, including the [generated fixed-base table](../../../mamba/tools/nist_tables.py). Scalar and peer point validation stay in Jvav. SM2 uses its own 256-bit field and group order.

P-256 uses five rows of nine signed groups, each covering six bits per row. Each selection scans all 32 affine points in its group. The coordinate table occupies 18 KiB. P-384, P-521 and SM2 keep four groups of 16 points. Recheck the generated constants with `python3 src/mamba/tools/nist_tables.py --check` after changing a layout.

On little-endian AArch64 Apple and Linux targets, the private NIST and SM2 kernels, [25519](../../detail/kernels/curve25519.cpp) and [integer MAC and scalar kernels](../../detail/kernels/crypto_integer.cpp) require data-independent timing (DIT). When the OS reports support, the dispatcher saves the caller's DIT state, enables DIT with barriers and restores the saved state on return. See [Apple's DIT guidance](https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms#Enable-DIT-for-constant-time-cryptographic-operations). Fixed-base multiplication scans every candidate in each public row of the [generated table](../../../mamba/tools/curve25519_table.py). The compiler applies its IR and machine-instruction checks to these guarded kernels. Other native specializations, including AES and SHA, are separate from the functions marked `constant_time`.

Use `--no-simd` to compile without these specializations. Freestanding builds also use the portable code. Public APIs perform length checks before entering the kernels.

## Native vector tests

Run from the repository root with an LLVM-enabled Mamba build, a host C linker and Python 3 on macOS or Linux. The checked-in fixtures run offline. Use `-O0` as well to check the unoptimized build.

```sh
python3 src/mamba/tests/crypto/verify.py build/mamba -O2
python3 src/mamba/tests/crypto/verify_acceleration.py build/mamba -O2
python3 src/mamba/tests/crypto/verify_https.py build/mamba -O2
python3 src/mamba/tests/crypto/verify_cryptography.py build/mamba -O2
python3 src/mamba/tests/tls/verify.py build/mamba -O2 --vectors-only
```

With the Z3 command-line solver installed, run `python3 -B src/mamba/tests/crypto/verify_equivalence.py build/mamba -O2`. The [checker](../../../mamba/tests/crypto/verify_equivalence.py) reads optimized LLVM IR and accepts a limited set of straight-line instructions. It checks selection and both writes of a conditional swap for every signed and unsigned input at 8, 16, 32 and 64 bits. The swap model uses two distinct writable locations. It checks the scalar ML-KEM reduction and quotient functions for inputs below 2²⁵ and the final single subtraction for inputs below 6658. Arithmetic with LLVM no-wrap flags must satisfy the corresponding bounds. The check assumes stable input values and treats the empty tied-register barrier as an identity. It does not prove timing behavior or whole-algorithm security.

The [RFC 8448 §3 example](../../../mamba/tests/crypto/rfc8448.json) exercises X25519, transcript hashing, secret derivation, both Finished values and seven encrypted records. It uses published test keys and fixed offsets. It does not parse or validate certificates.

The [HTTPS tests](../../../mamba/tests/crypto/verify_https.py) include [NIST AES-GCM examples](https://csrc.nist.gov/CSRC/media/Projects/Cryptographic-Standards-and-Guidelines/documents/examples/AES_GCM.pdf), [RFC 8439](https://www.rfc-editor.org/rfc/rfc8439.html), [RFC 4231](https://www.rfc-editor.org/rfc/rfc4231.html), [RFC 5869](https://www.rfc-editor.org/rfc/rfc5869.html), [RFC 8448](https://www.rfc-editor.org/rfc/rfc8448.html), [RFC 5903](https://www.rfc-editor.org/rfc/rfc5903.html), [RFC 6979](https://www.rfc-editor.org/rfc/rfc6979.html), and samples from [NIST CAVP](https://csrc.nist.gov/projects/cryptographic-algorithm-validation-program/digital-signatures) and [NIST ACVP](https://github.com/usnistgov/ACVP-Server/tree/master/gen-val/json-files).
