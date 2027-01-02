# Native cryptography checks

Run from the repository root on macOS or Linux with the hosted LLVM compiler, a C compiler and Python 3 with assertions enabled. The scripts build local fixtures in temporary directories. The [application guide](../../../stdlib/cryptography/README.md) and [primitive reference](../../../stdlib/cryptography/primitives/README.md) explain the APIs.

## Offline checks

Use a recent OpenSSL CLI and its matching libcrypto for the broadest algorithm coverage. Some cross-library checks also use Node.js, libsodium and a JDK. Put the tools on `PATH`. If the dynamic linker finds a different library, set `JVAV_TEST_LIBCRYPTO` and `JVAV_TEST_LIBSODIUM` to the desired library files. The LLVM equivalence checks require the `z3` executable. Review the output for skipped or unavailable providers.

```sh
set -e
compiler=build/mamba
tests=src/mamba/tests/crypto
for script in "$tests"/verify.py "$tests"/verify_*.py "$tests"/x25519.py
do
    python3 -B "$script" "$compiler" -O2
done
python3 -B src/mamba/tools/nist_tables.py --check
```

For a focused run choose one script from the table.

| Contract | Checks |
| --- | --- |
| Explicit buffers, tags and output on failure | [HTTPS primitives](verify_https.py), [AES modes](verify_aes_modes.py), [packets](verify_aead_packets.py) |
| Incremental input, repeated output and files | [Digests and HMAC](verify_incremental.py), [BLAKE](verify_blake.py), [streams](verify_streams.py) |
| Passwords, key derivation and one-time codes | [Argon2id](verify_passwords.py), [PBKDF2](verify_pbkdf2.py), [scrypt and bcrypt](verify_scrypt_bcrypt.py), [tokens](verify_tokens.py) |
| Signatures and key agreement | [Application API](verify_cryptography.py), [ECDSA](verify_ecdsa.py), [RSA](rsa_benchmark/README.md), [SLH-DSA](verify_slhdsa.py), [SM](verify_sm.py) |
| Encapsulation and authenticated messaging | [HPKE and X-Wing](verify_hpke.py), [multi-recipient messages](verify_messages.py), [Noise KK](verify_session.py) |
| Keys and certificates | [Object lifetimes](verify_keys.py), [DER and PEM](verify_key_formats.py), [JWK](verify_jwk.py), [PKCS #12](verify_pkcs12.py), [X.509 and CSR](verify_x509.py) |
| Rotation, destruction and storage | [Managed keys](verify_managed_key.py), [mocked system providers](verify_system_store.py) |
| Generated code | [Native dispatch versus portable output](verify_acceleration.py), [bounded arithmetic equivalence](verify_equivalence.py) |

## Extended checks

The RSA run exercises odd widths and keys up to 8192 bits. The store checks use simulated services and cross-compile target objects. They leave the user's key stores untouched. The ZIP checks use a local `bsdtar` and exercise plain and encrypted archives at two optimization levels.

```sh
python3 -B src/mamba/tests/crypto/verify_rsa_private.py build/mamba -O2 --extended
python3 -B src/mamba/tests/crypto/verify_system_store.py build/mamba -O2 --cross
python3 -B test/stdlib/zip_interop.py build/mamba
python3 -B test/stdlib/zip_files.py build/mamba
```

The [TLS and DNS tests](../tls/verify.py) use local loopback sockets and temporary test credentials. Pass `--vectors-only` to restrict the run to the offline vectors.

```sh
python3 -B src/mamba/tests/tls/verify.py build/mamba -O2 --openssl "$(command -v openssl)"
```

Run [matched CPU measurements and the ARM64 instruction inventory](benchmark/README.md) separately from these checks. The arithmetic proofs, functional tests and instruction counts each cover different properties. None establishes a whole-program timing guarantee.
