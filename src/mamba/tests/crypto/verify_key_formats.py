"""Native key formats, published encodings and optional two-way OpenSSL interop."""

import base64
import ctypes as c
from enum import IntEnum
import json
import shutil
import subprocess

from verify import HERE, I, N, P, run_checks
from verify_slhdsa import ALGORITHMS as SLH_PROFILES


class Op(IntEnum):
    DERIVE = 0
    PRIVATE = 1
    PUBLIC = 2
    ENCRYPT = 3
    DECRYPT = 4
    READ_PRIVATE_PEM = 5
    READ_PUBLIC_PEM = 6
    WRITE_PRIVATE_PEM = 7
    BOTH = 8
    EXPANDED = 9
    SEED = 10
    WRITE_PKCS1 = 11
    READ_PKCS1 = 12
    WRITE_SEC1 = 13
    READ_SEC1 = 14
    WRITE_RSA_PUBLIC = 15
    READ_RSA_PUBLIC = 16


def key_api(lib):
    run = lib.run_key_format
    run.argtypes = [P, N, P, N, I]
    run.restype = N

    def convert(op, data, *, reject=False):
        output = c.create_string_buffer(16384)
        length = run(output, len(output), data, len(data), op)
        assert (length == 0) == reject, (op.name, len(data), reject, length)
        return output.raw[:length]

    return convert


def pem(label, der):
    encoded = base64.b64encode(der)
    lines = [encoded[i:i + 64] for i in range(0, len(encoded), 64)]
    return b"-----BEGIN " + label + b"-----\n" + b"\n".join(lines) + b"\n-----END " + label + b"-----\n"


def check_rfc(convert):
    # RFC 8410, section 10.3, with and without the attribute and optional public key.
    private = base64.b64decode("MC4CAQAwBQYDK2VwBCIEINTuctv5E1hK1bbY8fdp+K06/nwoy/HU++CXqI9EdVhC")
    one_key = base64.b64decode("MHICAQEwBQYDK2VwBCIEINTuctv5E1hK1bbY8fdp+K06/nwoy/HU++CXqI9EdVhC"
                              "oB8wHQYKKoZIhvcNAQkJFDEPDA1DdXJkbGUgQ2hhaXJzgSEAGb9ECWmEzf6FQbrB"
                              "Z9w7lshQhqowtrbLDFw4rXAxZuE=")
    public = bytes.fromhex("302a300506032b6570032100") + one_key[-32:]
    assert convert(Op.PRIVATE, private) == convert(Op.PRIVATE, one_key) == private
    assert convert(Op.DERIVE, private) == convert(Op.PUBLIC, public) == public
    assert convert(Op.WRITE_PRIVATE_PEM, private) == pem(b"PRIVATE KEY", private)
    assert convert(Op.READ_PRIVATE_PEM, pem(b"PRIVATE KEY", private).replace(b"\n", b"\r\n")) == private
    assert convert(Op.READ_PUBLIC_PEM, pem(b"PUBLIC KEY", public).replace(b"\n", b"\r")) == public

    # RFC 7748, section 6.1, Alice's X25519 key inside RFC 8410 structures.
    x_secret = bytes.fromhex("302e020100300506032b656e04220420"
                             "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")
    x_public = bytes.fromhex("302a300506032b656e032100"
                             "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a")
    assert convert(Op.PRIVATE, x_secret) == x_secret
    assert convert(Op.DERIVE, x_secret) == convert(Op.PUBLIC, x_public) == x_public

    # RFCs 9881 and 9935, C.1.1.1. Seed-only, expanded and combined choices.
    for seed in (
        base64.b64decode("MDQCAQAwCwYJYIZIAWUDBAMRBCKAIAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f"),
        base64.b64decode("MFQCAQAwCwYJYIZIAWUDBAQBBEKAQAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZ"
                         "GhscHR4fICEiIyQlJicoKSorLC0uLzAxMjM0NTY3ODk6Ozw9Pj8="),
    ):
        expanded = convert(Op.EXPANDED, seed)
        both = convert(Op.BOTH, seed)
        assert convert(Op.PRIVATE, seed) == convert(Op.SEED, both) == seed
        assert convert(Op.PRIVATE, expanded) == convert(Op.EXPANDED, both) == expanded
        assert convert(Op.DERIVE, seed) == convert(Op.DERIVE, expanded) == convert(Op.DERIVE, both)
        convert(Op.SEED, expanded, reject=True)
        convert(Op.PRIVATE, both[:-1] + bytes([both[-1] ^ 1]), reject=True)
        convert(Op.PRIVATE, seed[:20] + b"\x04" + seed[21:], reject=True)

    for bad in (private[:-1], private + b"\x00", b"\x30\x81" + private[1:], b"\x30\x80" + private[2:] + b"\0\0",
                private[:4] + b"\x01" + private[5:], one_key[:4] + b"\x00" + one_key[5:],
                one_key[:-1] + bytes([one_key[-1] ^ 1]), private[:14] + b"\x03" + private[15:],
                b"\x30\x30" + private[2:6] + b"\x07" + private[7:12] + b"\x05\x00" + private[12:],
                b"\x30\x84\xff\xff\xff\xff", bytes(65537)):
        convert(Op.PRIVATE, bad, reject=True)
    for bad in (public + b"\x00", public[:-1], public[:11] + b"\x01" + public[12:],
                public[:12] + bytes(32), x_public[:12] + bytes(32)):
        convert(Op.PUBLIC, bad, reject=True)
    block = pem(b"PUBLIC KEY", public)
    for bad in (block + block, block + b"trailer", block.replace(b"END PUBLIC", b"END PRIVATE"),
                block.replace(b"=\n", b"\n"), block.replace(b"E=\n", b"F=\n"), block.replace(b"MCow", b"MC=w")):
        convert(Op.READ_PUBLIC_PEM, bad, reject=True)
    encrypted = convert(Op.ENCRYPT, private)
    assert encrypted != convert(Op.ENCRYPT, private)
    assert convert(Op.DECRYPT, encrypted) == private
    # The writer always emits this Ed25519 wrapper with 16-byte salt and IV.
    # Supply PBKDF2's optional keyLength and adjust all enclosing DER lengths.
    rounds = bytes.fromhex("02020800")
    assert encrypted[51:55] == rounds
    def replace_rounds(field):
        result = bytearray(encrypted[:51] + field + encrypted[55:])
        for offset in (2, 4, 17, 19, 32):
            result[offset] += len(field) - len(rounds)
        return bytes(result)

    assert convert(Op.DECRYPT, replace_rounds(rounds + b"\x02\x01\x20")) == private
    for bad in (encrypted[:-1], encrypted + b"\0", encrypted.replace(rounds, b"\x02\x02\x00\x00"),
                encrypted.replace(rounds, b"\x02\x02\xff\xff"),
                replace_rounds(b"\x02\x04\x00\x98\x96\x81"),
                replace_rounds(rounds + b"\x02\x01\x10"),
                encrypted.replace(bytes.fromhex("650304012a"), bytes.fromhex("650304012b"))):
        convert(Op.DECRYPT, bad, reject=True)
    print("RFC 8410, 7748, 9881, 9935, DER/PEM, PBES2 and rejection cases passed")


