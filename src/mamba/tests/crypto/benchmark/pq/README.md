# ML-KEM and ML-DSA CPU comparison

Run from the repository root with the [native benchmark tools](../README.md) and OpenSSL 3.5 or later. The selected provider must support all six parameter sets, raw key import and export, and explicit test entropy. The driver fails if the operations or outputs disagree.

```sh
python3 -B src/mamba/tests/crypto/benchmark/run.py build/mamba build/pq-comparison \
    --driver src/mamba/tests/crypto/benchmark/pq/compare.c \
    --source src/mamba/tests/crypto/mlkem.jvav \
    --source src/mamba/tests/tls/mldsa.jvav
```

Each batch rotates through the same 32 public fixtures, generated from the algorithm name and a one-byte index using SHAKE256. Fixture preparation and comparison run outside the timer. The driver checks every status and compares every output byte in the batch. It also tests signatures and encapsulations in both directions before timing.

| Operation | Calls per batch | Inputs and outputs |
| --- | ---: | --- |
| ML-KEM key generation | 512 | 64-byte seed, encoded public and expanded private keys |
| ML-KEM encapsulation | 512 | Public key and 32 test bytes, ciphertext and shared secret |
| ML-KEM decapsulation | 512 | Expanded private key and ciphertext, shared secret |
| ML-DSA key generation | 128 | 32-byte seed, encoded public and expanded private keys |
| ML-DSA signing | 32 | Expanded private key, 512-byte message, empty context and 32 test bytes, complete signature |
| ML-DSA verification | 128 | Public key, same message and context, complete signature |

The test supplies the same seeds and per-operation randomness to Jvav and EVP. This matches the ML-DSA rejection sampling workload across implementations. The EVP parameters [`ikme`](https://docs.openssl.org/4.0/man7/EVP_KEM-ML-KEM/) and [`test-entropy`](https://docs.openssl.org/4.0/man7/EVP_SIGNATURE-ML-DSA/) are for tests only. These measurements exclude generation of random input by the application.

Each key generation starts with a seed and ends with both raw keys. The EVP time includes context creation, key generation, export and cleanup. For the other operations, the one-shot group imports the relevant raw key and allocates a fresh EVP context for each call. The reuse group prepares an EVP key and context per fixture. It still initializes each operation. Jvav uses the same span-based primitives in both groups. The report counts only message bytes, so ML-KEM and key generation rows show zero.
