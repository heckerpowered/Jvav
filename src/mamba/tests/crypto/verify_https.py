"""HTTPS cryptographic primitives. Run with path/to/mamba and optional flags."""

import ctypes as c
import hashlib
import hmac
import json

from verify import HERE, I, KEM_SIZES, N, P, run_checks


def kdf_function(lib):
    run = lib.run_kdf
    run.argtypes = [P, N, P, N, P, N, P, N, I]
    run.restype = I

    def call(op, size, key, a=b"", b=b"", ok=True):
        dst = c.create_string_buffer(b"\xa5" * (size + 1), size + 1)
        assert run(dst, size, key, len(key), a, len(a), b, len(b), op) == ok
        assert dst.raw[-1] == 0xa5
        if not ok:
            assert dst.raw == b"\xa5" * (size + 1)
        return dst.raw[:size]

    return call


def check_kdf(call):
    # RFC 4231 §4.2 and long-key coverage.
    assert call(0, 32, b"\x0b" * 20, b"Hi There").hex() == (
        "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7")
    for i, sha in enumerate((hashlib.sha256, hashlib.sha384, hashlib.sha512)):
        n = sha().digest_size
        for key in (b"", b"\x0b" * 20, bytes(range(200))):
            for msg in (b"", b"Hi There", bytes(range(255))):
                assert call(i, n, key, msg) == hmac.digest(key, msg, sha)
        if i == 2:
            continue
        for cut in (0, 1, 55, 56, 64, 111, 112, 127, 128, 255):
            a, b = msg[:cut], msg[cut:]
            assert call(10 + i, n * 2, b"", a, b) == sha(a).digest() + sha(msg).digest()
        prk = call(3 + i, n, b"", msg)
        assert prk == hmac.digest(bytes(n), msg, sha)
        prev = expected = b""
        for counter in range(1, 256):
            prev = hmac.digest(prk, prev + b"info" + bytes([counter]), sha)
            expected += prev
        for length in (0, 1, n, n * 2 + 1, 255 * n):
            assert call(5 + i, length, prk, b"info") == expected[:length]
        call(5 + i, 255 * n + 1, prk, ok=False)
        call(5 + i, n, prk[:-1], ok=False)
        call(7 + i, n, prk, b"", ok=False)
        call(7 + i, n, prk, b"\x80", ok=False)
        call(7 + i, n, prk, bytes(250), ok=False)
        call(7 + i, n, prk, b"x", bytes(256), ok=False)
        label, context = b"k" * 249, bytes(range(255))
        info = bytes([0, n, 255]) + b"tls13 " + label + b"\xff" + context
        assert call(7 + i, n, prk, label, context) == hmac.digest(prk, info + b"\x01", sha)
        call(12, n - 1, b"", ok=False)
        call(13, n - 1, prk, ok=False)
        call(14, n, prk, bytes(n - 1), ok=False)
        call(15, 0, prk, bytes(n), bytes(n - 1), False)
        assert call(16, n, prk) == call(7 + i, n, prk, b"traffic upd")
        call(16, n - 1, prk, ok=False)
        for key_size in ((16, 32) if n == 32 else (32,)):
            key = call(7 + i, key_size, prk, b"key")
            iv = call(7 + i, 12, prk, b"iv")
            assert call(17, key_size + 12, prk) == key + iv
        call(17, 24 + 12, prk, ok=False)
        if n == 48:
            call(17, 16 + 12, prk, ok=False)
        for op, role in ((18, b"client"), (19, b"server")):
            prefix = b" " * 64 + b"TLS 1.3, " + role + b" CertificateVerify\0"
            assert call(op, 98 + n, prk) == prefix + prk
            call(op, 97 + n, prk, ok=False)
            call(op, 98 + n - 1, prk[:-1], ok=False)
        call(20, n, prk, bytes(n - 1), ok=False)

    # RFC 5869 A.1.
    prk = call(3, 32, bytes(range(13)), b"\x0b" * 22)
    assert prk.hex() == "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5"
    assert call(5, 42, prk, bytes(range(240, 250))).hex() == (
        "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865")

    # RFC 8448 §3, server handshake traffic secret and write material.
    handshake = call(3, 32, bytes.fromhex("6f2615a108c702c5678f54fc9dbab69716c076189c48250cebeac3576c3611ba"),
                     bytes.fromhex("8bd4054fb55b9d63fdfbacf9f04b9f0d35e6d63f537563efd46272900f89492d"))
    transcript = bytes.fromhex("860c06edc07858ee8e78f0e7428c58edd6b43f2ca3e6e95f02ed063cf0e1cad8")
    traffic = call(7, 32, handshake, b"s hs traffic", transcript)
    assert traffic.hex() == "b67b7d690cc16c4e75e54213cb2d37b4e9c912bcded9105d42befd59d391ad38"
    assert call(7, 16, traffic, b"key").hex() == "3fce516009c21727d0f2e4e86ee403bc"
    iv = call(7, 12, traffic, b"iv")
    assert iv.hex() == "5d313eb2671276ee13000b30"
    assert call(9, 12, iv) == bytes(x ^ y for x, y in zip(iv, bytes(4) + bytes(range(1, 9))))
    early = call(12, 32, b"")
    shared = bytes.fromhex("8bd4054fb55b9d63fdfbacf9f04b9f0d35e6d63f537563efd46272900f89492d")
    assert call(13, 32, early, shared) == handshake
    # Transcript through the server CertificateVerify in RFC 8448 §3.
    before_finished = bytes.fromhex("edb7725fa7a3473b031ec8ef65a2485493900138a2b91291407d7951a06110ed")
    finished = call(14, 32, traffic, before_finished)
    assert finished.hex() == "9b9b141d906337fbd2cbdce71df4deda4ab42c309572cb7fffee5454b78f0718"
    call(15, 0, traffic, before_finished, finished)
    call(15, 0, traffic, before_finished, bytes([finished[0] ^ 1]) + finished[1:], False)
    check_schedule(call)
    print("Incremental SHA-2, HMAC, HKDF and TLS 1.3 key derivation passed")


