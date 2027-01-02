"""Offline JWK and public JWKS vectors plus optional Node.js interoperability."""

import base64
import ctypes as c
from enum import IntEnum
import hashlib
import json
import shutil
import subprocess

from verify import HERE, I, N, P, run_checks


class Op(IntEnum):
    THUMBPRINT = 0
    SYMMETRIC = 1
    ED = 2
    ED_PUBLIC = 3
    X = 4
    X_PUBLIC = 5
    ECDSA = 6
    ECDSA_PUBLIC = 7
    ECDH = 8
    ECDH_PUBLIC = 9
    RSA = 10
    RSA_PUBLIC = 11
    ML_DSA = 12
    ML_DSA_PUBLIC = 13
    SET = 14
    SELECT = 15
    GENERATE_44 = 16
    GENERATE_65 = 17
    GENERATE_87 = 18
    ADD_ID = 19


def b64(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode("ascii")


def encoded(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":")).encode("ascii")


def convert_api(lib):
    run = lib.run_jwk
    run.argtypes = [P, N, P, N, I]
    run.restype = N
    output = c.create_string_buffer(1048576)

    def convert(op, key, *, reject=False):
        data = key if isinstance(key, bytes) else encoded(key)
        size = run(output, len(output), data, len(data), op)
        assert size <= len(output), (op, "unexpected error", len(data))
        assert (size == 0) == reject, (op, "rejection expected" if reject else "valid input rejected", len(data))
        return c.string_at(output, size)

    return convert


def check_pair(convert, op, public, private, expected_id=None):
    exported = convert(op, private)
    assert json.loads(exported) == private, op
    assert convert(op + 1, public) == encoded(public), op
    expected = b64(hashlib.sha256(encoded(public)).digest())
    if expected_id is not None:
        assert expected == expected_id, op
    assert convert(Op.THUMBPRINT, dict(public, kid="ignored")).decode() == expected
    assert convert(Op.THUMBPRINT, private).decode() == expected
    convert(op, public, reject=True)
    convert(op + 1, private, reject=True)
    return json.loads(exported)


