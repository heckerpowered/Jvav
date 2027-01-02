# Jvav and OpenSSL on Apple M3

## P-256 and RSA follow-up on 1 January 2027

P-256 signing took **11.1% less CPU time** in a direct comparison of the new and previous Jvav builds. The portable build saved 13.8%. RSA-PSS verification that prepares the public key on every call saved **18.1% to 20.7%**. Prepared verification and private signing changed by less than 0.5% in the direct comparison.

The direct comparison loaded both fixture libraries in one process, used the same temporary keys and inputs, alternated the order and checked results against OpenSSL outside the timer. Each row used five runs of fourteen pairs. The middle column below is the median of the paired CPU time ratios. In the last two columns, each Jvav version is compared with OpenSSL in its own measurement session.

| Operation | Current / previous Jvav | Previous / OpenSSL | Current / OpenSSL |
| --- | ---: | ---: | ---: |
| P-256 deterministic signing, reused key | 0.889 | 1.330 | 1.157 |
| P-256 signing, `--no-simd` | 0.862 | — | — |
| RSA-2048 PSS verification, raw | 0.819 | 1.461 | 1.194 |
| RSA-3072 PSS verification, raw | 0.800 | 1.870 | 1.495 |
| RSA-4096 PSS verification, raw | 0.793 | 2.038 | 1.611 |
| RSA-2048 PSS verification, prepared | 1.004 | 1.045 | 1.038 |
| RSA-3072 PSS verification, prepared | 1.002 | 1.343 | 1.341 |
| RSA-4096 PSS verification, prepared | 1.001 | 1.462 | 1.456 |
| RSA-2048 PSS signing | 1.000 | 1.416 | 1.417 |
| RSA-3072 PSS signing | 0.998 | 1.474 | 1.478 |
| RSA-4096 PSS signing | 1.002 | 1.569 | 1.562 |

The [25 follow-up rows](p256-rsa-apple-m3.csv) include rotating keys, OAEP, other curves and per-process ranges. A separate compiler build overlapped the first measurement session. The CSV retains that session in `concurrent_build_ratio`. The table uses the repeat after the build finished. Each session used the original ECDSA and RSA drivers, three processes and twelve pairs per row, with OpenSSL 4.0.3 on the same Apple M3. The new Mamba executable SHA-256 was `2bc4b11c7effa10f92784a726b27c3f17a6744698af063448738c7f8434a45bf`.

- [P-256](../../../../stdlib/cryptography/primitives/nist.jvav) now uses 45 additions and five doublings for the fixed base, down from 52 and 13. Its coordinate table grew from 4 to 18 KiB. Each group scans all 32 candidates. The [AArch64 path](../../../src/code_generation/llvm/big_integer.cpp) also specializes squaring, reduction and coordinate inversion under the existing DIT and instruction checks.
- [RSA public setup](../rsa_benchmark/README.md) computes the Montgomery constant by normalized division for full-width public moduli. OpenSSL starts from an imported key even for the raw comparison. The new setup also applies to raw OAEP encryption. Its 4096-bit ratio fell from 2.043 to 1.616. Reuse `public_key.prepare()` for repeated operations.
- The private RSA path still uses fresh blinding and verifies its result. Profiling the earlier RSA-2048 fixture attributed about 85% of signing samples to Montgomery multiplication. Alternative multiplication schedules and larger exponent windows did not yield consistent improvements. The ARM64 inventory still matched all 53 guarded call sites. The performance results give no timing-security guarantee.

## Original 268-workload comparison

On 31 December 2026 we measured 268 workloads in 12 groups on Apple M3 with OpenSSL 4.0.3 29 Sep 2026. The median paired CPU time ratio was at most 1.00 in **221** rows and at most 1.10 in **249** rows. The remaining **19** exceeded 1.10. The 10% band is descriptive. It does not define a statistical confidence interval.

See [all row timings](apple-m3.csv) and the [commands, drivers and provider requirements](README.md). Each run used a native Mamba compiler with LLVM, Jvav at `-O2` and the C driver at `-O3`. Only the test driver linked OpenSSL. Each group used three fresh processes and twelve pairs per process, alternating which side ran first. Measured batches checked status, then compared bytes or validated randomized results outside the timer.

The ratio is the median of the paired Jvav / OpenSSL process CPU times. A value below 1 favors Jvav. The range spans the three process medians. Small differences can change sign across runs. The rows cover different input sizes, setup costs and modes. Counting rows gives each case equal weight, independent of its frequency in an application.

## All groups