def check_schedule(call):
    # NIST ACVP TLS-v1.3-KDF-RFC8446, first case for each hash and mode.
    for case in json.loads((HERE / "tls13.json").read_text()):
        def field(name):
            return bytes.fromhex(case[name])

        sha = {"SHA2-256": hashlib.sha256, "SHA2-384": hashlib.sha384}[case["hmacAlg"]]
        size = sha().digest_size
        psk = b"" if case["runningMode"] == "DHE" else field("psk")
        dhe = b"" if case["runningMode"] == "PSK" else field("dhe")
        client = field("helloClientRandom")
        hello = client + field("helloServerRandom")
        server_finished = hello + field("finishedServerRandom")
        both_finished = server_finished + field("finishedClientRandom")
        early = call(12, size, psk)
        handshake = call(13, size, early, dhe)
        main = call(13, size, handshake)
        for key, label, transcript, expected in (
            (early, b"c e traffic", client, "clientEarlyTrafficSecret"),
            (early, b"e exp master", client, "earlyExporterMasterSecret"),
            (handshake, b"c hs traffic", hello, "clientHandshakeTrafficSecret"),
            (handshake, b"s hs traffic", hello, "serverHandshakeTrafficSecret"),
            (main, b"c ap traffic", server_finished, "clientApplicationTrafficSecret"),
            (main, b"s ap traffic", server_finished, "serverApplicationTrafficSecret"),
            (main, b"exp master", server_finished, "exporterMasterSecret"),
            (main, b"res master", both_finished, "resumptionMasterSecret"),
        ):
            output = call(7 if size == 32 else 8, size, key, label, sha(transcript).digest())
            assert output == field(expected), (case["tcId"], expected)


