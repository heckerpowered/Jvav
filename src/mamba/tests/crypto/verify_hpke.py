"""RFC 9180 and X-Wing vectors, native heap checks and optional OpenSSL HPKE interop."""

import ctypes as c
import ctypes.util
from contextlib import ExitStack
import hashlib
import hmac
import json
import os

from verify import HERE, I, N, P, run_checks


# All X25519, P-256 and P-521 cases from RFC 9180 [TestVectors], cfrg/draft-irtf-cfrg-hpke
# commit 5f503c564da00b0687b3de75f1dfbdfc4079ad31. The ciphertext digest
# covers all 257 full ciphertexts in sequence, including their tags.
# X-Wing uses draft-connolly-cfrg-xwing-kem-11 Appendix C, compressed
# with SHA-256 for the 1216-byte public key and 1120-byte ciphertext.
VECTORS = json.loads((HERE / "hpke.json").read_text())
PUBLIC_SIZE = {16: 65, 17: 97, 18: 133, 32: 32}


def xwing_export(shared):
    # Independently bind the IANA KEM ID and derive three HKDF blocks.
    suite = b"HPKE-v1HPKE" + bytes.fromhex("647a00010001")

    def extract(salt, label):
        return hmac.digest(salt, suite + label, "sha256")

    def expand(prk, label, context, length):
        info = length.to_bytes(2, "big") + suite + label + context
        out = previous = b""
        for i in range(1, length // 32 + 1):
            previous = hmac.digest(prk, previous + info + bytes([i]), "sha256")
            out += previous
        return out

    schedule = b"\0" + extract(b"", b"psk_id_hash") + extract(b"", b"info_hash")
    exporter = expand(extract(shared, b"secret"), b"exp", schedule, 32)
    return expand(exporter, b"sec", b"hybrid exporter", 96)


def check_xwing(lib):
    run = lib.run_xwing_vector
    run.argtypes = [P, P, P]
    run.restype = I
    for i, vector in enumerate(VECTORS["xwing"]):
        out = c.create_string_buffer(2496)
        seed = bytes.fromhex(vector["seed"])
        result = run(out, seed, bytes.fromhex(vector["eseed"]))
        assert result == 0, (i, result)
        assert hashlib.sha256(out.raw[:1216]).hexdigest() == vector["pk_sha256"]
        assert hashlib.sha256(out.raw[1216:2336]).hexdigest() == vector["ct_sha256"]
        shared = bytes.fromhex(vector["ss"])
        assert out.raw[2336:2368] == shared
        assert out.raw[2368:2400] == hashlib.shake_256(seed).digest(32)
        assert out.raw[2400:] == xwing_export(shared)
    print("X-Wing key generation, encapsulation, decapsulation and HPKE export passed")


def run_vector(lib, vector):
    run = lib.run_hpke_vector
    run.argtypes = [P, I, I, I, I, P, P, P]
    run.restype = I
    kem = vector["kem_id"]
    width = PUBLIC_SIZE[kem]
    aead = vector["aead_id"]
    length = 2 * width + 96 + (0 if aead == 65535 else 257 * 45)
    out = c.create_string_buffer(length)
    inputs = [bytes.fromhex(vector.get(name, "")) for name in ("ikmR", "ikmE", "ikmS")]
    status = run(out, kem, vector["mode"], vector["kdf_id"], aead, *inputs)
    assert status == 0, (kem, vector["mode"], vector["kdf_id"], aead, status)
    result = out.raw
    return result[:width], result[width:2 * width], result[2 * width:2 * width + 96], result[2 * width + 96:]


def p384_case(vector, kdf):
    keys = {name: hashlib.sha384(bytes.fromhex(vector[name])).hexdigest()
            for name in ("ikmR", "ikmE", "ikmS") if name in vector}
    return {**keys, "kem_id": 17, "mode": vector["mode"], "kdf_id": kdf, "aead_id": vector["aead_id"]}


def check_vectors(lib):
    for vector in VECTORS["rfc9180"]:
        public, enc, exports, ciphertexts = run_vector(lib, vector)
        assert public.hex() == vector["pkRm"]
        assert enc.hex() == vector["enc"]
        assert exports.hex() == "".join(vector["exports"])
        if vector["aead_id"] != 65535:
            assert hashlib.sha256(ciphertexts).hexdigest() == vector["ct_sha256"]
    print("RFC 9180 X25519, P-256 and P-521 vectors passed, including 18504 records and 288 exports")
    # Always exercise P-384 even without a local OpenSSL. This is SHA-256 of
    # pkR || enc || all three exports || 257 ciphertexts, checked with OpenSSL 4.0.3.
    case = next(v for v in VECTORS["rfc9180"] if (v["kem_id"], v["mode"], v["kdf_id"], v["aead_id"]) == (16, 3, 1, 2))
    outputs = run_vector(lib, p384_case(case, 2))
    assert hashlib.sha256(b"".join(outputs)).hexdigest() == "f95107b20851ae3fec9a21619feb7456b73db9a6b3d4a2435cbb3bba89046088"


class Suite(c.Structure):
    _fields_ = [(field, c.c_uint16) for field in ("kem_id", "kdf_id", "aead_id")]


def check_openssl(lib):
    # EVP only serves as a test oracle. Use JVAV_TEST_LIBCRYPTO to select a
    # specific installation on systems where the default lacks RFC 9180.
    explicit = os.getenv("JVAV_TEST_LIBCRYPTO")
    path = explicit or ctypes.util.find_library("crypto")
    crypto = c.CDLL(path) if path else None
    if not explicit and not hasattr(crypto, "OSSL_HPKE_CTX_new"):
        print("OpenSSL HPKE unavailable, skipping cross-library checks")
        return

    def bind(name, args, result=I):
        fn = getattr(crypto, name)
        fn.argtypes = args
        fn.restype = result
        return fn

    keygen = bind("OSSL_HPKE_keygen", [Suite, P, P, P, P, N, P, P])
    free_key = bind("EVP_PKEY_free", [P], None)
    new = bind("OSSL_HPKE_CTX_new", [I, Suite, I, P, P], P)
    free = bind("OSSL_HPKE_CTX_free", [P], None)
    set_psk = bind("OSSL_HPKE_CTX_set1_psk", [P, P, P, N])
    set_auth = bind("OSSL_HPKE_CTX_set1_authpriv", [P, P])
    set_peer = bind("OSSL_HPKE_CTX_set1_authpub", [P, P, N])
    set_ikm = bind("OSSL_HPKE_CTX_set1_ikme", [P, P, N])
    encap = bind("OSSL_HPKE_encap", [P, P, P, P, N, P, N])
    decap = bind("OSSL_HPKE_decap", [P, P, N, P, P, N])
    export = bind("OSSL_HPKE_export", [P, P, N, P, N])
    seal = bind("OSSL_HPKE_seal", [P, P, P, P, N, P, N])
    decrypt = bind("OSSL_HPKE_open", [P, P, P, P, N, P, N])
    info = b"Ode on a Grecian Urn"
    psk = bytes.fromhex("0247fd33b913760fa1fa51e1892d9f307fbe65eb171e8132c2af18555a738b82")
    pt = b"Beauty is truth, truth beauty"

    def generate(stack, suite, ikm):
        width = PUBLIC_SIZE[suite.kem_id]
        pk, sk, size = c.create_string_buffer(width), P(), N(width)
        seed = bytes.fromhex(ikm)
        assert keygen(suite, pk, c.byref(size), c.byref(sk), seed, len(seed), None, None) == 1
        stack.callback(free_key, sk)
        assert size.value == width
        return pk.raw, sk

    def compare(stack, case):
        public, encapsulated, exports, ciphertexts = run_vector(lib, case)
        width = len(public)
        mode = case["mode"]
        suite = Suite(case["kem_id"], case["kdf_id"], case["aead_id"])
        sender, receiver = new(mode, suite, 0, None, None), new(mode, suite, 1, None, None)
        for ctx in (sender, receiver):
            assert ctx
            stack.callback(free, ctx)
            if mode & 1:
                assert set_psk(ctx, b"Ennyn Durin aran Moria", psk, len(psk)) == 1
        if mode & 2:
            peer, private = generate(stack, suite, case["ikmS"])
            assert set_peer(receiver, peer, len(peer)) == 1
            assert set_auth(sender, private) == 1
        pk, sk = generate(stack, suite, case["ikmR"])
        assert pk == public
        ephemeral = bytes.fromhex(case["ikmE"])
        assert set_ikm(sender, ephemeral, len(ephemeral)) == 1
        enc, size = c.create_string_buffer(width), N(width)
        assert encap(sender, enc, c.byref(size), public, width, info, len(info)) == 1
        assert size.value == width and enc.raw == encapsulated
        assert decap(receiver, encapsulated, width, sk, info, len(info)) == 1
        for ctx in (sender, receiver):
            exported = c.create_string_buffer(32)
            for i, label in enumerate((b"", b"\0", b"TestContext")):
                assert export(ctx, exported, 32, label, len(label)) == 1
                assert exported.raw == exports[i * 32:(i + 1) * 32]
        if suite.aead_id != 65535:
            ct, clear = c.create_string_buffer(45), c.create_string_buffer(45)
            for i in range(257):
                aad = f"Count-{i}".encode()
                expected = ciphertexts[45 * i:45 * (i + 1)]
                size.value = 45
                assert seal(sender, ct, c.byref(size), aad, len(aad), pt, len(pt)) == 1
                assert size.value == 45 and ct.raw == expected
                assert decrypt(receiver, clear, c.byref(size), aad, len(aad), expected, 45) == 1
                assert clear.raw[:size.value] == pt

    # RFC 9180's published vectors omit HKDF-SHA384 and P-384. Vary the KDF
    # with the same keys and also generate deterministic public P-384 fixtures.
    for vector in VECTORS["rfc9180"]:
        if vector["kdf_id"] == 1:
            for kdf in (1, 2, 3):
                with ExitStack() as stack:
                    compare(stack, {**vector, "kdf_id": kdf})
                if vector["kem_id"] == 16:
                    with ExitStack() as stack:
                        compare(stack, p384_case(vector, kdf))
    print("OpenSSL HPKE interop passed for 192 DHKEM/mode/KDF/AEAD combinations")


def check_failures(lib):
    for name in ("run_hpke_failures", "run_hpke_lifetime", "run_xwing_failures", "run_hpke_nist"):
        status = lib[name]()
        assert status == 0, (name, status)
    print("HPKE rejection, context aliasing, retry, export limits and clearing passed")


def check_hpke(lib):
    heap = "std.memory.resource."
    before = lib[heap + "remaining"]()
    for check in (check_vectors, check_xwing, check_failures, check_openssl):
        check(lib)
        assert lib[heap + "remaining"]() == before, check.__name__
        assert lib[heap + "dirty_bytes"]() == 0, check.__name__


if __name__ == "__main__":
    run_checks([(("hpke_vectors", "cryptography_random", "cryptography_heap"), check_hpke)])
