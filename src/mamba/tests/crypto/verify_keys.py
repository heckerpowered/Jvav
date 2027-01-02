"""Check the application key APIs with public vectors and a separate HKDF calculation."""

import ctypes as c
import hashlib
import hmac
import json

from verify import HERE, I, N, P, run_checks


def check_agreement(lib):
    run = lib.run_agreement
    run.argtypes = [P, I, P, N, P, N, P, N]
    run.restype = I
    # RFC 7748 section 6.1 and the three ECDH examples used by verify_https.py.
    vectors = [{
        "private": "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a",
        "public": "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a",
        "peer": "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f",
        "secret": "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742",
    }, *json.loads((HERE / "nist.json").read_text())]
    for suite, case in enumerate(vectors, start=1):
        private, public, peer, raw = (bytes.fromhex(case[k]) for k in ("private", "public", "peer", "secret"))
        for context in (b"", b"record\x00version\xff"):
            out = c.create_string_buffer(32)
            status = run(out, suite, private, len(private), peer, len(peer), context, len(context))
            assert status == 0, (suite, status)
            transcript = b"Jvav agreement v1" + bytes([suite]) + b"".join(sorted([public, peer])) + context
            info = hashlib.sha256(transcript).digest()
            prk = hmac.digest(bytes(32), raw, "sha256")
            assert out.raw == hmac.digest(prk, info + b"\x01", "sha256"), (suite, context)


def check_kem_imports(lib):
    run = lib.run_kem_key_import
    run.argtypes = [I, P, P, P]
    run.restype = I
    ranks = {"ML-KEM-512": 2, "ML-KEM-768": 3, "ML-KEM-1024": 4}
    for case in json.loads((HERE / "mlkem.json").read_text()):
        name = case["parameterSet"]
        status = run(ranks[name], *(bytes.fromhex(case[k]) for k in ("seed", "ek_sha256", "dk_sha256")))
        assert status == 0, (name, status)


def check_keys(lib):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    for name in ("ed_signer", "ml_signers", "agreement_contexts", "hybrid_import"):
        status = lib["run_" + name]()
        assert status == 0, (name, status)
        assert lib[heap + "remaining"]() == live, name
        assert lib[heap + "dirty_bytes"]() == 0, name
    for check in (check_agreement, check_kem_imports):
        check(lib)
        assert lib[heap + "remaining"]() == live, check.__name__
        assert lib[heap + "dirty_bytes"]() == 0, check.__name__
    print("Signing, agreement, ML-KEM and hybrid key imports and lifetimes passed")


if __name__ == "__main__":
    run_checks([(("key_operations", "cryptography_heap", "cryptography_random"), check_keys)])