def aead_function(lib):
    run = lib.run_aead
    run.argtypes = [P, N, P, N, P, N, P, N, P, N, I]
    run.restype = I

    def call(op, size, key, iv=b"", aad=b"", src=b"", ok=True):
        out = c.create_string_buffer(b"\x55" * (size + 1), size + 1)
        result = run(out, size, key, len(key), iv, len(iv), aad, len(aad), src, len(src), op)
        assert result == ok, (op, size, len(key), len(iv))
        assert out.raw[size] == 0x55
        if not ok:
            assert out.raw == b"\x55" * (size + 1)
        return out.raw[:size]

    return call


def check_aead(call):
    def vector(op, key, iv, aad, msg, expected):
        size = len(bytes.fromhex(expected))
        sealed = call(op, size, key, iv, aad, msg)
        assert sealed.hex() == expected, (op, sealed.hex())
        assert call(op + 1, len(msg), key, iv, aad, sealed) == msg
        for i in (0, len(msg), len(sealed) - 1):
            modified = sealed[:i] + bytes([sealed[i] ^ 1]) + sealed[i + 1:]
            call(op + 1, len(msg), key, iv, aad, modified, False)
        call(op + 1, len(msg), key, iv, aad + b"x", sealed, False)
        call(op + 1, len(msg), key, iv, aad, sealed[:-1], False)
        call(op, size - 1, key, iv, aad, msg, False)
        call(op, size, key, iv[:-1], aad, msg, False)
        call(op, size, key[:-1], iv, aad, msg, False)

    # NIST AES-GCM worked examples #5, both key sizes used by TLS.
    key = bytes.fromhex("feffe9928665731c6d6a8f9467308308")
    iv = bytes.fromhex("cafebabefacedbaddecaf888")
    aad = bytes.fromhex("3ad77bb40d7a3660a89ecaf32466ef97f5d3d585")
    msg = bytes.fromhex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                        "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39")
    vector(0, key, iv, aad, msg,
           "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
           "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091f07c2528eea2fca1211f905e1b6a881b")
    vector(0, key * 2, iv, aad, msg,
           "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
           "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662e097195f4532da895fb917a5a55c6aa0")
    vector(0, bytes(16), bytes(12), b"", b"", "58e2fccefa7e3061367f1d57a4e7455a")

    # NIST ACVP-AES-CCM-1.0 cases 2021, 3992, 2561 and 2521.
    vector(7, bytes.fromhex("b606ea27a38c9f56ca97e75dc857e309"), bytes.fromhex("9ed7f9461aeabd572efa5d3c"),
           bytes.fromhex("63813df84c8718bdd50ac77df2614ebe8d9de2771243c96b0c132ceeb1c6357b"),
           bytes.fromhex("de46b732477e84dd88f14b2cf4ad0ffaa091c3f01d0a3568f97cf923b4823865"),
           "10800dfbeda9b9bc8e9ed63da4e37281619dc676fa9fe88478c5aedd9d7970ee58dcdbf55a6fc1809b110c5d469670c0")
    vector(9, bytes.fromhex("b657645040c9f19065317acebd562578"), bytes.fromhex("f39c8dc3c565798bb081b431"),
           bytes.fromhex("41f991c0feb44a8d675952f9c348e5d7259fd1124e5f21ac296a5258017b549f"),
           bytes.fromhex("40fa0e1b8a0951289825a117303643c92dde034fe292520f97dfa845c425e867"),
           "880a6cb0e5038e17d9abfe2c70b2e575723a868dc4a972ddfae66c727198c6bf1d4864d3b504abd2")
    vector(7, bytes.fromhex("1449e5abe2a2daf5c6ef192a273c8368"), bytes.fromhex("df9ee1814c527d71b2b6d7c0"),
           b"", b"", "490d2632ef80335fd8879b73d2ae9abf")
    vector(9, bytes.fromhex("50af8328a9ffacfc84de2ae770a6cf81"), bytes.fromhex("021eecf733aedf13030706bb"),
           b"", b"", "a2fff296e429628c")
    # The negotiated tag length is authenticated. A truncated 16-byte tag fails.
    full = call(7, len(msg) + 16, key, iv, aad, msg)
    call(10, len(msg), key, iv, aad, full[:-8], False)

    # RFC 8439 §§2.3.2, 2.5.2 and 2.8.2.
    key, iv = bytes(range(32)), bytes.fromhex("000000090000004a00000000")
    assert call(4, 64, key, iv).hex() == (
        "10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
        "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e")
    call(6, 64, key, iv, b"", bytes(64))
    call(6, 65, key, iv, b"", bytes(65), False)
    key = bytes.fromhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b")
    assert call(5, 16, key, src=b"Cryptographic Forum Research Group").hex() == (
        "a8061dc1305136c6c22b8baf0c0127a9")
    vector(2, bytes(range(128, 160)), bytes.fromhex("070000004041424344454647"),
           bytes.fromhex("50515253c0c1c2c3c4c5c6c7"),
           b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
           b"sunscreen would be it.",
           "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
           "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
           "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
           "3ff4def08e4b7a9de576d26586cec64b61161ae10b594f09e26a7e902ecbd0600691")
    print("AES-GCM, AES-CCM, AES-CCM-8, ChaCha20, Poly1305 and ChaCha20-Poly1305 passed")