| Group | Rows | Ratio ≤ 1 | Ratio ≤ 1.10 | Median ratio | Highest ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| `core` | 99 | 83 | 99 | 0.826 | 1.023 |
| `auth` | 33 | 27 | 33 | 0.733 | 1.006 |
| `pbkdf2` | 9 | 9 | 9 | 0.732 | 0.764 |
| `aes_modes` | 26 | 24 | 26 | 0.464 | 1.084 |
| `argon2` | 3 | 3 | 3 | 0.904 | 0.905 |
| `scrypt` | 3 | 3 | 3 | 0.981 | 0.991 |
| `blake` | 18 | 18 | 18 | 0.799 | 0.851 |
| `ecdsa` | 6 | 4 | 4 | 0.795 | 1.330 |
| `rsa` | 19 | 1 | 3 | 1.468 | 2.043 |
| `pq` | 30 | 28 | 30 | 0.684 | 1.031 |
| `slhdsa` | 12 | 12 | 12 | 0.873 | 0.939 |
| `sm` | 10 | 9 | 9 | 0.924 | 1.132 |

Of the 19 rows above 1.10, 16 are RSA operations, two are deterministic P-256 signing with reused or rotating keys, and one is SM4-CCM opening. Raw RSA-4096 OAEP encryption has the largest gap. The prepared public key reduces that comparison from 2.043 to 1.468. In the core group all 99 rows were within 2.3% of the OpenSSL time or faster.

## PBKDF2 and ZIP