def check_jwk(convert):
    # RFC 7517 A.3. Also exercise one- and two-byte tails and embedded NULs.
    octets = {"kty": "oct", "k": "GawgguFyGrWKav7AX4VKUg"}
    assert convert(Op.SYMMETRIC, dict(octets, alg="A128KW")) == encoded(octets)
    for n in range(1, 70):
        key = {"kty": "oct", "k": b64(bytes(range(n)))}
        assert convert(Op.SYMMETRIC, key) == encoded(key)
        assert convert(Op.THUMBPRINT, key).decode() == b64(hashlib.sha256(encoded(key)).digest())
    escaped = br'{"\u006bty":"o\u0063t","\u006b":"\u0041A"}'
    assert convert(Op.SYMMETRIC, escaped) == b'{"k":"AA","kty":"oct"}'

    # RFC 8037 A.1-A.3 and A.6.
    ed = dict(kty="OKP", crv="Ed25519", x="11qYAYKxCrfVS_7TyWQHOg7hcvPapiMlrwIaaPcHURo")
    ed_key = dict(ed, d=b64(bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")))
    keys = [(Op.ED, check_pair(convert, Op.ED, ed, ed_key, "kPrK_qmxVWaYVA9wwBF6Iuo3vVzz7TxHCTwXBygrS4k"))]
    x = dict(kty="OKP", crv="X25519", x="hSDwCYkwp1R0i33ctD73Wg2_Og0mOBr066SpjqqbTmo")
    x_key = dict(x, d=b64(bytes.fromhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")))
    keys.append((Op.X, check_pair(convert, Op.X, x, x_key)))
    assert convert(Op.X_PUBLIC, dict(x, alg="ECDH-ES", key_ops=[])) == encoded(x)
    assert convert(Op.ED_PUBLIC, dict(ed, alg="Ed25519", use="sig", key_ops=["verify"])) == encoded(ed)
    assert json.loads(convert(Op.ED, dict(ed_key, alg="EdDSA", use="sig", key_ops=["sign", "verify"]))) == ed_key
    escaped = encoded(ed_key).replace(b'"d":', br'"\u0064" : ').replace(b'"nW', br'"\u006eW')
    assert json.loads(convert(Op.ED, escaped)) == ed_key

    # RFC 5903 section 8, across all supported NIST coordinate widths.
    for name, vector in zip(("P-256", "P-384", "P-521"), json.loads((HERE / "nist.json").read_text())):
        d = bytes.fromhex(vector["private"])
        point = bytes.fromhex(vector["public"])[1:]
        pub = dict(kty="EC", crv=name, x=b64(point[:len(d)]), y=b64(point[len(d):]))
        pair = dict(pub, d=b64(d))
        keys.append((Op.ECDSA, check_pair(convert, Op.ECDSA, pub, pair)))
        check_pair(convert, Op.ECDH, pub, pair)
        convert(Op.ECDSA, dict(pair, d=b64(d[1:])), reject=True)
        convert(Op.ECDH, dict(pair, d=b64(bytes(len(d)))), reject=True)
        convert(Op.ECDH, dict(pair, d=b64(bytes.fromhex(vector["order"]))), reject=True)
        convert(Op.ECDSA_PUBLIC, dict(pub, x=b64(point[1:len(d)])), reject=True)
        convert(Op.ECDH_PUBLIC, dict(pub, y=b64(bytes(len(d)))), reject=True)
        convert(Op.ECDSA_PUBLIC, dict(pub, alg="ECDH-ES"), reject=True)
        convert(Op.ECDH_PUBLIC, dict(pub, use="sig"), reject=True)
        convert(Op.ECDSA_PUBLIC, dict(pub, alg="ES256" if name == "P-384" else "ES384"), reject=True)

    # RFC 7638 section 3.1 and RFC 7517 C.1 (published example private key).
    vectors = json.loads((HERE / "jwk_vectors.json").read_text())
    assert convert(Op.THUMBPRINT, vectors["rfc7638_3_1"]) == b"NzbLsXh8uDCcd-6MNwXF4W_7noWXFZAfHkxZsRGC9Xs"
    rsa = vectors["rfc7517_c1"]
    bare = {k: v for k, v in rsa.items() if k not in ("kid", "use")}
    pub = {k: bare[k] for k in ("kty", "e", "n")}
    keys.append((Op.RSA, check_pair(convert, Op.RSA, pub, bare)))
    assert json.loads(convert(Op.RSA, rsa)) == bare
    for name in ("p", "q", "dp", "dq", "d", "qi"):
        convert(Op.RSA, {k: v for k, v in rsa.items() if k != name}, reject=True)
        convert(Op.RSA, dict(rsa, **{name: "AA"}), reject=True)
    convert(Op.RSA, dict(rsa, oth=[]), reject=True)
    convert(Op.RSA, dict(rsa, qi=rsa["dq"]), reject=True)
    for exponent in (bytes(1), b"\x00\x01\x00\x01", bytes([2]), bytes([1]) * 9):
        convert(Op.RSA_PUBLIC, dict(pub, e=b64(exponent)), reject=True)
    for n in (bytes(256), bytes([255]) * 255, bytes([255]) * 1025):
        convert(Op.RSA_PUBLIC, dict(pub, n=b64(n)), reject=True)

    # RFC 9964 Appendix A.1, zero seed and the three published thumbprints.
    for op, alg, kid in (
        (Op.GENERATE_44, "ML-DSA-44", "T4xl70S7MT6Zeq6r9V9fPJGVn76wfnXJ21-gyo0Gu6o"),
        (Op.GENERATE_65, "ML-DSA-65", "Suiu29qbfuaBaR4Ats-c6XQBePB_OpAxAwcTR_0KXVM"),
        (Op.GENERATE_87, "ML-DSA-87", "tRn1JNIkgMsABVQBlXeDHxAIcclh-2IX0UdDEzPt5XU"),
    ):
        key = json.loads(convert(op, bytes(32)))
        public = dict(kty="AKP", alg=alg, pub=key["pub"])
        assert key == dict(public, priv=b64(bytes(32)))
        check_pair(convert, Op.ML_DSA, public, key, kid)
        convert(Op.ML_DSA, dict(key, priv=b64(bytes(31))), reject=True)
        convert(Op.ML_DSA, dict(key, priv=b64(bytes(range(32)))), reject=True)
        convert(Op.ML_DSA_PUBLIC, dict(public, alg="ML-DSA"), reject=True)
        convert(Op.ML_DSA_PUBLIC, dict(public, pub=b64(bytes(32))), reject=True)
        convert(Op.ML_DSA_PUBLIC, {"kty": "AKP", "pub": key["pub"]}, reject=True)
    print("JWK and thumbprints passed for RFCs 7517, 7638, 8037, 5903 and 9964")
    return keys


def check_rejections(convert, keys):
    ed_key, x_key = keys[0][1], keys[1][1]
    public = {k: v for k, v in ed_key.items() if k != "d"}
    raw = encoded(public)
    encoded_private = encoded(ed_key)
    for bad in (
        b"", b"null", b"[]", b"{}", b"not json", raw + b"{}", raw + b"\x00", raw[:-1] + b",}",
        b"\xef\xbb\xbf" + raw, b" " * (65537 - len(raw)) + raw, b'{"kid":"\xff",' + raw[1:],
        b'{"kty":"OKP",' + raw[1:], br'{"kt\u0079":"OKP",' + raw[1:],
        br'{"kid":"\ud834",' + raw[1:], br'{"kid":"\udc00",' + raw[1:],
        br'{"kid":0,' + raw[1:], b'{"more":' + b"[" * 8 + b"]" * 8 + b"," + raw[1:],
        b'{"more":[' + b"0," * 128 + b"1]," + raw[1:],
    ):
        convert(Op.ED_PUBLIC, bad, reject=True)
    assert convert(Op.ED_PUBLIC, b" " * (65536 - len(raw)) + raw) == raw
    for changes in (
        {"use": "enc"}, {"use": True}, {"alg": "none"}, {"alg": "ES256"}, {"alg": ""}, {"alg": None},
        {"kty": "okp"}, {"crv": "Ed448"}, {"x": None}, {"k": "AA"}, {"n": "AQ"}, {"y": "AA"},
        {"pub": "AA"}, {"x5c": []}, {"x5u": "invalid"}, {"x5t": ""}, {"x5t#S256": ""},
        {"key_ops": "verify"}, {"key_ops": [None]}, {"key_ops": ["verify", "verify"]},
        {"key_ops": ["sign"]}, {"key_ops": ["encrypt"]}, {"key_ops": ["unknown"]}, {"key_ops": []},
    ):
        convert(Op.ED_PUBLIC, dict(public, **changes), reject=True)
    for invalid in ("", "A", "AA==", "AA\n", "A+", "A/", "AB", "AAB", "AAAA ", "-_+_", b64(bytes(31)), b64(bytes(33))):
        convert(Op.ED_PUBLIC, dict(public, x=invalid), reject=True)
        convert(Op.ED, dict(ed_key, d=invalid), reject=True)
    for name in ("d", "x", "kty", "crv"):
        convert(Op.ED, {k: v for k, v in ed_key.items() if k != name}, reject=True)
    for bad in (b'{"d":"AA",' + encoded_private[1:], br'{"\u0064":"AA",' + encoded_private[1:],
                encoded_private.replace(b'"d":"', br'"d":"\u0xyz'), encoded_private.replace(b'"d":"', br'"d":"\n')):
        convert(Op.ED, bad, reject=True)
    for name in ("d", "x"):
        convert(Op.ED, dict(ed_key, **{name: x_key[name]}), reject=True)
        convert(Op.X, dict(x_key, **{name: ed_key[name]}), reject=True)
    for key in (bytes(32), bytes([1]) + bytes(31)):
        convert(Op.ED_PUBLIC, dict(public, x=b64(key)), reject=True)
    for key in (bytes(32), bytes([1]) + bytes(31), bytes([255]) * 32, (2**255 - 18).to_bytes(32, "little")):
        convert(Op.X_PUBLIC, dict(kty="OKP", crv="X25519", x=b64(key)), reject=True)
    for bad in ("", "A", "AA==", "AA ", "A+", "A/", "AB", "AAB", "AAAB\n"):
        convert(Op.SYMMETRIC, dict(kty="oct", k=bad), reject=True)
    for bad in ("HS256", "A192KW", "A256GCM", "none", "EdDSA"):
        convert(Op.SYMMETRIC, dict(kty="oct", k=b64(bytes(16)), alg=bad), reject=True)
    convert(Op.SYMMETRIC, dict(kty="oct", k="AA", key_ops=["verify", "encrypt"]), reject=True)
    print("JWK encoding, metadata, mismatched keys and bounds passed")


def check_sets(convert, keys):
    first = {k: v for k, v in keys[0][1].items() if k != "d"}
    second = {k: v for k, v in keys[1][1].items() if k != "d"}
    selected = dict(second, kid="selected", use="enc", extra={"meta": "值"})
    public_set = {"keys": [dict(first, kid="one", key_ops=["verify"]), selected, first]}
    assert json.loads(convert(Op.SET, public_set)) == public_set
    assert json.loads(convert(Op.SELECT, public_set)) == selected
    assert json.loads(convert(Op.SET, {"keys": []})) == {"keys": []}
    assert len(json.loads(convert(Op.SET, {"keys": [first] * 128}))["keys"]) == 128
    # A new ID also counts towards the individual object's member budget.
    almost_full = dict(first, extension=[0] * 123)
    filled = convert(Op.ADD_ID, almost_full)
    assert json.loads(convert(Op.SET, filled))["keys"] == [dict(almost_full, kid="extra")]
    convert(Op.ADD_ID, dict(first, extension=[0] * 124), reject=True)
    convert(Op.ADD_ID, dict(first, kid="existing"), reject=True)
    convert(Op.SELECT, {"keys": [first]}, reject=True)
    for bad in (
        [], {}, {"keys": None}, {"keys": first}, {"keys": [1]}, {"keys": [first, selected, selected]},
        {"keys": [dict(first, kid=""), dict(second, kid="")]}, {"keys": [first] * 129},
        {"keys": [keys[0][1]]}, {"keys": [dict(kty="oct", k="AA")]}, {"keys": [dict(first, alg="ES256")]},
        b'{"keys":[],"keys":[]}', b'{"keys":[{"kty":"OKP","kty":"oct"}]}', b" " * 1048577,
    ):
        convert(Op.SET, bad, reject=True)
    print("Public JWKS lookup, metadata, bounds and private-key rejection passed")


def check_node(convert, keys):
    node = shutil.which("node")
    if not node or int(subprocess.check_output([node, "-p", "process.versions.node.split('.')[0]"])) < 18:
        print("Node.js 18+ unavailable, skipped external JWK interoperability")
        return
    # Only the published test keys above are passed to this local child.
    program = """
const crypto = require('node:crypto')
const keys = JSON.parse(require('node:fs').readFileSync(0, 'utf8'))
const converted = keys.map(key => {
    const privateKey = crypto.createPrivateKey({format: 'jwk', key})
    const publicKey = crypto.createPublicKey(privateKey)
    return [privateKey.export({format: 'jwk'}), publicKey.export({format: 'jwk'})]
})
process.stdout.write(JSON.stringify(converted))
"""
    data = encoded([key for _, key in keys])
    result = json.loads(subprocess.check_output([node, "-e", program], input=data))
    assert len(result) == len(keys)
    for (op, original), (private, public) in zip(keys, result):
        assert private == original, op
        assert json.loads(convert(op, private)) == original
        assert convert(op + 1, public) == encoded(public)
    print("JWK interoperability with Node.js passed for Ed25519, X25519, P-256, P-384, P-521 and RSA")


def check_all(lib):
    heap = "std.memory.resource."
    initial = lib[heap + "remaining"]()
    status = lib.run_jwk_api()
    assert status == 0, ("JWK key ownership and public-set API", status)
    convert = convert_api(lib)
    keys = check_jwk(convert)
    check_rejections(convert, keys)
    check_sets(convert, keys)
    check_node(convert, keys)
    assert lib[heap + "remaining"]() == initial
    assert lib[heap + "released"]() > 0 and lib[heap + "dirty_bytes"]() == 0
    print("JWK allocations released and secret payloads wiped")


if __name__ == "__main__":
    run_checks([(("jwk_api", "cryptography_heap"), check_all)])