def check_random(lib, agree):
    # Only a platform API smoke test, not a statistical test of the RNG.
    run = lib.run_random
    run.argtypes = [P, N]
    run.restype = I
    for size in (0, 32, 256, 257, 1025):
        buf = c.create_string_buffer(b"\xaa" * (size + 1), size + 1)
        assert run(buf, size)
        assert buf.raw[-1] == 0xaa
        before = buf.raw
        assert run(buf, size)
        if size:
            assert before[:size] != buf.raw[:size]
        assert buf.raw[-1] == 0xaa
    keygen = lib.run_keygen
    keygen.argtypes = [P, N, P, N, I]
    keygen.restype = I
    for op, (n, size) in enumerate(((32, 32), (65, 32), (97, 48), (133, 66))):
        a, b, x, y, left, right = map(c.create_string_buffer, (n, n, size, size, size, size))
        assert not keygen(a, n - 1, x, size, op)
        assert a.raw == bytes(n) and x.raw == bytes(size)
        assert keygen(a, n, x, size, op)
        assert keygen(b, n, y, size, op)
        assert agree(left, x, size, b, n, op)
        assert agree(right, y, size, a, n, op)
        assert left.raw == right.raw
    print("System random bytes and ephemeral ECDH key generation passed")


def check_records(lib):
    kdf = kdf_function(lib)
    aead = aead_function(lib)
    agree = lib.run_agreement
    agree.argtypes = [P, P, N, P, N, I]
    agree.restype = I
    nonce = lib.run_nonce
    nonce.argtypes = [P, P, c.c_uint64]
    nonce.restype = I
    check_kdf(kdf)
    check_aead(aead)
    check_random(lib, agree)
    check_trace(kdf, aead, agree, nonce)


