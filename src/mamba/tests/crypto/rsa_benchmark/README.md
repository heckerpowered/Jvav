# RSA interoperability and CPU comparison

Run from the repository root with a hosted LLVM build of Mamba. The Jvav implementation uses the system random source. The interop runner uses the local OpenSSL 3+ CLI, and the [benchmark driver](compare.c) links OpenSSL for comparison. All keys are temporary test fixtures.

```sh
python3 -B src/mamba/tests/crypto/verify_rsa_private.py build/mamba -O2 --extended
python3 -B src/mamba/tests/crypto/verify_rsa_private.py build/mamba -O0
```

The [test runner](../verify_rsa_private.py) checks the existing NIST signature vectors, [RFC 8017](https://www.rfc-editor.org/rfc/rfc8017.html) encodings, invalid inputs, entropy failures and secret cleanup. It generates a 2048-bit key and checks signatures and OAEP in both directions with OpenSSL when available. Set `OPENSSL` to select the executable. The extended run adds 2050-, 3072-, 4096- and 8192-bit keys and imports a 2049-bit test key with a public exponent wider than 32 bits. Generating the largest key may take several minutes.

## Matched measurements

Use the [shared benchmark runner](../benchmark/README.md) and a new output directory.

```sh
python3 -B src/mamba/tests/crypto/benchmark/run.py build/mamba build/rsa-comparison \
    --driver src/mamba/tests/crypto/rsa_benchmark/compare.c \
    --source src/mamba/tests/crypto/rsa_benchmark/rsa_calls.jvav
```

Each process creates fresh 2048-, 3072- and 4096-bit RSA keys and supplies the same keys to both implementations. The timed calls start with an imported key and include per-operation setup. PSS uses a precomputed 32-byte digest, SHA-256, MGF1-SHA-256 and a 32-byte salt. OAEP uses a 32-byte message, SHA-256, MGF1-SHA-256 and the empty label. The driver verifies the final randomized signature or decrypts the final randomized ciphertext from each batch with the other implementation outside the timer.

For PSS verification and OAEP encryption the primary rows reuse a Jvav `rsa_public_context` and an OpenSSL `EVP_PKEY`. The rows ending in `-raw` repeat the comparison with Jvav's byte-oriented entry points, which include modulus setup on every call. The OpenSSL key stays loaded in both comparisons. Private operations always include fresh blinding and a result check on the Jvav side.

For full-width 2048-, 3072- and 4096-bit **public** moduli, preparation computes the Montgomery constant `R² mod n` by normalized long division. The quotient corrections depend on the public modulus. The [division estimate](https://go.dev/src/math/big/natdiv.go) allows up to two corrections. The CRT factors and candidate primes retain the original Montgomery setup. The test runner compares public exponentiation with Python's modular `pow` on both sides of the normalization boundary.

The RSA-2048 key generation row uses one fresh key per sample and includes exporting the modulus, private exponent and five CRT components. OpenSSL checks every generated key outside the timer. Prime selection and machine load both contribute to run-to-run variation. The measurements describe process CPU time and provide no assurance about side-channel resistance.
