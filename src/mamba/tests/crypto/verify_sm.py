"""Native SM2, SM3 and SM4 vectors, failure handling and optional OpenSSL interop."""

import ctypes as c
from enum import IntEnum
import hashlib
import hmac
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from verify import I, N, P, run_checks


# GM/T 0003.5-2012 Annex A and Annex C on curveSM2.
D = bytes.fromhex("3945208f7b2144b13f36e38ac6d39f95889393692860b51a42fb81ef4df7c5b8")
K = bytes.fromhex("59276e27d506861a16680f3ad9c02dccef3cc1fa3cdbe4ce6d54b80deac1bc21")
PK = bytes.fromhex("04"
                   "09f9df311e5421a150dd7d161e4bc5c672179fad1833fc076bb08ff356f35020"
                   "ccea490ce26775a52dc6ea718cc1aa600aed05fbf35e084a6632f6072da9ad13")
IDENTITY = b"1234567812345678"
MESSAGE = b"message digest"
SIGNATURE = bytes.fromhex("f5a03b0648d2c4630eeac513e1bb81a15944da3827d5b74143ac7eaceee720b3"
                          "b1b6aa29df212fd8763182bc0d421ca1bb9038fd1f7f42d4840b69c485bbc1aa")
PLAIN = b"encryption standard"
CIPHER = bytes.fromhex("04"
                       "04ebfc718e8d1798620432268e77feb6415e2ede0e073c0f4f640ecd2e149a73"
                       "e858f9d81e5430a57b36daab8f950a3c64e6ee6a63094d99283aff767e124df0"
                       "59983c18f809e262923c53aec295d30383b54e39d609d160afcb1908d0bd8766"
                       "21886ca989ca9c7d58087307ca93092d651efa")

# GB/T 32907-2016 and RFC 8998 Appendix A.
KEY = bytes.fromhex("0123456789abcdeffedcba9876543210")
NONCE = bytes.fromhex("00001234567800000000abcd")
AAD = bytes.fromhex("feedfacedeadbeeffeedfacedeadbeefabaddad2")
TEXT = b"".join(bytes([v]) * 8 for v in (0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0xee, 0xaa))
GCM = bytes.fromhex("17f399f08c67d5ee19d0dc9969c4bb7d5fd46fd3756489069157b282bb200735"
                    "d82710ca5c22f0ccfa7cbf93d496ac15a56834cbcf98c397b4024a2691233b8d"
                    "83de3541e4c2b58177e065a9bf7b62ec")
CCM = bytes.fromhex("48af93501fa62adbcd414cce6034d895dda1bf8f132f042098661572e7483094"
                    "fd12e518ce062c98acee28d95df4416bed31a2f04476c18bb40c84a74b97dc5b"
                    "16842d4fa186f56ab33256971fa110f4")


def changed(data, pos=0):
    return data[:pos] + bytes([data[pos] ^ 1]) + data[pos + 1:]


def supply(lib, data):
    lib.supply_sm.argtypes = [P, N]
    lib.supply_sm.restype = None
    assert len(data) <= 66
    lib.supply_sm(data, len(data))


def checked_output(run, size, *inputs, reject=False):
    original = b"\xa5" * (size + 8)
    out = c.create_string_buffer(original, len(original))
    status = run(out, size, *inputs)
    assert status == int(not reject), (run.__name__, inputs[-1], size, reject)
    end = 0 if reject else size
    assert out.raw[end:] == original[end:], (run.__name__, inputs[-1], size)
    return out.raw[:end]


