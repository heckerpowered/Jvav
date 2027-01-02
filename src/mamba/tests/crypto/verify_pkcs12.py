"""Native PKCS #12 store vectors, failure paths and two-way OpenSSL interop."""

import ctypes as c
from enum import IntEnum
import hashlib
import hmac
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from verify import I, N, P, run_checks


class Op(IntEnum):
    CREATE_PAIR = 0
    CREATE_KEY = 1
    REPACK = 2
    PUBLIC = 3
    CERTIFICATE = 4
    FIRST_NAME = 5
    RSA = 6
    AUTHORITY = 7
    HYBRID = 8
    CONTENTS = 9
    CREATE_HYBRID = 10


def exchange_api(lib):
    run = lib.run_pfx_exchange
    run.argtypes = [I, P, N, P, N, P, N, P, N]
    run.restype = I

    def exchange(op, data, password, extra=b"", *, error=None):
        output = c.create_string_buffer(65536)
        length = run(op, data, len(data), extra, len(extra), password, len(password), output, len(output))
        if error is not None:
            assert length == error, (op, length, error)
            return
        assert length > 0, (op, length)
        return output.raw[:length]

    return exchange


def tlv(tag, content):
    n = len(content)
    if n < 128:
        return bytes([tag, n]) + content
    size = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([tag, 0x80 + len(size)]) + size + content


def sequence(*fields):
    return tlv(0x30, b"".join(fields))