def check_slh_formats(convert):
    # RFC 9909, sections 4 and 5, with NIST ACVP key material. The final
    # OID octet selects the profile even for keys of the same size.
    cases = json.loads((HERE / "slhdsa.json").read_text())["keyGen"]
    assert {case["parameterSet"] for case in cases} == set(SLH_PROFILES)

    def der(tag, content):
        n = len(content)
        length = bytes([n]) if n < 128 else bytes([0x81, n])
        return bytes([tag]) + length + content

    for case in cases:
        profile = SLH_PROFILES.index(case["parameterSet"])
        oid = der(6, bytes.fromhex("6086480165030403") + bytes([20 + profile]))
        algorithm = der(48, oid)
        raw = bytes.fromhex(case["sk"])
        public = raw[len(raw) // 2:]
        spki = der(48, algorithm + der(3, b"\0" + public))
        body = algorithm + der(4, raw)
        key = der(48, b"\x02\x01\x00" + body)
        assert convert(Op.DERIVE, key) == spki
        assert convert(Op.PUBLIC, spki) == spki
        assert convert(Op.PRIVATE, key) == key
        # Neither an explicit NULL nor a second OCTET STRING is allowed.
        convert(Op.PUBLIC, der(48, der(48, oid + b"\x05\0") + der(3, b"\0" + public)), reject=True)
        convert(Op.PRIVATE, key[:-1] + bytes([key[-1] ^ 1]), reject=True)
        if profile == 1:
            convert(Op.PRIVATE, der(48, b"\x02\x01\x00" + algorithm + der(4, der(4, raw))), reject=True)
            both = der(48, b"\x02\x01\x01" + body + der(0x81, b"\0" + public))
            assert convert(Op.PRIVATE, both) == key
            convert(Op.PRIVATE, both[:-1] + bytes([both[-1] ^ 1]), reject=True)
    print("RFC 9909 private and public encodings passed for all twelve SLH-DSA profiles")


def check_openssl(convert):
    executable = shutil.which("openssl")
    if not executable:
        print("OpenSSL unavailable, skipped external key format checks")
        return

    def openssl(*args, data=b""):
        result = subprocess.run([executable, *args], input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert result.returncode == 0, (args, result.stderr.decode(errors="replace"))
        return result.stdout

    version = openssl("version").decode().strip()
    if not version.startswith("OpenSSL "):
        print(f"{version}, skipped OpenSSL-specific key format checks")
        return
    algorithms = openssl("list", "-public-key-algorithms").upper()
    suites = [("ED25519", []), ("X25519", []), ("RSA", ["-pkeyopt", "rsa_keygen_bits:2048"])]
    suites.extend(("EC", ["-pkeyopt", f"ec_paramgen_curve:{curve}"]) for curve in ("prime256v1", "secp384r1", "secp521r1"))
    for algo in ("ML-KEM-512", "ML-KEM-768", "ML-KEM-1024", "ML-DSA-44", "ML-DSA-65", "ML-DSA-87", *SLH_PROFILES):
        if algo.upper().encode() in algorithms:
            suites.append((algo, []))
        else:
            print(f"{algo} unavailable in {version}, skipped external check")

    password = "pass:jvav test password"
    for name, options in suites:
        # Ephemeral test fixtures travel only through pipes.
        key = openssl("genpkey", "-algorithm", name, *options)
        private = openssl("pkcs8", "-topk8", "-nocrypt", "-outform", "DER", data=key)
        public = openssl("pkey", "-pubout", "-outform", "DER", data=key)
        assert convert(Op.PUBLIC, public) == convert(Op.DERIVE, private) == public, name
        encoded = convert(Op.PRIVATE, private)
        assert openssl("pkey", "-inform", "DER", "-pubout", "-outform", "DER", data=encoded) == public
        assert openssl("pkey", "-pubout", "-outform", "DER", data=convert(Op.WRITE_PRIVATE_PEM, encoded)) == public
        encrypted = convert(Op.ENCRYPT, encoded)
        assert openssl("pkey", "-inform", "DER", "-passin", password, "-pubout", "-outform", "DER", data=encrypted) == public
        encrypted = openssl("pkcs8", "-topk8", "-outform", "DER", "-iter", "512", "-passout", password, "-v2", "aes-256-cbc", data=key)
        assert convert(Op.DERIVE, convert(Op.DECRYPT, encrypted)) == public

        if name == "RSA":
            raw = openssl("rsa", "-traditional", "-outform", "DER", data=key)
            assert convert(Op.WRITE_PKCS1, private) == raw and convert(Op.READ_PKCS1, raw) == private
            raw_public = openssl("rsa", "-RSAPublicKey_out", "-outform", "DER", data=key)
            assert convert(Op.WRITE_RSA_PUBLIC, public) == raw_public and convert(Op.READ_RSA_PUBLIC, raw_public) == public
            convert(Op.READ_PKCS1, raw[:-1] + bytes([raw[-1] ^ 1]), reject=True)
        elif name == "EC":
            raw = openssl("ec", "-outform", "DER", data=key)
            assert convert(Op.WRITE_SEC1, private) == raw and convert(Op.READ_SEC1, raw) == private
            convert(Op.READ_SEC1, raw[:-1] + bytes([raw[-1] ^ 1]), reject=True)
            convert(Op.PUBLIC, public[:-1] + bytes([public[-1] ^ 1]), reject=True)
        elif name.startswith("ML-"):
            for choice in (Op.SEED, Op.EXPANDED, Op.BOTH):
                other = convert(choice, private)
                assert openssl("pkey", "-inform", "DER", "-pubout", "-outform", "DER", data=other) == public
        elif name == "ED25519":
            for size in (128, 192, 256):
                for prf in ("hmacWithSHA1", "hmacWithSHA256", "hmacWithSHA384", "hmacWithSHA512"):
                    encrypted = openssl("pkcs8", "-topk8", "-outform", "DER", "-iter", "257", "-passout", password,
                                        "-v2", f"aes-{size}-cbc", "-v2prf", prf, data=key)
                    assert convert(Op.DECRYPT, encrypted) == private, (size, prf)
        print(name, *options, "key encoding with", version, "passed")


def check_formats(lib):
    memory = "std.memory.resource."
    live = lib[memory + "remaining"]()
    status = lib.run_key_format_api()
    assert status == 0, status
    convert = key_api(lib)
    check_rfc(convert)
    check_slh_formats(convert)
    check_openssl(convert)
    assert lib[memory + "remaining"]() == live
    assert lib[memory + "released"]() > 0
    assert lib[memory + "dirty_bytes"]() == 0
    print("Key format fixtures released all allocations and wiped secret payloads")


if __name__ == "__main__":
    run_checks([(("key_formats", "cryptography_heap"), check_formats)])
