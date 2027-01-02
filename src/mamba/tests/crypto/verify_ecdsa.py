"""ECDSA key generation, RFC 6979 signing and two-way OpenSSL interoperability."""

import base64
import ctypes as c
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from verify import HERE, I, N, P, run_checks


# RFC 6979 A.2.5-A.2.7. nist.json also has the corresponding public keys
# and "sample" signatures. Its "private" entries belong to RFC 5903 ECDH.
SCALARS = (
    "c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721",
    "6b9d3dad2e1b8c1c05b19875b6659f4de23c3b667bf297ba9aa47740787137d8"
    "96d5724e4c70a825f872c9ea60d2edf5",
    "00fad06daa62ba3b25d2fb40133da757205de67f5bb0018fee8c86e1b68c7e75c"
    "aa896eb32f1f47c70855836a6d16fcc1466f6d8fbec67db89ec0c08b0e996b83538",
)
HASHES = ("sha256", "sha384", "sha512")
CURVES = ("06082a8648ce3d030107", "06052b81040022", "06052b81040023")


def der(tag, body):
    length = len(body)
    return bytes([tag]) + (b"\x81" if length >= 128 else b"") + bytes([length]) + body


def integer(data):
    value = data.lstrip(b"\0") or b"\0"
    return der(2, (b"\0" if value[0] >= 128 else b"") + value)


def pem(label, data):
    return f"-----BEGIN {label}-----\n".encode() + base64.encodebytes(data) + f"-----END {label}-----\n".encode()


def check_openssl(openssl, deterministic, index, scalar, point, generated, signature, sign, verify):
    oid = bytes.fromhex(CURVES[index])
    algorithm = der(48, bytes.fromhex("06072a8648ce3d0201") + oid)
    public = der(48, algorithm + der(3, b"\0" + generated))
    private = der(48, integer(b"\1") + der(4, scalar) + der(160, oid) + der(161, der(3, b"\0" + point)))
    with tempfile.TemporaryDirectory() as tmp:
        pk, sk, sig = (Path(tmp) / name for name in ("public.pem", "test.pem", "signature.der"))
        pk.write_bytes(pem("PUBLIC KEY", public))
        sk.write_bytes(pem("EC PRIVATE KEY", private))
        sig.write_bytes(signature)
        subprocess.run([openssl, "dgst", "-" + HASHES[index], "-verify", pk, "-signature", sig], input=b"sample", stdout=subprocess.PIPE, check=True)
        for hash_name in HASHES:
            message = bytes(range(256)) + b"\0Jvav"
            args = [openssl, "dgst", "-" + hash_name, "-sign", sk]
            digest = hashlib.new(hash_name, message).digest()
            result = subprocess.run(args, input=message, stdout=subprocess.PIPE, check=True)
            assert verify(point, digest, result.stdout, 1) == 1, (index, hash_name)
            if deterministic:
                result = subprocess.run([*args, "-sigopt", "nonce-type:1"], input=message, stdout=subprocess.PIPE, check=True)
                assert sign(scalar, digest, 3) == result.stdout, (index, hash_name, "RFC 6979")