def pfx_vector(password, digest, iterations, *, safe=b"\x30\x00", with_mac=True):
    # RFC 7292 Appendix B. For MacData, a single digest gives the whole HMAC key.
    data = bytes.fromhex("06092a864886f70d010701")
    content = sequence(data, tlv(0xa0, tlv(4, safe)))
    version = bytes.fromhex("020103")
    if not with_mac:
        return sequence(version, content)
    salt = bytes(range(16))
    size = hashlib.new(digest).block_size
    wide = password.decode().encode("utf-16be") + b"\0\0"
    repeated = (wide * size)[:((len(wide) + size - 1) // size) * size]
    key = bytes([3]) * size + salt * (size // len(salt)) + repeated
    for _ in range(iterations):
        key = hashlib.new(digest, key).digest()
    tag = hmac.digest(key, safe, digest)
    arc = {"sha256": 1, "sha384": 2, "sha512": 3}[digest]
    algorithm = sequence(bytes.fromhex("06096086480165030402") + bytes([arc]), b"\x05\0")
    counter = b"" if iterations == 1 else tlv(2, bytes([iterations]))
    mac = sequence(sequence(algorithm, tlv(4, tag)), tlv(4, salt), counter)
    return sequence(version, content, mac)


def check_vectors(exchange):
    for digest in ("sha256", "sha384", "sha512"):
        for text in ("", "Beavis", "测试🔐", "长密码" * 40):
            for count in (1, 2, 17):
                password = text.encode()
                pfx = pfx_vector(password, digest, count)
                assert exchange(Op.CONTENTS, pfx, password) == b"empty"
    password = b"test"
    data = pfx_vector(password, "sha256", 7)
    exchange(Op.CONTENTS, data, b"wrong", error=-1)
    exchange(Op.CONTENTS, data, b"\xc0\x80", error=-4)
    exchange(Op.CONTENTS, pfx_vector(password, "sha256", 7, with_mac=False), password, error=-1)
    exchange(Op.CONTENTS, pfx_vector(password, "sha256", 0), password, error=-3)
    for bad in (b"", data[:-1], data + b"\0", data.replace(b"\x02\x01\x03", b"\x02\x01\x04", 1)):
        exchange(Op.CONTENTS, bad, password, error=-2)
    # Same invalid inner framing with and without a valid MAC checks that
    # verification precedes any parsing or decryption of the safe contents.
    malformed = pfx_vector(password, "sha256", 7, safe=b"\x30\x80")
    exchange(Op.CONTENTS, malformed, password, error=-2)
    exchange(Op.CONTENTS, malformed, b"wrong", error=-1)
    print("PKCS #12 SHA-256/384/512 MacData vectors, UTF-8 passwords and failures passed")


def check_bag_order(exchange, encrypted_key, cert, unrelated_cert):
    # Construct authenticated SafeContents with a shared friendlyName. Both
    # input orders must work and a third bag must never replace a paired one.
    name = sequence(bytes.fromhex("06092a864886f70d010914"), tlv(0x31, tlv(30, "server".encode("utf-16be"))))
    attrs = tlv(0x31, name)
    key = sequence(bytes.fromhex("060b2a864886f70d010c0a0102"), tlv(0xa0, encrypted_key), attrs)

    def certificate_bag(der):
        body = sequence(bytes.fromhex("060a2a864886f70d01091601"), tlv(0xa0, tlv(4, der)))
        return sequence(bytes.fromhex("060b2a864886f70d010c0a0103"), tlv(0xa0, body), attrs)

    def archive(*bags):
        content = sequence(bytes.fromhex("06092a864886f70d010701"), tlv(0xa0, tlv(4, sequence(*bags))))
        return pfx_vector(b"fixture", "sha256", 7, safe=sequence(content))

    leaf = certificate_bag(cert)
    for order in ((key, leaf), (leaf, key)):
        assert exchange(Op.CERTIFICATE, archive(*order), b"fixture") == cert
    for order in ((key, key), (key, leaf, leaf), (leaf, key, key), (key, certificate_bag(unrelated_cert))):
        exchange(Op.CONTENTS, archive(*order), b"fixture", error=-2)
    print("PKCS #12 bag ordering, duplicate aliases and key/certificate matching passed")


def check_openssl(exchange):
    exe = shutil.which("openssl")
    if not exe:
        print("OpenSSL unavailable, skipped PKCS #12 interop checks")
        return

    def openssl(*args, data=b"", info=False):
        result = subprocess.run([exe, *args], input=data, capture_output=True)
        assert result.returncode == 0, (args, result.stderr.decode(errors="replace"))
        return result.stderr if info else result.stdout

    version = openssl("version").decode().strip()
    if not version.startswith("OpenSSL ") or int(version.split()[1].split(".")[0]) < 3:
        print(f"{version}, skipped modern OpenSSL PKCS #12 checks")
        return

    # These generated fixture keys and passwords are never persisted.
    def generate(algorithm, *params):
        return openssl("genpkey", "-algorithm", algorithm, *params)

    def certificate(key, name):
        return openssl("req", "-new", "-x509", "-key", "/dev/stdin", "-days", "2",
                       "-set_serial", "42", "-subj", f"/CN={name}", data=key)

    def package(pem, password, *options):
        return openssl("pkcs12", "-export", "-passout", "pass:" + password.decode(), *options, data=pem)

    def unpack(pfx, password, public, der, count):
        args = ("pkcs12", "-passin", "pass:" + password.decode())
        info = openssl(*args, "-noout", "-info", data=pfx, info=True)
        assert b"MAC: sha256, Iteration " + str(count).encode() in info, info
        assert b"PBES2" in info and b"AES-256-CBC" in info, info
        private = openssl(*args, "-nocerts", "-noenc", data=pfx)
        assert b"friendlyName: server" in private
        assert openssl("pkey", "-pubout", "-outform", "DER", data=private) == public
        if der:
            cert = openssl(*args, "-clcerts", "-nokeys", data=pfx)
            assert openssl("x509", "-outform", "DER", data=cert) == der

    advertised = openssl("list", "-public-key-algorithms").upper()
    suites = [("ED25519", [], True), ("RSA", ["-pkeyopt", "rsa_keygen_bits:2048"], True),
              ("EC", ["-pkeyopt", "ec_paramgen_curve:prime256v1"], True), ("X25519", [], False)]
    for algorithm, with_cert in (("ML-DSA-44", True), ("ML-KEM-768", False), ("SLH-DSA-SHA2-128F", False), ("SM2", False)):
        if algorithm.encode() in advertised:
            suites.append((algorithm, [], with_cert))
    password = b"fixture"
    for algorithm, params, with_cert in suites:
        key = generate(algorithm, *params)
        public = openssl("pkey", "-pubout", "-outform", "DER", data=key)
        private = openssl("pkcs8", "-topk8", "-nocrypt", "-outform", "DER", data=key)
        cert = certificate(key, "store.example.test") if with_cert else b""
        der = openssl("x509", "-outform", "DER", data=cert) if cert else b""
        source = package(key + cert, password, "-name", "server", *([] if cert else ["-nocerts"]))
        assert exchange(Op.PUBLIC, source, password) == public
        if cert:
            assert exchange(Op.CERTIFICATE, source, password) == der
        if algorithm == "RSA":
            assert exchange(Op.RSA, source, password) == public
        if algorithm.startswith("ML-KEM"):
            assert exchange(Op.HYBRID, source, password) == public
            hybrid = exchange(Op.CREATE_HYBRID, private, password)
            unpack(hybrid, password, public, b"", 13)
        fresh = exchange(Op.CREATE_PAIR if cert else Op.CREATE_KEY, private, password, der)
        unpack(fresh, password, public, der, 13)
        repacked = exchange(Op.REPACK, source, password)
        unpack(repacked, password, public, der, 17)
        print(f"PKCS #12 {algorithm} import, export and re-export passed with {version}")

    key = generate("ED25519")
    cert = certificate(key, "store.example.test")
    authority = certificate(generate("ED25519"), "issuer.example.test")
    ca_der = openssl("x509", "-outform", "DER", data=authority)
    password = "测试🔐".encode()
    for mac, cipher, count in (("sha256", "AES-128-CBC", 1), ("sha384", "AES-192-CBC", 2), ("sha512", "AES-256-CBC", 7)):
        pfx = package(key + cert + authority, password, "-name", "server", "-caname", "authority", "-iter", str(count),
                      "-macalg", mac, "-certpbe", cipher, "-keypbe", cipher)
        assert exchange(Op.AUTHORITY, pfx, password) == ca_der
        assert exchange(Op.AUTHORITY, exchange(Op.REPACK, pfx, password), password) == ca_der
    named = package(key + cert, b"", "-name", "证书", "-iter", "5", "-certpbe", "NONE")
    assert exchange(Op.FIRST_NAME, named, b"") == "证书".encode()
    unnamed = package(key + cert, password, "-iter", "5")
    assert len(exchange(Op.FIRST_NAME, unnamed, password)) > 0
    plain_key = package(key + cert, password, "-iter", "5", "-keypbe", "NONE")
    exchange(Op.CONTENTS, plain_key, password, error=-2)
    no_mac = package(key + cert, password, "-iter", "5", "-nomac")
    exchange(Op.CONTENTS, no_mac, password, error=-1)
    print("PKCS #12 aliases, extra certificate, PBES2 variants and protection checks passed")
    encrypted = openssl("pkcs8", "-topk8", "-v2", "aes-256-cbc", "-iter", "5", "-outform", "DER",
                        "-passout", "pass:fixture", data=key)
    check_bag_order(exchange, encrypted, openssl("x509", "-outform", "DER", data=cert), ca_der)


def check_pkcs12(lib, *, files=True):
    for case in ("run_keystore", "run_keystore_keys", "run_keystore_errors"):
        result = lib[case]()
        assert result == 0, (case, result)
    print("Key store typed lookups, hybrid cipher, ownership and replacement checks passed")
    exchange = exchange_api(lib)
    check_vectors(exchange)
    if files:
        check_files(lib)
    check_openssl(exchange)


def check_files(lib):
    run = lib.run_keystore_files
    run.argtypes = [P, N]
    run.restype = I
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        (folder / "directory").mkdir()
        source = os.fsencode(folder)
        result = run(source, len(source))
        assert result == 0, ("run_keystore_files", result)
        assert sorted(item.name for item in folder.iterdir()) == ["directory", "keys.p12"]
        if os.name == "posix":
            assert (folder / "keys.p12").stat().st_mode & 0o077 == 0
    print("Key store file import, atomic replacement and failure cleanup passed")


if __name__ == "__main__":
    if "--without-files" in sys.argv:
        sys.argv.remove("--without-files")
        run_checks([("keystore_vectors", lambda lib: check_pkcs12(lib, files=False))])
    else:
        run_checks([(("keystore_vectors", "keystore_files"), check_pkcs12)])
