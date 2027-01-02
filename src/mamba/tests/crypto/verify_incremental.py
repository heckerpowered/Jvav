"""Exercise incremental SHA-3, SHAKE readers, keyed transcripts and HKDF-SHA512."""

import ctypes as c
import hashlib
import hmac

from verify import I, N, P, run_checks


def check_transcripts(lib):
    run = lib.run_incremental_hash
    run.argtypes = [P, N, P, N, N, N, P, N, I]
    run.restype = I

    def check(op, data, cut, digest, key=b"", output_cut=0):
        whole = digest(data)
        size = len(whole)
        dst = c.create_string_buffer(b"\xa5" * (3 * size + 1), 3 * size + 1)
        status = run(dst, size, data, len(data), cut, output_cut, key, len(key), op)
        case = (op, len(data), cut, size, output_cut, len(key))
        assert status == 0, (case, status)
        assert dst.raw == digest(data[:cut]) + whole + digest(b"") + b"\xa5", case
        return whole

    # NIST worked examples for the empty message, first 32 bytes of SHAKE128.
    assert check(1, b"", 0, lambda data: hashlib.sha3_256(data).digest()).hex() == (
        "a7ffc6f8bf1ed76651c14756a061d662f580ff4de43b49fa82d80a4b80f8434a")
    assert check(4, b"", 0, lambda data: hashlib.shake_128(data).digest(32)).hex() == (
        "7f9c2ba4e88f827d616045507605853ed73b8093f6efbc88eb1a6eacfa66ef26")

    message = bytes(range(256)) * 4
    algorithms = (hashlib.sha3_224, hashlib.sha3_256, hashlib.sha3_384, hashlib.sha3_512,
                  hashlib.shake_128, hashlib.shake_256)
    for op, algorithm in enumerate(algorithms):
        rate = algorithm().block_size
        digest = (lambda data: algorithm(data).digest()) if op < 4 else (lambda data: algorithm(data).digest(3 * rate + 1))
        cuts = (0, 1, 7, 8, 9, rate - 1, rate, rate + 1, 2 * rate, 2 * rate + 1)
        for length in (*cuts, len(message)):
            for cut in cuts:
                if cut <= length:
                    check(op, message[:length], cut, digest, output_cut=cut if op >= 4 else 0)
        if op >= 4:
            for size in cuts:
                check(op, message, rate - 1, lambda data: algorithm(data).digest(size), output_cut=size)

    # RFC 4231 test case 1, then both sides of the key normalization threshold.
    for op, algorithm in enumerate((hashlib.sha256, hashlib.sha384, hashlib.sha512), 6):
        rate = algorithm().block_size
        for key in (b"\x0b" * 20, b"", message[:rate - 1], message[:rate], message[:rate + 1], message[:200]):
            def digest(data):
                return hmac.digest(key, data, algorithm)

            tag = check(op, b"Hi There", 3, digest, key)
            if op == 6 and key == b"\x0b" * 20:
                assert tag.hex() == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"
            check(op, b"", 0, digest, key)
            for cut in (0, 1, 55, 56, 111, 112, rate - 1, rate, rate + 1, len(message)):
                check(op, message, cut, digest, key)
    print("Incremental SHA-3, SHAKE and HMAC passed")


def check_hkdf(lib):
    run = lib.run_hkdf512
    run.argtypes = [P, N, P, N, P, N, P, N, I]
    run.restype = I

    def call(op, size, key, salt=b"", info=b"", ok=True):
        initial = b"\xa5" * (size + 1)
        dst = c.create_string_buffer(initial, len(initial))
        assert run(dst, size, key, len(key), salt, len(salt), info, len(info), op) == ok
        assert dst.raw[-1] == 0xa5
        if not ok:
            assert dst.raw == initial
        return dst.raw[:size]

    # RFC 9180 A.4.1. The HPKE labels are inputs to HKDF-SHA512 in this suite.
    suite = b"HPKE-v1HPKE" + bytes.fromhex("001000030001")
    salt = bytes.fromhex("02f584736390fc93f5b4ad039826a3fa08e9911bd1215a3db8e8791ba533cafd")
    ikm = suite + b"secret"
    context = bytes.fromhex(
        "005b8a3617af7789ee716e7911c7e77f84cdc4cc46e60fb7e19e4059f9aeadc005"
        "85e26874d1ddde76e551a7679cd47168c466f6e1f705cc9374c192778a34fcd5"
        "ca221d77e229a9d11b654de7942d685069c633b2362ce3b3d8ea4891c9a2a87a4e"
        "b7cdb289ba5e2ecbf8cd2c8498bb4a383dc021454d70d46fcbbad1252ef4f9")
    info = b"\x00\x10" + suite + b"key" + context
    prk = call(0, 64, ikm, salt)
    assert prk.hex() == ("0c7acdab61693f936c4c1256c78e7be30eebfe466812f9cc49f0b58dc970328d"
                         "fc03ea359be0250a471b1635a193d2dfa8cb23c90aa2e25025b892a725353eeb")
    assert call(1, 16, prk, info=info).hex() == "090ca96e5f8aa02b69fac360da50ddf9"
    assert call(2, 16, ikm, salt, info).hex() == "090ca96e5f8aa02b69fac360da50ddf9"

    limit = 255 * 64
    for salt, info in ((b"", b""), (bytes(range(160)), b"context\x00")):
        ikm = bytes(range(255))
        prk = call(0, 64, ikm, salt)
        assert prk == hmac.digest(salt, ikm, "sha512")
        previous = b""
        expanded = bytearray()
        for counter in range(1, 256):
            previous = hmac.digest(prk, previous + info + bytes([counter]), "sha512")
            expanded.extend(previous)
        for length in (0, 1, 63, 64, 65, 193, limit):
            assert call(1, length, prk, info=info) == expanded[:length]
            assert call(2, length, ikm, salt, info) == expanded[:length]
        call(1, 64, prk[:-1], info=info, ok=False)
        call(1, limit + 1, prk, info=info, ok=False)
        call(2, limit + 1, ikm, salt, info, ok=False)
    print("HKDF-SHA512 passed")


def check_incremental(lib):
    heap = "std.memory.resource."
    before = lib[heap + "remaining"]()
    for check in (check_transcripts, check_hkdf):
        check(lib)
        assert lib[heap + "remaining"]() == before
        assert lib[heap + "dirty_bytes"]() == 0


if __name__ == "__main__":
    run_checks([(("incremental_hashes", "cryptography_heap"), check_incremental)])