[WinZip AES](https://www.winzip.com/en/support/aes-encryption/) derives two keys and a two-byte password verifier from 1,000 iterations of PBKDF2-HMAC-SHA1. The three short output lengths below correspond to 128-, 192- and 256-bit AES keys. These parameters are for format compatibility. The byte column is the derived length. The timings exclude compression and file I/O.

| Workload | Mode | Bytes | Jvav (µs) | OpenSSL (µs) | Ratio | Run range |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| PBKDF2-SHA1-1000 | single | 34 | 144.5964 | 198.1598 | 0.732 | 0.732–0.732 |
| PBKDF2-SHA1-1000 | single | 50 | 214.8323 | 294.7060 | 0.730 | 0.728–0.735 |
| PBKDF2-SHA1-1000 | single | 66 | 286.1131 | 396.6111 | 0.721 | 0.717–0.731 |
| PBKDF2-SHA256-1000 | single | 32 | 55.1007 | 92.9520 | 0.592 | 0.592–0.592 |
| PBKDF2-SHA384-1000 | single | 48 | 163.5302 | 216.3814 | 0.755 | 0.753–0.758 |
| PBKDF2-SHA512-1000 | single | 64 | 163.1981 | 218.8860 | 0.746 | 0.744–0.750 |
| PBKDF2-SHA256-100000 | single | 32 | 5476.4000 | 9210.3333 | 0.595 | 0.595–0.597 |
| PBKDF2-SHA384-100000 | single | 48 | 16265.7500 | 21311.0000 | 0.764 | 0.757–0.765 |
| PBKDF2-SHA512-100000 | single | 64 | 16280.7500 | 21736.7500 | 0.751 | 0.746–0.754 |

The [ZIP adapter](../../../../stdlib/io/archive/aes.jvav) now uses the [shared PBKDF2 entry point](../../../../stdlib/cryptography/pbkdf2.jvav). [RFC 6070](https://www.rfc-editor.org/rfc/rfc6070.html) vectors, partial output, embedded zeros and the transition past block 255 have separate regression coverage. The ZIP tests read and write both encrypted and plain archives with two local libarchive builds.

## Selected comparisons

| Workload | Mode | Bytes | Jvav (µs) | OpenSSL (µs) | Ratio | Run range |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| AES128-GCM-seal | records | 16384 | 1.5609 | 1.8799 | 0.832 | 0.831–0.836 |
| ChaCha20-Poly1305-open | records | 16384 | 8.0548 | 8.0489 | 0.996 | 0.993–0.999 |
| AES-128-CCM-8-seal | records | 16384 | 8.4303 | 12.3913 | 0.678 | 0.668–0.683 |
| AES-128-CCM-16-open | records | 16384 | 9.8695 | 12.2963 | 0.803 | 0.802–0.804 |
| SHA3-256 | incremental | 16384 | 16.1483 | 16.1052 | 1.001 | 1.000–1.009 |
| HMAC-SHA256 | incremental | 16384 | 5.9910 | 6.2647 | 0.955 | 0.955–0.956 |
| HKDF-SHA512 | single | 32 | 0.7580 | 1.5733 | 0.482 | 0.481–0.483 |
| AES-128-XTS-encrypt | single | 4096 | 0.4843 | 0.4437 | 1.084 | 1.080–1.089 |
| AES-256-GCM-SIV-encrypt | single | 16384 | 11.3545 | 24.5860 | 0.462 | 0.461–0.462 |
| Argon2id-m65536KiB-t3-p4 | single | 32 | 77754.0000 | 86012.0000 | 0.905 | 0.899–0.908 |
| scrypt-N131072-r8-p1 | single | 32 | 207809.0000 | 210163.0000 | 0.991 | 0.986–0.997 |
| X25519-reuse-ctx | reuse | 0 | 22.6888 | 24.9038 | 0.912 | 0.911–0.916 |
| Ed25519-sign | reuse | 32 | 16.2803 | 26.1737 | 0.620 | 0.619–0.624 |
| P256-sign | reuse | 32 | 19.9924 | 15.0213 | 1.330 | 1.324–1.339 |
| P384-sign | reuse | 48 | 65.3206 | 116.2897 | 0.562 | 0.560–0.562 |
| P521-sign | reuse | 64 | 132.9117 | 166.3761 | 0.795 | 0.794–0.797 |
| ML-KEM-768-encapsulate | reuse | 0 | 18.4541 | 17.9336 | 1.031 | 1.030–1.032 |
| ML-DSA-65-sign | reuse | 512 | 217.5469 | 376.5469 | 0.577 | 0.577–0.579 |
| SLH-DSA-SHA2-128f-sign | reuse | 512 | 3379.8125 | 3610.5000 | 0.936 | 0.935–0.936 |
| SM2-sign | reuse | 32 | 39.7775 | 72.5582 | 0.548 | 0.547–0.614 |
| SM4-CCM-seal | records | 16384 | 195.3684 | 199.7895 | 0.979 | 0.976–0.979 |
| SM4-CCM-open | records | 16384 | 258.3898 | 228.6978 | 1.132 | 1.131–1.136 |

For [ECDSA](../benchmark_ecdsa.c), both implementations receive a digest and use deterministic RFC 6979 nonces. The driver compares the complete DER signatures. For [CCM](auth.c), the tag length enters authentication. Jvav opening checks the tag before writing plaintext to the caller. The SM4 implementation can process the MAC and a counter together. It makes a separate counter pass on successful opening.

## RSA setup and reuse

| Workload | Mode | Bytes | Jvav (µs) | OpenSSL (µs) | Ratio | Run range |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| RSA-2048-PSS-sign | reuse | 32 | 597.0357 | 421.0368 | 1.416 | 1.413–1.417 |
| RSA-2048-PSS-verify | reuse | 32 | 13.6629 | 13.1249 | 1.045 | 1.045–1.045 |
| RSA-2048-OAEP-encrypt | reuse | 32 | 13.8732 | 13.0165 | 1.065 | 1.060–1.067 |
| RSA-2048-OAEP-decrypt | reuse | 32 | 591.9762 | 418.4590 | 1.413 | 1.411–1.415 |
| RSA-2048-PSS-verify-raw | reuse | 32 | 19.1284 | 13.0609 | 1.461 | 1.459–1.463 |
| RSA-2048-OAEP-encrypt-raw | reuse | 32 | 19.2390 | 12.9891 | 1.482 | 1.481–1.484 |
| RSA-3072-PSS-sign | reuse | 32 | 1804.8571 | 1225.6429 | 1.474 | 1.473–1.481 |
| RSA-3072-PSS-verify | reuse | 32 | 34.6766 | 25.7934 | 1.343 | 1.342–1.345 |
| RSA-3072-OAEP-encrypt | reuse | 32 | 34.9765 | 25.7627 | 1.357 | 1.352–1.360 |
| RSA-3072-OAEP-decrypt | reuse | 32 | 1838.7500 | 1237.9762 | 1.471 | 1.469–1.479 |
| RSA-3072-PSS-verify-raw | reuse | 32 | 48.1891 | 25.7763 | 1.870 | 1.869–1.871 |
| RSA-3072-OAEP-encrypt-raw | reuse | 32 | 48.4680 | 25.7812 | 1.880 | 1.878–1.887 |
| RSA-4096-PSS-sign | reuse | 32 | 4263.2500 | 2731.2778 | 1.569 | 1.566–1.572 |
| RSA-4096-PSS-verify | reuse | 32 | 62.8809 | 43.0428 | 1.462 | 1.459–1.466 |
| RSA-4096-OAEP-encrypt | reuse | 32 | 63.3263 | 43.1505 | 1.468 | 1.466–1.469 |
| RSA-4096-OAEP-decrypt | reuse | 32 | 4207.6667 | 2690.7500 | 1.568 | 1.561–1.571 |
| RSA-4096-PSS-verify-raw | reuse | 32 | 87.5584 | 42.9820 | 2.038 | 2.018–2.041 |
| RSA-4096-OAEP-encrypt-raw | reuse | 32 | 88.1965 | 43.1199 | 2.043 | 2.040–2.045 |
| RSA-2048-keygen | single | 0 | 22644.0000 | 25235.0000 | 0.997 | 0.844–1.244 |

The [RSA driver](../rsa_benchmark/README.md) loads the same key on both sides. Jvav can reuse public Montgomery constants through `public_key.prepare()`. The `-raw` rows include rebuilding them for every call. OpenSSL keeps its imported key in both cases. The private path keeps fresh message and CRT exponent blinding and verifies its result before release. RSA key generation depends on randomized prime selection and has wide run-to-run variation.

A development CPU profile attributed about 72% of RSA-2048 signing samples to Montgomery products. The implementation specializes common widths and processes inverse updates in 32-step batches. The final private-operation timings include those changes. They still exceed the OpenSSL timings for all three sizes.

## What the ARM64 binaries show

The [instruction inventory](arm64.py) compares the union of benchmark fixtures, the same sources compiled with `--no-simd` and the installed libcrypto image. The different library scopes make total code sizes and counts unsuitable for ranking implementations. These are static instruction sites. Hardware availability and runtime dispatch determine what actually executes.

| Instruction family | Jvav | Jvav portable | OpenSSL |
| --- | ---: | ---: | ---: |
| AES | 2591 | 0 | 10025 |
| Polynomial multiply | 204 | 0 | 828 |
| SHA-1 | 72 | 0 | 1417 |
| SHA-256 | 112 | 0 | 1105 |
| SHA-512 | 288 | 0 | 1585 |
| SHA-3 extensions | 3409 | 0 | 458 |
| SM3 | 0 | 0 | 219 |
| SM4 | 0 | 0 | 385 |

- **Dispatch.** Both accelerated images contain AES, polynomial multiplication and SHA instructions. Jvav uses NEON register tables for SM4, with [EOR3](https://www.scs.stanford.edu/~zyedidia/arm64/eor3_advsimd.html) when SHA3 is available. OpenSSL also contains dedicated SM3 and SM4 instructions. Their presence does not identify the path taken on this processor.
- **Timing controls.** The inventory matched 53 Jvav sites that save DIT, enable it, issue barriers, call a guarded kernel and restore the saved state, following [Apple's DIT guidance](https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms). The checks cover selected generated kernels. They do not establish the state of external callers, the OpenSSL runtime, fallback code or whole protocols.
- **Clearing and comparison.** Jvav retained vector zeroing, byte tail stores and scalar zero stores for RSA scratch. The installed [OpenSSL cleanser](https://docs.openssl.org/4.0/man3/OPENSSL_malloc/) contains byte and word zero stores. Both `constant_time_equal` and [CRYPTO_memcmp](https://docs.openssl.org/4.0/man3/CRYPTO_memcmp/) contain XOR and OR operations. Instruction counts alone cannot establish complete erasure, alias lifetimes or data-independent timing.
- **Functional checks.** The [test guide](../README.md) separates standard vectors, rejected inputs, interoperability, memory ownership and optimized LLVM arithmetic equivalence. The latter covers integer select, both writes of swap, and bounded scalar ML-KEM operations. These checks do not establish whole-library security or rule out side channels.

The only direct dependency of either Jvav fixture library was libSystem. A separate local SM4 fixture reported the SHA3 extension as unavailable while retaining the host DIT check. Both native variants passed the SM4 block and RFC 8998 tests and agreed at 14 message lengths in GCM and CCM, including rejection with the destination untouched.

## Scope and reproduction

The paired run covers the listed EVP counterparts. BLAKE3, bcrypt, XChaCha20-Poly1305, storage providers, wire formats and full TLS connections have separate functional tests. SLH-DSA performance covers four 128-bit profiles. Cross-library functional tests covered all twelve parameter sets. On the x86-64 cross-build, accelerated AES-CCM, CBC and XTS functions contained AES-NI instructions, which were absent from the corresponding portable build. This host could not execute those x86-64 binaries.

- Host `macOS-27.2.1-arm64-arm-64bit-Mach-O` and C driver compiler `Apple clang version 21.0.0 (clang-2100.5.3.3)`.
- Mamba executable SHA-256 `548973268f539fbfd602fee6e1f4ae0c328fed531a54d83b71a5aa6f68235a6d`.
- OpenSSL library SHA-256 `eb4e14b7f6ef10df40a60f7a078920c44e6b24be23f76eb1f657142becfeb4e7`.
- The [full comparison command](README.md#full-comparison) writes per-process raw measurements, environment metadata, fixture hashes and the combined summary. The table here covers 9,648 alternating pairs.
