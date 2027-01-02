"""FIPS 205 SLH-DSA, HashSLH-DSA and bidirectional OpenSSL interoperability."""

import ctypes as c
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from verify import HERE, I, N, P, run_checks


# Enum order in std.cryptography.primitives.slhdsa. Each size is in bytes.
ALGORITHMS = [f"SLH-DSA-{family}-{bits}{variant}" for family in ("SHA2", "SHAKE")
              for bits in (128, 192, 256) for variant in ("s", "f")]
SIGNATURE_SIZES = (7856, 17088, 16224, 35664, 29792, 49856)
PREHASHES = ("none", "SHA2-256", "SHA2-384", "SHA2-512", "SHA2-224", "SHA2-512/224", "SHA2-512/256",
             "SHA3-224", "SHA3-256", "SHA3-384", "SHA3-512", "SHAKE-128", "SHAKE-256")


def check_openssl(openssl, name, sk, data, context, signature, verify):
    # Recreate the public ACVP fixture with the OpenSSL test-only seed parameter.
    # Check the Jvav signature with a public-only key, then check a fresh OpenSSL
    # signature over different bytes in Jvav. Include a NUL in the binary context.
    with tempfile.TemporaryDirectory() as tmp:
        key, pub, message, sig = (Path(tmp) / file for file in ("key.pem", "pub.der", "message", "signature"))
        seed = sk[:3 * len(sk) // 4]
        subprocess.run([openssl, "genpkey", "-algorithm", name, "-pkeyopt", "hexseed:" + seed.hex(), "-out", key], check=True)
        subprocess.run([openssl, "pkey", "-in", key, "-pubout", "-outform", "DER", "-out", pub], check=True)
        pk = sk[len(sk) // 2:]
        assert pub.read_bytes().endswith(pk), (name, "OpenSSL keygen")
        message.write_bytes(data)
        sig.write_bytes(signature)
        args = [openssl, "pkeyutl", "-rawin", "-in", message]
        options = ["-pkeyopt", "hexcontext-string:" + context.hex()] if context else []
        subprocess.run([*args, "-verify", "-pubin", "-keyform", "DER", "-inkey", pub, "-sigfile", sig, *options], check=True, stdout=subprocess.PIPE)
        other = bytes(range(256)) * 4
        domain = b"Jvav\0\xff"
        message.write_bytes(other)
        signed = subprocess.check_output([*args, "-sign", "-inkey", key, "-pkeyopt", "hexcontext-string:" + domain.hex()])
        assert verify(signed, pk, other, domain, ALGORITHMS.index(name), 0), (name, "OpenSSL sign")


def check_slhdsa(lib):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    released = lib[heap + "released"]()
    status = lib.run_slhdsa_keys()
    assert status == 0, ("SLH-DSA key API", status)
    assert lib[heap + "remaining"]() == live
    assert lib[heap + "released"]() > released and lib[heap + "dirty_bytes"]() == 0
    print("SLH-DSA key import, signing, entropy failure, clearing and lifetime passed", flush=True)

    keygen = lib.run_slhdsa_keygen
    keygen.argtypes = [P, N] * 3 + [I]
    keygen.restype = I
    raw_sign = lib.run_slhdsa_sign
    raw_sign.argtypes = [P, N] * 5 + [I, I]
    raw_sign.restype = I
    raw_verify = lib.run_slhdsa_verify
    raw_verify.argtypes = [P, N] * 4 + [I, I]
    raw_verify.restype = I

    def sign(out, key, data, context, random, algorithm, mode):
        return raw_sign(out, len(out), key, len(key), data, len(data), context, len(context), random, len(random), algorithm, mode)

    def verify(sig, key, data, context, algorithm, mode):
        return raw_verify(sig, len(sig), key, len(key), data, len(data), context, len(context), algorithm, mode)

    # NIST ACVP-Server gen-val/json-files/SLH-DSA-{keyGen,sigGen}-FIPS205
    # internalProjection.json. tcId identifies each sample. Store the raw private
    # key (which contains the seed and public key) and SHA-256 of long signatures.
    cases = json.loads((HERE / "slhdsa.json").read_text())
    assert {v["parameterSet"] for v in cases["keyGen"]} == set(ALGORITHMS)
    assert {v["parameterSet"] for v in cases["sigGen"] if v["hashAlg"] == "none"} == set(ALGORITHMS)
    assert {v["hashAlg"] for v in cases["sigGen"]} == set(PREHASHES)
    for case in cases["keyGen"]:
        name = case["parameterSet"]
        alg = ALGORITHMS.index(name)
        expected = bytes.fromhex(case["sk"])
        n = len(expected) // 4
        seed = expected[:3 * n]
        pk = c.create_string_buffer(2 * n)
        sk = c.create_string_buffer(4 * n)
        assert not keygen(pk, 2 * n, sk, 4 * n, seed, len(seed) - 1, alg)
        assert not keygen(pk, 2 * n - 1, sk, 4 * n, seed, len(seed), alg)
        assert not keygen(pk, 2 * n, sk, 4 * n - 1, seed, len(seed), alg)
        assert pk.raw == bytes(2 * n) and sk.raw == bytes(4 * n)
        assert keygen(pk, 2 * n, sk, 4 * n, seed, len(seed), alg)
        assert sk.raw == expected and pk.raw == expected[2 * n:], (name, case["tcId"])
    print("NIST ACVP keyGen passed for all 12 FIPS 205 parameter sets", flush=True)

    openssl = shutil.which("openssl")
    if openssl:
        listed = subprocess.run([openssl, "list", "-signature-algorithms"], capture_output=True, text=True)
        if listed.returncode or not all(name in listed.stdout for name in ALGORITHMS):
            openssl = None
    for case in cases["sigGen"]:
        name = case["parameterSet"]
        alg = ALGORITHMS.index(name)
        mode = PREHASHES.index(case["hashAlg"])
        sk, message, context, rnd = (bytes.fromhex(case[k]) for k in ("sk", "message", "context", "additionalRandomness"))
        n = len(sk) // 4
        pk = sk[2 * n:]
        size = SIGNATURE_SIZES[alg % 6]
        out = c.create_string_buffer(size)
        assert not sign(out, sk[:-1], message, context, rnd, alg, mode)
        assert not sign(out, sk, message, context, bytes(n - 1), alg, mode)
        assert not sign(out, sk, message, bytes(256), rnd, alg, mode)
        assert not sign(c.create_string_buffer(size - 1), sk, message, context, rnd, alg, mode)
        assert out.raw == bytes(size)
        assert sign(out, sk, message, context, rnd, alg, mode), (name, case["tcId"])
        sig = out.raw
        assert hashlib.sha256(sig).hexdigest() == case["signature_sha256"], (name, case["tcId"])
        assert verify(sig, pk, message, context, alg, mode)
        assert not verify(sig, pk, message + b"!", context, alg, mode)
        assert not verify(sig, pk, message, context[:-1] if context else b"x", alg, mode)
        assert not verify(sig, pk, message, bytes(256), alg, mode)
        assert not verify(sig, pk, message, context, alg, 0 if mode else 1)
        assert not verify(sig, pk, message, context, (alg + 6) % 12, mode)
        assert not verify(sig, pk[:-1], message, context, alg, mode)
        assert not verify(sig[:-1], pk, message, context, alg, mode)
        assert not verify(sig + b"\0", pk, message, context, alg, mode)
        for index in (0, n, size // 2, size - 1):
            bad = sig[:index] + bytes([sig[index] ^ 1]) + sig[index + 1:]
            assert not verify(bad, pk, message, context, alg, mode), (name, index)
        if openssl and not mode:
            check_openssl(openssl, name, sk, message, context, sig, verify)
        if alg == 1 and not mode:
            broken = sk[:-1] + bytes([sk[-1] ^ 1])
            assert not sign(out, broken, message, context, rnd, alg, mode)
            assert out.raw == bytes(size)
    print("NIST ACVP pure signatures, all 12 prehash modes, malformed inputs and mismatches passed")
    print("OpenSSL SLH-DSA passed both ways for all 12 parameter sets" if openssl else "Skipped OpenSSL SLH-DSA (provider unavailable)")


if __name__ == "__main__":
    run_checks([(("slh_signatures", "slh_dsa_keys", "cryptography_heap", "cryptography_random"), check_slhdsa)])