def check_trace(kdf, aead, agree, nonce):
    # RFC 8448 §3. All offsets below are specific to this published trace.
    # Exercise record protection and Finished, without authenticating a certificate.
    records = {k: bytes.fromhex(v) for k, v in json.loads((HERE / "rfc8448.json").read_text()).items()}
    client, server = records["client_hello"][5:], records["server_hello"][5:]
    assert server[-42:-38] == b"\x00\x1d\x00\x20"
    shared = c.create_string_buffer(32)
    assert agree(shared, records["client_private"], 32, server[-38:-6], 32, 0)
    early = kdf(12, 32, b"")
    handshake = kdf(13, 32, early, shared.raw)
    hello_hash = kdf(10, 64, b"", client, server)[32:]
    client_hs = kdf(20, 32, handshake, hello_hash)
    server_hs = kdf(7, 32, handshake, b"s hs traffic", hello_hash)

    def record(name, secret, sequence):
        header, ciphertext = records[name][:5], records[name][5:]
        material = kdf(17, 28, secret)
        key, iv = material[:16], material[16:]
        n = c.create_string_buffer(12)
        assert nonce(n, iv, sequence)
        inner = aead(1, len(ciphertext) - 16, key, n.raw, header, ciphertext)
        assert aead(0, len(ciphertext), key, n.raw, header, inner) == ciphertext
        return inner

    flight = record("server_handshake", server_hs, 0)
    assert flight[-37:-33] == b"\x14\0\0\x20" and flight[-1] == 22
    before, through = (kdf(10, 64, b"", client + server, flight[:end])[32:] for end in (-37, -1))
    kdf(15, 0, server_hs, before, flight[-33:-1])
    finished = kdf(14, 32, client_hs, through)
    assert record("client_finished", client_hs, 0) == b"\x14\0\0\x20" + finished + b"\x16"
    main = kdf(13, 32, handshake)
    client_ap = kdf(7, 32, main, b"c ap traffic", through)
    server_ap = kdf(7, 32, main, b"s ap traffic", through)
    assert record("ticket", server_ap, 0).startswith(b"\x04\0\0\xc9")
    for role, secret, sequence in (("client", client_ap, 0), ("server", server_ap, 1)):
        assert record(role + "_data", secret, sequence) == bytes(range(50)) + b"\x17"
        assert record(role + "_close", secret, sequence + 1) == b"\x01\x00\x15"
    print("RFC 8448 1-RTT key schedule, Finished and seven encrypted records passed")


def check_nist(lib):
    # RFC 5903 §8. TLS puts 04 before the two uncompressed coordinates.
    run = lib.run_ec
    run.argtypes = [P, N, P, N, P, N, I]
    run.restype = I
    for i, case in enumerate(json.loads((HERE / "nist.json").read_text())):
        d, pk, peer, secret, order = (bytes.fromhex(case[k]) for k in
                                      ("private", "public", "peer", "secret", "order"))
        size = len(d)
        out = c.create_string_buffer(len(pk))
        assert run(out, len(pk), d, size, b"", 0, i)
        assert out.raw == pk, (size, out.raw.hex())
        for invalid in (bytes(size), order, bytes([255]) * size):
            assert not run(out, len(pk), invalid, size, b"", 0, i)
            assert out.raw == pk
        assert run(out, size, d, size, peer, len(peer), i + 3)
        assert out.raw[:size] == secret, size
        for bad in (peer[:-1], b"\x02" + peer[1:], b"\x04" + bytes(size * 2),
                    peer[:-1] + bytes([peer[-1] ^ 1]), b"\x04" + bytes([255]) * (2 * size)):
            assert not run(out, size, d, size, bad, len(bad), i + 3)
            assert out.raw[:size] == secret
        # The two valid scalar endpoints give the same x coordinate as
        # the peer. Include leading zero bytes and the partial top limb.
        for scalar in (1, int.from_bytes(order, "big") - 1):
            assert run(out, size, scalar.to_bytes(size, "big"), size, peer, len(peer), i + 3)
            assert out.raw[:size] == peer[1:1 + size]
        check_ecdsa(lib, case, i)
    print("P-256, P-384 and P-521 ECDH and ECDSA passed")


