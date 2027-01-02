# Matched native crypto benchmarks

See the [Apple M3 measurements and instruction inventory](MEASUREMENTS.md) and [all 268 timings](apple-m3.csv) for a recorded run. The results depend on the CPU, build and provider.

Use a hosted LLVM build of Mamba, Python 3.8+, a C11 compiler with a POSIX process CPU clock and OpenSSL 3 or later. Run from the repository root. Choose a new output directory for each run.

```sh
python3 -B src/mamba/tests/crypto/benchmark/run.py build/mamba build/crypto-comparison
python3 -B src/mamba/tests/crypto/benchmark/summary.py build/crypto-comparison
```

The first command builds a Jvav fixture library at `-O2` and a C driver at `-O3`, runs the comparison and writes the report. Only the driver links OpenSSL. The second command rebuilds the report from saved data. Use `OPENSSL_PREFIX` or `--openssl-prefix` for a nonstandard installation, `CC` for the C compiler and `--cpu` to record a processor model. Use `--quick` for a smoke run with two pairs in one process. Its timings are unsuitable for performance conclusions.

## Full comparison

Run the twelve groups serially on an installation with all the matching EVP algorithms. The core group can run on older releases. The `auth` driver uses [EVP_DigestSqueeze](https://docs.openssl.org/4.0/man3/EVP_DigestInit/) from OpenSSL 3.3 or later. The [post-quantum driver](pq/README.md) requires support for explicit test randomness.

```sh
python3 -B src/mamba/tests/crypto/benchmark/run.py build/mamba build/crypto-full --all
python3 -B src/mamba/tests/crypto/benchmark/summary.py build/crypto-full
```

The combined report links back to the raw comparisons and lists every row whose median paired Jvav CPU time exceeds OpenSSL's. It checks that the compiler hash, platform, C compiler, OpenSSL runtime version, process count and pair count match across groups. Use a fresh output directory when rerunning a measurement.

| Group | Additional work |
| --- | --- |
| `auth` | Incremental SHA-2, SHA-3, SHAKE and HMAC, HKDF Extract and Expand, AES-128-CCM with 8- and 16-byte tags |
| `pbkdf2` | WinZip AES output sizes and HMAC-SHA-256/384/512 at 1,000 and 100,000 iterations |
| `aes_modes` | CBC, XTS, key wrapping with and without padding, GCM-SIV |
| `argon2`, `scrypt` | Password derivation at multiple memory costs |
| `blake` | BLAKE2b and BLAKE2s |
| `ecdsa`, `rsa` | NIST curve signing, RSA-2048 key generation, [PSS and OAEP at 2048, 3072 and 4096 bits](../rsa_benchmark/README.md) with separate prepared and raw public keys |
| `pq`, `slhdsa` | ML-KEM, ML-DSA and selected SLH-DSA profiles |
| `sm` | SM2 operations, SM3 and HMAC-SM3, SM4-GCM and SM4-CCM |

The [incremental driver](auth.c) sends sixteen 1 KiB chunks per message. Each call starts a fresh state. Both SHAKE readers produce 512 bytes in two reads of 137 and 375 bytes. HKDF uses a 32-byte input key, 16-byte salt and 24-byte context. The byte count in the HKDF and PBKDF2 rows is the derived length. The CCM rows use a 12-byte nonce, 13 bytes of associated data and the indicated payload size. These public, repeated inputs are only for reproducing the measurements.

## macOS ARM64 instruction inventory

Set `OPENSSL_PREFIX` to the same installation. Make LLVM's `llvm-objdump` available on `PATH` or pass `--objdump`. The command builds the accelerated and `--no-simd` fixtures independently.

```sh
python3 -B src/mamba/tests/crypto/benchmark/arm64.py build/mamba build/crypto-arm64
```

The inventory builds the union of the benchmark fixtures and records static instruction-family counts, dependencies and hashes. The installed libcrypto image includes algorithms and optional CPU paths outside the fixtures. Counts do not indicate which paths ran. The script additionally checks the ordering of the Jvav DIT guard sequences and lists zero stores and logical operations within named clearing and comparison functions. [Functional IR checks](../verify_equivalence.py) and the [dispatch and fallback tests](../verify_acceleration.py) cover separate properties. These checks do not establish end-to-end constant-time execution.

## Workloads

The core driver repeats the original 99 comparisons. Several operations appear in more than one group.

| Group | Rows | Inputs and setup |
| --- | ---: | --- |
| `single` | 14 | X25519, Ed25519 with 32-byte messages, ECDSA over the RFC 6979 `sample` message, 16 KiB authenticated encryption and digests. EVP imports raw keys and creates operation contexts on demand. |
| `reuse` | 16 | Reused EVP keys or contexts. The two X25519 rows distinguish key reuse from reuse of the derivation context. Both ECDSA implementations receive the same precomputed digest. |
| `rotating` | 3 | P-256, P-384 and P-521 verification. Each process creates 64 throwaway keys and signatures per curve. Each pair cycles through complete sets in the same order. |
| `digests` | 24 | SHA-256, SHA-512 and SHA3-256 from 0 bytes to 1 MiB. Each EVP invocation includes initialization, update and finalization. |
| `records` | 42 | AES-128-GCM, AES-256-GCM and ChaCha20-Poly1305 encryption and authenticated decryption from 16 bytes to 16 KiB. |

Jvav uses the native one-shot fixtures throughout. Records have a 12-byte nonce, 5 bytes of additional authenticated data and a 16-byte tag. Only public test records are repeated. Never copy the fixed keys or nonce pattern into application code.

## Interpreting the report

Each of three independent processes warms up the implementations, then alternates which side runs first over 12 pairs. The timer covers only the inner loop. Each side calibrates its own call count for about 25 ms of process CPU time, 12 ms for the digest sweep and 15 ms for the record sweep. Rotating fixtures use fixed counts. The driver checks operation status during the loop and compares the final output of every measured batch outside the timer.

`run-N.csv` stores batch durations in nanoseconds and actual call counts. `results.md` and `summary.csv` show median microseconds per operation, the median of the per-pair time ratios and the range of process-level median ratios. `environment.json` records the compiler and fixture hashes, commands, platform and OpenSSL runtime version. Performance depends on the machine, its load, the available instruction set and provider configuration.

## Adding a workload

Pass `--driver path/to/driver.c` and one `--source path/to/fixture.jvav` per Jvav input. Optional `--input path/to/data` feeds the same bytes to every process on standard input. `--runs` and `--pairs` override the defaults. Use an even pair count to balance which implementation runs first.

Include `timing.h` before the other headers. Call `benchmark_header()` once, then `compare("single", "operation", bytes, run, &input, output_bytes, 0)` for each workload. The suite, operation and byte count uniquely identify a row. Keep the names free of commas, quotes and newlines. Reserve standard output for the CSV.

The batch callback has the signature `void run(const void *input, bool jvav, byte *out, unsigned calls)`. It performs exactly `calls` operations, checks the status of every call and writes the complete result into `out`. A zero last argument to `compare` selects calibration. For a fixed number of calls, pass the count and ensure the callback writes the same set of results for both implementations. Verification-only operations can pass zero output bytes and check every return value.

For randomized outputs, use `compare_checked` with one extra argument, a callback of type `void validate(const void *input, bool jvav, const byte *out)`. The callback checks the output outside the timer after warmup and after each measured batch. Use `check(condition)` to stop the run on failure.