def check_signatures(lib):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    released = lib[heap + "released"]()
    raw = lib.run_ecdsa_digest
    raw.argtypes = [P, N, P, N, P, N]
    raw.restype = N
    run = lib.run_ecdsa_sign
    run.argtypes = [P, N, P, N, P, N, I, I]
    run.restype = N
    check = lib.run_ecdsa_public
    check.argtypes = [P, N, P, N, P, N, I, I]
    check.restype = I
    create = lib.run_ecdsa_generate
    create.argtypes = [P, N, P, N, I]
    create.restype = N
    openssl = shutil.which("openssl")
    deterministic = False
    if openssl:
        options = subprocess.run([openssl, "list", "-signature-algorithms", "-verbose"], capture_output=True)
        deterministic = b"nonce-type:" in options.stdout

    for index, case in enumerate(json.loads((HERE / "nist.json").read_text())):
        scalar = bytes.fromhex(SCALARS[index])
        point, order, r, s = (bytes.fromhex(case[name]) for name in ("signer", "order", "r", "s"))
        expected = der(48, integer(r) + integer(s))
        digest = hashlib.new(HASHES[index], b"sample").digest()

        def sign(key, data, op, capacity=139):
            output = c.create_string_buffer(b"\xa5" * 139, 139)
            args = (output, capacity, key, len(key), data, len(data))
            n = raw(*args) if op == 0 else run(*args, index, op)
            assert n <= capacity and output.raw[n:] == b"\xa5" * (139 - n)
            return output.raw[:n]

        def verify(key, data, sig, prehash=0):
            return check(key, len(key), data, len(data), sig, len(sig), index, prehash)

        assert sign(scalar, b"", 1) == point
        assert sign(scalar, b"sample", 2) == expected
        assert sign(scalar, digest, 3) == expected
        assert sign(scalar, digest, 0, len(expected)) == expected
        assert not sign(scalar, digest, 0, len(expected) - 1)
        assert verify(point, b"sample", expected) == 1
        assert verify(point, digest, expected, 1) == 1
        assert verify(point, b"sample", expected[:-1]) == 0
        assert verify(point, b"sample", expected + b"\0") == 0
        assert verify(point, b"sample", der(48, der(2, b"\0\0" + r) + integer(s))) == 0
        for bad in (bytes(len(scalar)), scalar[:-1], order, b"\xff" * len(scalar)):
            assert not sign(bad, digest, 0)
            assert not sign(bad, digest, 3)
        # Explicit imports require the declared curve, including for another valid scalar.
        assert not sign(bytes.fromhex(SCALARS[(index + 1) % 3]), digest, 3)
        # Both endpoints of [1, n) are valid and correspond to G and -G.
        one = (1).to_bytes(len(order), "big")
        last = (int.from_bytes(order, "big") - 1).to_bytes(len(order), "big")
        base = sign(one, b"", 1)
        opposite = sign(last, b"", 1)
        assert base[:1 + len(order)] == opposite[:1 + len(order)] and base != opposite
        for key, pk in ((one, base), (last, opposite)):
            assert verify(pk, digest, sign(key, digest, 0), 1) == 1
        if index == 0:
            # P-256 packs five rows into nine six-tooth groups. Include
            # digits above bit 31 and both ends of the padded last group.
            for bit in (0, 4, 5, 29, 30, 149, 150, 159, 160, 239, 240, 254, 255):
                key = (1 << bit).to_bytes(32, "big")
                pk = sign(key, b"", 1)
                assert verify(pk, digest, sign(key, digest, 0), 1) == 1, bit
        for bad in (b"", bytes(31), bytes(49), bytes(65)):
            assert not sign(scalar, bad, 0)
            assert not sign(scalar, bad, 3)
        for bad in (point[:-1], b"\x03" + point[1:], b"\x04" + bytes(len(point) - 1), point[:-1] + bytes([point[-1] ^ 1])):
            assert verify(bad, b"sample", expected) == -1
        for h in HASHES:
            for data in (b"", b"test", bytes(range(256))):
                prehash = hashlib.new(h, data).digest()
                signature = sign(scalar, prehash, 0)
                assert verify(point, prehash, signature, 1) == 1
                assert verify(point, bytes(len(prehash)), signature, 1) == 0
        # bits2octets reduces a digest equal to the order to the same value as zero.
        if len(order) <= 64:
            assert sign(scalar, order, 0) == sign(scalar, bytes(len(order)), 0)
            suffix = b"\xff" * (64 - len(order))
            assert sign(scalar, bytes(len(order)) + suffix, 0) == sign(scalar, bytes(64), 0)

        generated = c.create_string_buffer(len(point))
        signature = c.create_string_buffer(139)
        n = create(generated, len(point), signature, 139, index)
        assert 0 < n <= 139
        assert verify(generated.raw, b"sample", signature.raw[:n]) == 1
        if openssl:
            check_openssl(openssl, deterministic, index, scalar, point, generated.raw, signature.raw[:n], sign, verify)
        assert lib[heap + "remaining"]() == live
        assert lib[heap + "released"]() > released
        assert lib[heap + "dirty_bytes"]() == 0
        released = lib[heap + "released"]()

    print("P-256, P-384, P-521 key generation, RFC 6979 vectors, digest handling and failure cases passed")
    if openssl:
        print("OpenSSL ECDSA both directions passed" + (" including deterministic DER on 9 curve/hash pairs" if deterministic else ""))
    else:
        print("OpenSSL unavailable, skipped external ECDSA checks")


if __name__ == "__main__":
    run_checks([(("ecdsa_sign", "ecdsa_digest", "cryptography_heap"), check_signatures)])
