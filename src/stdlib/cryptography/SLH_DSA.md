# SLH-DSA

The hosted [signing API](slh_dsa.jvav) and [span operations](primitives/slhdsa.jvav) implement all twelve [FIPS 205](https://doi.org/10.6028/NIST.FIPS.205) parameter sets in Jvav. The hosted API draws key material and signing randomness from the operating system. Test-vector agreement does not confer FIPS module validation.

```jvav
import std.cryptography

fun authenticate(): bool {
    val signer = try slh_dsa.create(slh_dsa_algorithm.sha2_128f)
    val verifier = try signer.verifier()
    val signature = try signer.sign("message", "app-v1")
    signer.clear()
    return verifier.verify("message", signature, "app-v1")
}
```

Use the parameter set and context specified by the protocol. A raw public key does not identify the hash family or the signature size. A verifier retains its own public key copy. To verify without a signing key, use `slh_dsa_verifier.from_bytes(public_key, algorithm)` or `slh_dsa.verify_data(public_key, message, signature, algorithm, context)`. A mismatch returns `false`.

To transfer a verification key with its parameter set, use `signer.export_spki()` and `key_format.slh_dsa_from_spki(data)`. For private keys, use `signer.export_encrypted_pkcs8(password)` and `key_format.slh_dsa_from_encrypted_pkcs8(data, password)`. See [key formats](KEY_FORMATS.md) for PEM and raw encodings.

## Sizes and encodings

The default is `slh_dsa_algorithm.sha2_128f`. Substitute `shake` for `sha2` to select the corresponding SHAKE family. The `f` variants favor signing speed and the `s` variants favor shorter signatures. All lengths in the table are bytes.

| Parameters | Seed | Private key | Public key | Signature |
| --- | ---: | ---: | ---: | ---: |
| `sha2_128s`, `shake_128s` | 48 | 64 | 32 | 7,856 |
| `sha2_128f`, `shake_128f` | 48 | 64 | 32 | 17,088 |
| `sha2_192s`, `shake_192s` | 72 | 96 | 48 | 16,224 |
| `sha2_192f`, `shake_192f` | 72 | 96 | 48 | 35,664 |
| `sha2_256s`, `shake_256s` | 96 | 128 | 64 | 29,792 |
| `sha2_256f`, `shake_256f` | 96 | 128 | 64 | 49,856 |

`from_seed(seed, algorithm)` takes independent, uniformly random `SK.seed || SK.prf || PK.seed` components. Preserve the original algorithm alongside the seed and use a fresh seed for each new key. The public key is `PK.seed || PK.root`. The private key is the seed followed by `PK.root`. `from_private_key(private_key, algorithm)` regenerates the top tree to check the root. The overload taking `private_key, public_key, algorithm` checks the supplied public key too.

The private key and the independent copy returned by `export_seed()` are `secret_bytes`. Call `clear()` on each when it is no longer needed. Clearing the pair wipes its shared private key and disables signing. Keep encoded keys unchanged while using them. Authenticate a received public key separately from its length check.

## Signature modes

`sign` and `sign_data` use the hedged variant, which draws fresh bytes for each signature. An entropy failure throws `crypto_error.random_failed`. Use `sign_deterministic` only when the protocol calls for deterministic signing. A context defaults to the empty string and can occupy up to 255 UTF-8 bytes. Signing rejects a longer context with `crypto_error.invalid_length`.

Pure SLH-DSA is the default. For HashSLH-DSA, pass the original message and the same final `slh_dsa_prehash` argument to signing and verification. For example, use `signer.sign(message, context, slh_dsa_prehash.sha512)` and `verifier.verify(message, signature, context, slh_dsa_prehash.sha512)`. The API hashes the message once and includes the hash identifier. SHAKE128 produces 32 prehash bytes and SHAKE256 produces 64. Follow [FIPS 205 §10.2](https://nvlpubs.nist.gov/nistpubs/FIPS/NIST.FIPS.205.pdf) when selecting a prehash. To retain the parameter set's strength, select a hash with at least the corresponding collision and second-preimage strength. SHA-512 is one choice for all twelve sets. Prefer one signature mode per key.

Import `std.cryptography.primitives.slhdsa` for caller-owned buffers and arbitrary byte contexts. Use `slhdsa_parameters_for(algorithm)` to determine the buffer lengths. Keep input and output buffers disjoint. `slhdsa_sign` accepts `n` fresh random bytes, or an empty span for deterministic signing, where `n` is half the public key length.

## Reproduce the checks

From the repository root, use a native LLVM-enabled compiler. The offline suite uses [NIST key-generation cases](https://github.com/usnistgov/ACVP-Server/tree/master/gen-val/json-files/SLH-DSA-keyGen-FIPS205) and [signature-generation cases](https://github.com/usnistgov/ACVP-Server/tree/master/gen-val/json-files/SLH-DSA-sigGen-FIPS205). Case identifiers and SHA-256 digests of the full signatures are in [slhdsa.json](../../mamba/tests/crypto/slhdsa.json). The script also checks public-key verification in both directions with an available [OpenSSL SLH-DSA provider](https://docs.openssl.org/master/man7/EVP_SIGNATURE-SLH-DSA/).

```sh
python3 -B src/mamba/tests/crypto/verify_slhdsa.py build/mamba -O2
```

The [matched benchmark](../../mamba/tests/crypto/benchmark/README.md) requires OpenSSL 3.5 or later with SLH-DSA. Choose a new output directory for each invocation.

```sh
python3 -B src/mamba/tests/crypto/benchmark/run.py build/mamba build/slh-comparison \
    --driver src/mamba/tests/crypto/benchmark_slhdsa.c \
    --source src/mamba/tests/crypto/slh_signatures.jvav
```

The default matrix covers SHA2-128f, SHA2-128s, SHAKE-128f and SHAKE-128s. Prefix the command with `CC="cc -DSLH_DSA_ALL"` to measure all twelve sets. Each generates keys from identical synthetic seeds and compares both encoded keys. Signing and verification reuse preloaded keys and a 512-byte message with a four-byte binary context. OpenSSL reuses its EVP context and initializes each operation inside the timer. The signers use deterministic pure mode so the driver can compare every signature byte. Key generation includes EVP key construction, export and release. No workload times an entropy source.