def check_ecdsa(lib, case, i):
    # RFC 6979 A.2.5-A.2.7, "sample" with each TLS 1.3 curve/hash pair.
    verify = lib.run_ecdsa
    verify.argtypes = [P, N, P, N, P, N, I]
    verify.restype = I
    key, r, s = (bytes.fromhex(case[k]) for k in ("signer", "r", "s"))

    def integer(x):
        x = x.lstrip(b"\0") or b"\0"
        if x[0] >= 128:
            x = b"\0" + x
        return bytes([2, len(x)]) + x

    def sequence(body):
        return (b"\x30\x81" if len(body) >= 128 else b"\x30") + bytes([len(body)]) + body

    sig = sequence(integer(r) + integer(s))
    digest = (hashlib.sha256, hashlib.sha384, hashlib.sha512)[i](b"sample").digest()
    assert verify(sig, len(sig), key, len(key), b"sample", 6, i)
    assert verify(sig, len(sig), key, len(key), digest, len(digest), 3)
    # The prehashed API also accepts longer SHA-2 digests. Only the
    # leftmost order-width bits enter ECDSA on P-256 and P-384.
    for length in (48, 64):
        if length > len(digest):
            extended = digest.ljust(length, b"\xff")
            assert verify(sig, len(sig), key, len(key), extended, length, 3)
    for wrong in (bytes(len(digest)), b"\xff" * len(digest)):
        assert not verify(sig, len(sig), key, len(key), wrong, len(wrong), 3)
    for bad_key in (b"\x04" + bytes(len(key) - 1), key[:-1] + bytes([key[-1] ^ 1])):
        assert not verify(sig, len(sig), bad_key, len(bad_key), digest, len(digest), 3)
    assert not verify(sig, len(sig), key, len(key), b"sample!", 7, i)
    assert not verify(sig, len(sig), key, len(key), digest, len(digest) - 1, 3)
    for bad in (sig[:-1], sig + b"\0", sig[:1], sig[:1] + b"\x80" + sig[2:],
                sequence(integer(r) + integer(b"\0")), sequence(integer(r) + b"\x02\x01\xff"),
                sequence(b"\x02\x02\x00\x01" + integer(s)),
                sequence(integer(bytes.fromhex(case["order"])) + integer(s)),
                sequence(integer(r) + integer(bytes.fromhex(case["order"])))):
        assert not verify(bad, len(bad), key, len(key), b"sample", 6, i)


def check_rsa(lib):
    # NIST CAVP 186-3rsatestvectors.zip, first valid 2048-bit case per
    # SHA-2 variant in SigVerPSS and SigVer15, plus an ACVP FIPS 186-5
    # RSA-SigVer 4096-bit case with a public exponent wider than 32 bits.
    run = lib.run_rsa
    run.argtypes = [P, N, P, N, c.c_uint64, P, N, I]
    run.restype = I
    for case in json.loads((HERE / "rsa.json").read_text()):
        sig, n, msg = (bytes.fromhex(case[k]) for k in ("sig", "n", "msg"))
        e = case["e"]
        op = ("SHA256", "SHA384", "SHA512").index(case["hash"])
        if case["scheme"] == "15":
            op += 3
        assert run(sig, len(sig), n, len(n), e, msg, len(msg), op)
        assert not run(sig, len(sig), n, len(n), e, msg, len(msg) - 1, op)
        assert not run(sig, len(sig), n, len(n), e, msg, len(msg), (op + 3) % 6)
        assert not run(sig, len(sig) - 1, n, len(n), e, msg, len(msg), op)
        assert not run(n, len(n), n, len(n), e, msg, len(msg), op)
        for invalid in (0, 1, 2, 65536):
            assert not run(sig, len(sig), n, len(n), invalid, msg, len(msg), op)
    print("RSA-PSS and PKCS#1 v1.5 with SHA-256/384/512 passed")


def hybrid_function(lib):
    run = lib.run_hybrid
    run.argtypes = [c.c_uint16, P, N, P, N, P, N, P, N, P, I]
    run.restype = I
    return run


