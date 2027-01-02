"""Native X.509 and PKCS #10 tests with optional two-way OpenSSL interop."""

import ctypes as c
from enum import IntEnum
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from verify import I, N, P, run_checks
from verify_key_formats import pem


class Op(IntEnum):
    REQUEST = 0
    ROOT = 1
    LEAF = 2
    VERIFY_REQUEST = 3
    VERIFY_SELF_SIGNED = 4
    CERTIFICATE_PEM = 5
    REQUEST_PEM = 6
    CERTIFICATE_DER = 7
    REQUEST_DER = 8
    ISSUE = 9
    ISSUE_FROM_CA = 10


# RFC 8032 section 7.1 test keys 1 and 2, in RFC 8410 PKCS #8 envelopes.
KEY = bytes.fromhex("302e020100300506032b657004220420"
                    "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
ISSUER = bytes.fromhex("302e020100300506032b657004220420"
                       "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb")


def check_formats(convert):
    cert = convert(Op.ROOT, ISSUER)
    request = convert(Op.REQUEST, KEY)
    leaf = convert(Op.LEAF, ISSUER)
    assert convert(Op.ISSUE, request) == leaf
    assert b"500101000000Z" in cert and b"99991231235959Z" in cert
    assert b"210101000000Z" in leaf and b"20500101000000Z" in leaf
    assert convert(Op.VERIFY_REQUEST, request) == bytes.fromhex(
        "302a300506032b6570032100d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
    for label, der, encode, decode, verify in (
        (b"CERTIFICATE", cert, Op.CERTIFICATE_PEM, Op.CERTIFICATE_DER, Op.VERIFY_SELF_SIGNED),
        (b"CERTIFICATE REQUEST", request, Op.REQUEST_PEM, Op.REQUEST_DER, Op.VERIFY_REQUEST),
    ):
        block = pem(label, der)
        assert convert(encode, der) == block
        assert convert(decode, block.replace(b"\n", b"\r\n")) == der
        assert convert(decode, block.replace(b"\n", b"\r")) == der
        for invalid in (block + block, block.replace(b"-----END ", b"-----END WRONG "), b"!" + block, block[:-12]):
            convert(decode, invalid, reject=True)
        for invalid in (b"", der + b"\0", der + der, der[:-1], b"\x30\x80" + der[2:]):
            convert(encode, invalid, reject=True)
        convert(verify, der[:-1] + bytes([der[-1] ^ 1]), reject=True)

    # Reject a malformed request while parsing, independently of its signature.
    for before, after in (
        ("020100", "020101"),            # unsupported version
        ("a030302e", "a130302e"),        # wrong attributes tag
        ("3121301f", "3021301f"),        # extensionRequest value must be a SET
        ("8704c0000201", "8703c0000201"),
        ("032100", "042100"),            # malformed subjectPublicKey BIT STRING
        ("034100", "034101"),            # non-byte-aligned signature
    ):
        changed = request.replace(bytes.fromhex(before), bytes.fromhex(after), 1)
        assert changed != request
        convert(Op.REQUEST_PEM, changed, reject=True)
    tampered = request.replace(b"example.test", b"changed.test", 1)
    convert(Op.VERIFY_REQUEST, tampered, reject=True)
    convert(Op.ISSUE, tampered, reject=True)
    print("X.509 v3 and PKCS #10 known answers, PEM/DER, ownership, issuance and rejection checks passed")


def check_files(lib, convert):
    run = lib.run_x509_files
    run.argtypes = [P, N]
    run.restype = I
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp)
        request = convert(Op.REQUEST, KEY)
        ca = convert(Op.ROOT, ISSUER)
        leaf = convert(Op.LEAF, ISSUER)
        (path / "leaf.der").write_bytes(leaf)
        (path / "issuer.pem").write_bytes(pem(b"CERTIFICATE", ca))
        (path / "request.der").write_bytes(request)
        (path / "request.pem").write_bytes(pem(b"CERTIFICATE REQUEST", request))
        (path / "chain.der").write_bytes(leaf + ca)
        (path / "chain.pem").write_bytes(pem(b"CERTIFICATE", leaf) + pem(b"CERTIFICATE", ca))
        base = temp.encode()
        status = run(base, len(base))
        assert status == 0, ("run_x509_files", status)
    print("X.509 and PKCS #10 file import passed")


def check_openssl(convert):
    exe = shutil.which("openssl")
    if not exe:
        print("OpenSSL unavailable, skipped external X.509 checks")
        return

    def openssl(*args, data=b""):
        result = subprocess.run([exe, *args], input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert result.returncode == 0, (args, result.stderr.decode(errors="replace"))
        if args[:2] == ("req", "-verify"):
            assert b"verify OK" in result.stderr + result.stdout, result.stderr
        return result.stdout

    version = openssl("version").decode().strip()
    if not version.startswith("OpenSSL "):
        print(f"{version}, skipped OpenSSL-specific X.509 checks")
        return
    advertised = openssl("list", "-public-key-algorithms").upper()
    suites = [("ED25519", []), ("RSA", ["-pkeyopt", "rsa_keygen_bits:2048"])]
    suites.extend(("EC", ["-pkeyopt", f"ec_paramgen_curve:{curve}"]) for curve in ("prime256v1", "secp384r1", "secp521r1"))
    for algorithm in ("ML-DSA-44", "ML-DSA-65", "ML-DSA-87"):
        if algorithm.encode() in advertised:
            suites.append((algorithm, []))
        else:
            print(f"{algorithm} unavailable in {version}, skipped external X.509 check")

    with tempfile.TemporaryDirectory() as temp:
        root_file = Path(temp) / "root.pem"
        issue_root = Path(temp) / "issuer.pem"
        issue_root.write_bytes(pem(b"CERTIFICATE", convert(Op.ROOT, ISSUER)))
        # An imported issuer may have a pre-existing SKI and name constraints.
        def constrained(constraints):
            return openssl("req", "-new", "-x509", "-key", "/dev/stdin", "-subj", "/CN=Constrained",
                           "-set_serial", "123", "-days", "2", "-outform", "DER",
                           "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign",
                           "-addext", "subjectKeyIdentifier=hash", "-addext", "nameConstraints=critical," + constraints,
                           data=pem(b"PRIVATE KEY", ISSUER))

        allowed = constrained("permitted;DNS:example.test")
        root_file.write_bytes(pem(b"CERTIFICATE", allowed))
        leaf = convert(Op.ISSUE_FROM_CA, allowed)
        openssl("verify", "-x509_strict", "-CAfile", root_file, "-verify_hostname", "example.test", data=pem(b"CERTIFICATE", leaf))
        convert(Op.ISSUE_FROM_CA, constrained("excluded;DNS:example.test"), reject=True)
        convert(Op.ISSUE_FROM_CA, constrained("excluded;IP:192.0.2.0/255.255.255.0"), reject=True)
        print("OpenSSL issuer key identifiers and DNS/IP name constraints passed")

        for algorithm, parameters in suites:
            # Ephemeral private keys stay inside pipes and memory. Only public roots are written.
            key = openssl("genpkey", "-algorithm", algorithm, *parameters)
            private = openssl("pkcs8", "-topk8", "-nocrypt", "-outform", "DER", data=key)
            public = openssl("pkey", "-pubout", "-outform", "DER", data=key)
            request = convert(Op.REQUEST, private)
            root = convert(Op.ROOT, private)
            leaf = convert(Op.LEAF, private)
            assert convert(Op.VERIFY_REQUEST, request) == convert(Op.VERIFY_SELF_SIGNED, root) == public
            openssl("req", "-verify", "-noout", "-inform", "DER", data=request)
            assert openssl("req", "-inform", "DER", "-outform", "DER", data=request) == request
            assert openssl("x509", "-inform", "DER", "-outform", "DER", data=root) == root
            root_file.write_bytes(convert(Op.CERTIFICATE_PEM, root))
            openssl("verify", "-check_ss_sig", "-x509_strict", "-attime", "1700000000", "-CAfile", root_file,
                    "-verify_hostname", "approved.test", data=convert(Op.CERTIFICATE_PEM, leaf))

            args = ("req", "-new", "-key", "/dev/stdin", "-subj", "/O=Other/CN=example.test", "-outform", "DER",
                    "-addext", "subjectAltName=DNS:example.test,IP:192.0.2.1", "-addext", "basicConstraints=critical,CA:TRUE")
            external = openssl(*args, data=key)
            assert convert(Op.VERIFY_REQUEST, external) == public
            external_cert = openssl(*args, "-x509", "-days", "2", "-addext", "keyUsage=critical,keyCertSign,cRLSign", data=key)
            assert convert(Op.VERIFY_SELF_SIGNED, external_cert) == public
            issued = convert(Op.ISSUE, external)
            parsed_key = openssl("x509", "-inform", "DER", "-pubkey", "-noout", data=issued)
            assert openssl("pkey", "-pubin", "-outform", "DER", data=parsed_key) == public
            openssl("verify", "-x509_strict", "-attime", "1700000000", "-CAfile", issue_root,
                    "-verify_ip", "192.0.2.27", data=pem(b"CERTIFICATE", issued))
            print(f"{version} X.509 and CSR in both directions passed for {algorithm} {' '.join(parameters)}".rstrip())


def check_x509(lib, *, files=True):
    for name in ("run_x509_api", "run_x509_errors"):
        status = lib[name]()
        assert status == 0, (name, status)
    run = lib.run_x509
    run.argtypes = [P, N, P, N, I]
    run.restype = N

    def convert(op, data, *, reject=False):
        output = c.create_string_buffer(32768)
        length = run(output, len(output), data, len(data), op)
        assert (length == 0) == reject, (op.name, len(data), reject, length)
        return output.raw[:length]

    check_formats(convert)
    if files:
        check_files(lib, convert)
    check_openssl(convert)


if __name__ == "__main__":
    if "--without-files" in sys.argv:
        sys.argv.remove("--without-files")
        run_checks((("x509", lambda lib: check_x509(lib, files=False)),))
    else:
        run_checks(((("x509", "x509_files"), check_x509),))