def check_sm3(lib):
    run = lib.run_sm3
    run.argtypes = [P, P, N, P, N, I]
    run.restype = None

    def digest(data, op=0, key=b""):
        out = c.create_string_buffer(32)
        run(out, key, len(key), data, len(data), op)
        return out.raw

    # GB/T 32905-2016 examples and an HMAC fixture cross-checked with OpenSSL.
    assert digest(b"abc").hex() == "66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0"
    assert digest(b"abcd" * 16).hex() == "debe9ff92275b8a138604889c18e5a4d6fdb70e5387e5765293dcba39c0c5732"
    assert digest(b"abc", 1, b"key").hex() == "28e63256e7c5a087b1f073265dc53092163f7b82729735d06f28f10af9d52393"
    for size in (0, 1, 55, 56, 63, 64, 65, 119, 120, 127, 128, 129, 257, 1024):
        data = (bytes(range(256)) * 4)[:size]
        assert digest(data) == digest(data, 2)
        if "sm3" in hashlib.algorithms_available:
            assert digest(data) == hashlib.new("sm3", data).digest()
        for key in (b"", b"k", bytes(range(64)), bytes(range(120))):
            assert digest(data, 1, key) == digest(data, 3, key)
            if "sm3" in hashlib.algorithms_available:
                assert digest(data, 1, key) == hmac.digest(key, data, "sm3")
    print("SM3 and HMAC-SM3 vectors and incremental updates passed")


def sm4_function(lib):
    run = lib.run_sm4
    run.argtypes = [P, N, P, N, P, N, P, N, P, N, I]
    run.restype = I

    def process(op, data, size, key=KEY, nonce=NONCE, aad=AAD, reject=False):
        return checked_output(run, size, key, len(key), nonce, len(nonce), aad, len(aad), data, len(data), op, reject=reject)

    return process