def check_hybrid(lib):
    # RFC 10024 wire layouts. Use the independent ECDH and ML-KEM
    # vectors above to check which component occupies each substring.
    run = hybrid_function(lib)
    nist = json.loads((HERE / "nist.json").read_text())
    kem = json.loads((HERE / "mlkem.json").read_text())
    x = dict(private="77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a",
             public="8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a",
             peer="de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f",
             secret="4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742")
    for group, curve, case, server_key in (
        (0x11ec, x, kem[1], "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb"),
        (0x11eb, nist[0], kem[1], "c6ef9c5d78ae012a011164acb397ce2088685d8f06bf9be0b283ab46476bee53"),
        (0x11ed, nist[1], kem[2], "41cb0779b4bdb85d47846725fbec3c94"
                                  "30fab46cc8dc5060855cc9bda0aa2942e0308312916b8ed2960e4bd55a7448fc"),
    ):
        d, pk, peer, dh = (bytes.fromhex(curve[k]) for k in ("private", "public", "peer", "secret"))
        e = bytes.fromhex(server_key)
        seed, coins = (bytes.fromhex(case[k]) for k in ("seed", "m"))
        ne, nd, nc = KEM_SIZES[case["parameterSet"]]
        first = group == 0x11ec
        n, m, k = len(pk) + ne, len(peer) + nc, len(dh) + 32
        client, dk, server, shared, recovered = map(c.create_string_buffer, (n, nd, m, k, k))
        assert run(group, client, n, dk, nd, d, len(d), seed, 64, None, 0) == 0
        ek = client.raw[:ne] if first else client.raw[len(pk):]
        assert client.raw == (ek + pk if first else pk + ek)
        assert hashlib.sha256(ek).hexdigest() == case["ek_sha256"]
        assert hashlib.sha256(dk.raw).hexdigest() == case["dk_sha256"]
        assert run(group, server, m, shared, k, e, len(e), client, n, coins, 1) == 0
        assert (server.raw[nc:] if first else server.raw[:len(peer)]) == peer
        assert (shared.raw[32:] if first else shared.raw[:len(dh)]) == dh
        assert run(group, recovered, k, dk, nd, d, len(d), server, m, None, 2) == 0
        assert recovered.raw == shared.raw
        assert run(group, recovered, k, dk, nd, d, len(d), server, m - 1, None, 2) == 1
        bad = server.raw[:nc] + bytes(32) if first else bytes(len(peer)) + server.raw[len(peer):]
        assert run(group, recovered, k, dk, nd, d, len(d), bad, m, None, 2) == 1
        broken = dk.raw[:-64] + bytes([dk.raw[-64] ^ 1]) + dk.raw[-63:]
        assert run(group, recovered, k, broken, nd, d, len(d), server, m, None, 2) == 2
        assert recovered.raw == shared.raw
        invalid = b"\xff\xff" + ek[2:]
        bad = invalid + pk if first else pk + invalid
        assert run(group, server, m, shared, k, e, len(e), bad, n, coins, 1) == 1
        assert recovered.raw == shared.raw
    print("TLS 1.3 hybrid key shares and combined secrets passed")


def check_random_failure(lib):
    run = lib["std.cryptography.primitives.random.device.run_failure"]
    run.argtypes = [P, N]
    run.restype = I
    output = c.create_string_buffer(b"\xaa" * 258, 258)
    assert run(output, 256)
    assert output.raw == b"\x5a" * 256 + b"\xaa\xaa"
    assert not run(output, 257)
    assert output.raw == bytes(257) + b"\xaa"
    generate = lib["std.cryptography.primitives.random.device.run_invalid_samples"]
    generate.argtypes = [P, P]
    generate.restype = I
    pk = c.create_string_buffer(b"\xaa" * 65, 65)
    private = c.create_string_buffer(b"\x55" * 32, 32)
    assert not generate(pk, private)
    assert pk.raw == b"\xaa" * 65 and private.raw == b"\x55" * 32
    print("Random source failure and rejected scalar checks passed")


if __name__ == "__main__":
    run_checks([
        (("kdf", "aead", "random"), check_records),
        ("nist", check_nist),
        ("rsa", check_rsa),
        ("hybrid", check_hybrid),
        ("random_failure", check_random_failure),
    ])