def check_sm4(lib):
    process = sm4_function(lib)
    encrypted = bytes.fromhex("681edf34d206965e86b3e94f536e4246")
    for op in (4, 6):
        assert process(op, KEY, 16) == encrypted
        assert process(op + 1, encrypted, 16) == KEY
        process(op, KEY, 15, reject=True)
        process(op, KEY, 16, key=KEY[:-1], reject=True)
    for op, vector in ((0, GCM), (2, CCM)):
        assert process(op, TEXT, len(vector)) == vector
        assert process(op + 1, vector, len(TEXT)) == TEXT
        for bad in (changed(vector), changed(vector, len(vector) - 1), vector[:-1], b""):
            process(op + 1, bad, len(TEXT), reject=True)
        process(op + 1, vector, len(TEXT), aad=changed(AAD), reject=True)
        process(op + 1, vector, len(TEXT), nonce=changed(NONCE), reject=True)
        process(op, TEXT, len(vector), key=KEY * 2, reject=True)
        process(op, TEXT, len(vector), nonce=NONCE[:11], reject=True)
        process(op, TEXT, len(vector) - 1, reject=True)
        for size in (0, 1, 15, 16, 17, 31, 32, 47, 63, 64, 65, 251):
            data = bytes(range(size))
            aad = data[:size // 2]
            sealed = process(op, data, size + 16, aad=aad)
            assert process(op + 1, sealed, size, aad=aad) == data
            process(op + 1, changed(sealed, size + 15), size, aad=aad, reject=True)
    print("SM4 block, RFC 8998 GCM and CCM, short buffers and tag rejection passed")


def check_sm2(lib):
    run = lib.run_sm2
    run.argtypes = [P, N, P, N, P, N, P, N, I]
    run.restype = I
    verify = lib.run_sm2_verify
    verify.argtypes = [P, N, P, N, P, N, P, N]
    verify.restype = I

    def process(op, key, data, size, identity=IDENTITY, reject=False):
        return checked_output(run, size, key, len(key), data, len(data), identity, len(identity), op, reject=reject)

    def valid(signature=SIGNATURE, pk=PK, message=MESSAGE, identity=IDENTITY):
        return verify(signature, len(signature), pk, len(pk), message, len(message), identity, len(identity))

    assert process(0, D, b"", 65) == PK
    supply(lib, K)
    assert process(1, D, MESSAGE, 64) == SIGNATURE
    assert valid()
    supply(lib, K)
    assert process(2, PK, PLAIN, len(CIPHER)) == CIPHER
    assert process(3, D, CIPHER, len(PLAIN)) == PLAIN

    order = int("fffffffeffffffffffffffffffffffff7203df6b21c6052b53bbf40939d54123", 16)
    for invalid in (b"", bytes(32), D[:-1], (order - 1).to_bytes(32, "big"), order.to_bytes(32, "big")):
        process(0, invalid, b"", 65, reject=True)
        process(1, invalid, MESSAGE, 64, reject=True)
    for invalid in (changed(PK), PK[:-1], b"\x04" + bytes(64)):
        assert not valid(pk=invalid)
        process(2, invalid, PLAIN, len(CIPHER), reject=True)
    for invalid in (changed(SIGNATURE), SIGNATURE[:-1], bytes(64), SIGNATURE[:32] + order.to_bytes(32, "big")):
        assert not valid(signature=invalid)
    assert not valid(message=changed(MESSAGE))
    assert not valid(identity=changed(IDENTITY))
    assert not valid(identity=bytes(8192))
    for invalid in (changed(CIPHER), changed(CIPHER, 65), changed(CIPHER, 97), CIPHER[:-1]):
        process(3, D, invalid, len(PLAIN), reject=True)
    process(0, D, b"", 64, reject=True)
    process(1, D, MESSAGE, 63, reject=True)
    process(1, D, MESSAGE, 64, identity=bytes(8192), reject=True)
    process(2, PK, b"", 97, reject=True)
    supply(lib, b"")
    process(1, D, MESSAGE, 64, reject=True)
    process(2, PK, PLAIN, len(CIPHER), reject=True)
    supply(lib, bytes(32) + K)
    assert process(1, D, MESSAGE, 64) == SIGNATURE
    for identity in (b"", b"\0ID\xff", b"x" * 8191):
        supply(lib, hashlib.sha256(b"identity test" + identity).digest())
        signature = process(1, D, b"", 64, identity)
        assert valid(signature, PK, b"", identity)
    for size in (1, 31, 32, 33, 129):
        data = bytes(range(size))
        supply(lib, hashlib.sha256(b"payload test" + data).digest())
        sealed = process(2, PK, data, 97 + size)
        assert process(3, D, sealed, size) == data
    print("SM2 public key, signature, encryption, identity bounds and rejection passed")


class Op(IntEnum):
    SIGN = 0
    VERIFY = 1
    ENCRYPT = 2
    DECRYPT = 3
    FROM_SPKI = 4
    FROM_PKCS8 = 5
    FROM_SEC1 = 6
    DERIVE = 7
    SPKI = 8
    PKCS8 = 9
    SEC1 = 10


def sm2_api(lib):
    run = lib.run_sm2_api
    run.argtypes = [P, N, P, N, P, N, P, N, I]
    run.restype = N

    def convert(op, key, data=b"", signature=b"", reject=False):
        out = c.create_string_buffer(4096)
        length = run(out, len(out), key, len(key), data, len(data), signature, len(signature), op)
        assert (length == 0) == reject, (op.name, len(key), len(data), len(signature), reject, length)
        return out.raw[:length]

    return convert


def check_sm2_api(lib):
    convert = sm2_api(lib)
    sig = bytes.fromhex("3046022100") + SIGNATURE[:32] + bytes.fromhex("022100") + SIGNATURE[32:]
    cipher = (bytes.fromhex("307c0220") + CIPHER[1:33] + bytes.fromhex("022100") + CIPHER[33:65]
              + bytes.fromhex("0420") + CIPHER[65:97] + bytes.fromhex("0413") + CIPHER[97:])
    supply(lib, K)
    assert convert(Op.SIGN, D, MESSAGE) == sig
    convert(Op.VERIFY, PK, MESSAGE, sig)
    for invalid in (sig[:-1], sig + b"x", sig[:1] + b"\x45\x02\x20" + sig[5:], bytes.fromhex("3006020100020100")):
        convert(Op.VERIFY, PK, MESSAGE, invalid, reject=True)
    supply(lib, K)
    assert convert(Op.ENCRYPT, PK, PLAIN) == cipher
    assert convert(Op.DECRYPT, D, cipher) == PLAIN
    for invalid in (cipher[:-1], cipher + b"\0", changed(cipher, 38), changed(cipher, 75), CIPHER):
        convert(Op.DECRYPT, D, invalid, reject=True)
    for write, read in ((Op.SPKI, Op.FROM_SPKI), (Op.SEC1, Op.FROM_SEC1), (Op.PKCS8, Op.FROM_PKCS8)):
        encoded = convert(write, D)
        expected = PK if write == Op.SPKI else convert(Op.PKCS8, D) if write == Op.SEC1 else D
        assert convert(read, encoded) == expected
        convert(read, changed(encoded, len(encoded) - 1), reject=True)
        convert(read, encoded + b"\x00", reject=True)
        p256 = encoded.replace(bytes.fromhex("06082a811ccf5501822d"), bytes.fromhex("06082a8648ce3d030107"))
        assert p256 != encoded
        convert(read, p256, reject=True)
    print("SM2 strict DER, typed SPKI, SEC 1 and PKCS #8 passed")


def check_sm4_api(lib):
    run = lib.run_sm4_api
    run.argtypes = [P, N, P, N, P, N, P, N, P, N, I]
    run.restype = N

    def packet(op, data=TEXT, nonce=NONCE, key=KEY, reject=False):
        out = c.create_string_buffer(1024)
        length = run(out, len(out), key, len(key), nonce, len(nonce), AAD, len(AAD), data, len(data), op)
        assert (length == 0) == reject, (op, len(data), reject, length)
        return out.raw[:length]

    assert packet(0) == NONCE + GCM
    assert packet(2) == NONCE + CCM
    supply(lib, NONCE)
    assert packet(1) == NONCE + GCM
    salt = bytes(range(24))
    marker = b"JvavAE\x01\x03"
    prk = hmac.digest(salt, KEY, "sha256")
    derived = hmac.digest(prk, marker + b"\x01", "sha256")
    expected = sm4_function(lib)(2, TEXT, len(CCM), key=derived[:16], nonce=derived[16:28])
    supply(lib, salt)
    salted = packet(3)
    assert salted == marker + salt + expected
    assert packet(4, NONCE + GCM) == packet(5, NONCE + CCM) == packet(5, salted) == TEXT
    assert packet(5, packet(2, nonce=marker + NONCE[:4])) == TEXT
    packet(5, changed(salted, 8), reject=True)
    packet(4, NONCE + CCM, reject=True)
    packet(0, nonce=NONCE[:-1], reject=True)
    packet(0, key=KEY * 2, reject=True)
    packet(1, reject=True)
    packet(3, reject=True)
    print("SM4 explicit and automatic packet layouts, salt derivation and failures passed")


def check_ccm_aad(lib, openssl):
    # SP 800-38C Appendix A. Cross the 2-byte / 6-byte AAD length boundary.
    # The enc command exposes CBC and CTR even on versions without EVP SM4-CCM.
    process = sm4_function(lib)
    counter = b"\x02" + NONCE + bytes(3)
    # Exercise partial blocks and counter 255 -> 256 in both directions.
    cases = [(TEXT, 0xfeff), (TEXT, 0xff00)]
    cases += [((bytes(range(256)) * 17)[:length], len(AAD)) for length in (1, 15, 17, 63, 65, 4081, 4096, 4097)]
    for message, size in cases:
        block = b"\x7a" + NONCE + len(message).to_bytes(3, "big")
        aad = (bytes(range(256)) * ((size + 255) // 256))[:size]
        prefix = size.to_bytes(2, "big") if size < 0xff00 else b"\xff\xfe" + size.to_bytes(4, "big")
        framed = prefix + aad
        mac_input = block + framed + bytes(-len(framed) % 16) + message + bytes(-len(message) % 16)
        mac = openssl("enc", "-sm4-cbc", "-nopad", "-K", KEY.hex(), "-iv", bytes(16).hex(), data=mac_input)[-16:]
        encrypted = openssl("enc", "-sm4-ctr", "-K", KEY.hex(), "-iv", counter.hex(), data=mac + message)
        expected = encrypted[16:] + encrypted[:16]
        assert process(2, message, len(expected), aad=aad) == expected
        assert process(3, expected, len(message), aad=aad) == message
        process(3, changed(expected, len(message)), len(message), aad=aad, reject=True)
    print("SM4-CCM AAD, payload and counter boundaries against OpenSSL CBC and CTR passed")


def check_openssl(lib):
    executable = shutil.which("openssl")
    if not executable:
        print("OpenSSL unavailable, skipped SM2 external interop")
        return

    def openssl(*args, data=b""):
        result = subprocess.run([executable, *args], input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert result.returncode == 0, (args, result.stderr.decode(errors="replace"))
        return result.stdout

    version = openssl("version").decode().strip()
    if not version.startswith("OpenSSL "):
        print(f"{version}, skipped OpenSSL-specific checks")
        return
    ciphers = openssl("list", "-cipher-algorithms").upper()
    if b"SM4-CBC" in ciphers and b"SM4-CTR" in ciphers:
        check_ccm_aad(lib, openssl)
    if b"SM2" not in openssl("list", "-public-key-algorithms").upper():
        print(f"SM2 unavailable in {version}, skipped external interop")
        return
    convert = sm2_api(lib)
    with tempfile.TemporaryDirectory() as tmp:
        public_file = Path(tmp) / "public.pem"
        private_file = Path(tmp) / "private.pem"
        signature_file = Path(tmp) / "signature.bin"
        fixture = openssl("genpkey", "-algorithm", "SM2")
        private = openssl("pkcs8", "-topk8", "-nocrypt", "-outform", "DER", data=fixture)
        public = openssl("pkey", "-pubout", "-outform", "DER", data=fixture)
        sec1 = openssl("ec", "-outform", "DER", data=fixture)
        sk = convert(Op.FROM_PKCS8, private)
        pk = convert(Op.FROM_SPKI, public)
        assert convert(Op.SPKI, sk) == convert(Op.DERIVE, private) == public
        assert convert(Op.PKCS8, sk) == convert(Op.FROM_SEC1, sec1) == private
        assert convert(Op.SEC1, sk) == sec1
        public_file.write_bytes(openssl("pkey", "-pubin", "-inform", "DER", data=convert(Op.SPKI, sk)))
        private_file.write_bytes(openssl("pkey", "-inform", "DER", data=convert(Op.PKCS8, sk)))
        message = bytes(range(256))
        identity = "distid:" + IDENTITY.decode()
        sig = openssl("dgst", "-sm3", "-sign", private_file, "-sigopt", identity, data=message)
        convert(Op.VERIFY, pk, message, sig)
        supply(lib, hashlib.sha256(b"test signing").digest())
        signature_file.write_bytes(convert(Op.SIGN, sk, message))
        openssl("dgst", "-sm3", "-verify", public_file, "-signature", signature_file, "-sigopt", identity, data=message)
        sealed = openssl("pkeyutl", "-encrypt", "-pubin", "-inkey", public_file, data=message)
        assert convert(Op.DECRYPT, sk, sealed) == message
        supply(lib, hashlib.sha256(b"test encryption").digest())
        sealed = convert(Op.ENCRYPT, pk, message)
        assert openssl("pkeyutl", "-decrypt", "-inkey", private_file, data=sealed) == message
    print("SM2 signatures, ciphertexts and key formats in both directions with", version, "passed")


def check(lib):
    check_sm3(lib)
    check_sm4(lib)
    check_sm2(lib)
    if hasattr(lib, "run_sm_lifecycle"):
        memory = "std.memory.resource."
        live = lib[memory + "remaining"]()
        status = lib.run_sm_lifecycle()
        assert status == 0, status
        check_sm4_api(lib)
        check_sm2_api(lib)
        check_openssl(lib)
        assert lib[memory + "remaining"]() == live
        assert lib[memory + "released"]() > 0
        assert lib[memory + "dirty_bytes"]() == 0
        print("SM key clearing, entropy failures and secret storage cleanup passed")


if __name__ == "__main__":
    fixtures = ("sm_primitives", "sm_random", "cryptography_random")
    if "--primitives-only" in sys.argv:
        sys.argv.remove("--primitives-only")
    else:
        fixtures += ("sm_api", "cryptography_heap")
    run_checks([(fixtures, check)])
