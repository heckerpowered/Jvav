"""Offline AES mode vectors and failures. Add --primitives-only for --no-simd builds."""

import ctypes as c
import sys

from verify import I, N, P, run_checks


CBC, KW, KWP, XTS, GCM_SIV = range(0, 10, 2)
unhex = bytes.fromhex


def check(lib):
    for name in ("mode_helpers", "cbc_padding", "key_wrap", "xts_unit", "gcm_siv_packet"):
        status = lib["run_" + name]()
        assert not status, (name, status)
    print("AES-CBC/PKCS#7, KW, KWP, XTS and GCM-SIV application APIs passed")
    check_primitives(lib)


def check_primitives(lib):
    run = lib.run_aes_mode
    run.argtypes = [P, N] * 5 + [I]
    run.restype = N
    wrapped_size = lib.run_wrapped_size
    wrapped_size.argtypes = [N, I]
    wrapped_size.restype = N

    def call(op, key, data, size, iv=b"", aad=b"", status=1, wipe=False):
        buf = c.create_string_buffer(b"\xa5" * size, size)
        result = run(buf, size, key, len(key), iv, len(iv), aad, len(aad), data, len(data), op)
        assert result == status, (op, len(key), len(data), size, status, result)
        if not status:
            assert buf.raw == (bytes(size) if wipe else b"\xa5" * size), (op, size)
        return buf.raw

    def vector(op, key, plain, encrypted, iv=b"", aad=b""):
        assert call(op, key, plain, len(encrypted), iv, aad) == encrypted, (op, len(key), len(plain))
        unwrapped = len(encrypted) - 8 if op == KWP else len(plain)
        status = len(plain) if op == KWP else 1
        assert call(op + 1, key, encrypted, unwrapped, iv, aad, status) == plain.ljust(unwrapped, b"\0")
        call(op, key, plain, len(encrypted) - 1, iv, aad, 0)
        call(op + 1, key, encrypted, unwrapped + 1, iv, aad, 0)
        call(op, key[:-1], plain, len(encrypted), iv, aad, 0)
        call(op + 1, key[:-1], encrypted, unwrapped, iv, aad, 0)
        if iv:
            call(op, key, plain, len(encrypted), iv[:-1], aad, 0)
            call(op + 1, key, encrypted, unwrapped, iv + b"x", aad, 0)
        if op in (KW, KWP, GCM_SIV):
            for i in {0, len(encrypted) // 2, len(encrypted) - 1}:
                invalid = encrypted[:i] + bytes([encrypted[i] ^ 1]) + encrypted[i + 1:]
                call(op + 1, key, invalid, unwrapped, iv, aad, 0, wipe=op in (KW, KWP))
        if op == GCM_SIV:
            call(op + 1, key, encrypted, unwrapped, iv, aad + b"x", 0)
            call(op + 1, key, encrypted, unwrapped, iv[:-1] + bytes([iv[-1] ^ 1]), aad, 0)

    # NIST SP 800-38A F.2.
    iv = bytes(range(16))
    message = unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
                    "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710")
    for key, ciphertext in (
        ("2b7e151628aed2a6abf7158809cf4f3c",
         "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2"
         "73bed6b8e3c1743b7116e69e222295163ff1caa1681fac09120eca307586e1a7"),
        ("8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b",
         "4f021db243bc633d7178183a9fa071e8b4d9ada9ad7dedf4e5e738763f69145a"
         "571b242012fb7ae07fa9baac3df102e008b0e27988598881d920a9e64f5615cd"),
        ("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4",
         "f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d"
         "39f23369a9d9bacfa530e26304231461b2eb05e2c39be9fcda6c19078c6a9d1b"),
    ):
        vector(CBC, unhex(key), message, unhex(ciphertext), iv)
    for size in (0, 15, 17):
        call(CBC, iv, bytes(size), size, iv, status=0)
        call(CBC + 1, iv, bytes(size), size, iv, status=0)

    # RFC 3394 section 4 and RFC 5649 section 6.
    data = unhex("00112233445566778899aabbccddeeff000102030405060708090a0b0c0d0e0f")
    for size, length, expected in (
        (16, 16, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5"),
        (24, 16, "96778b25ae6ca435f92b5b97c050aed2468ab8a17ad84e5d"),
        (32, 16, "64e8c3f9ce0f5ba263e9777905818a2a93c8191e7d6e8ae7"),
        (24, 24, "031d33264e15d33268f24ec260743edce1c6c7ddee725a936ba814915c6762d2"),
        (32, 24, "a8f9bc1612c68b3ff6e6f4fbe30e71e4769c8b80a32cb8958cd5d17d6b254da1"),
        (32, 32, "28c9f404c4b810f4cbccb35cfb87f8263f5786e2d80ed326cbc7f0e71a99f43bfb988b9b7a02dd21"),
    ):
        vector(KW, bytes(range(size)), data[:length], unhex(expected))
    kek = unhex("5840df6e29b02af1ab493b705bf16ea1ae8338f4dcc176a8")
    vector(KWP, kek, unhex("c37b7e6492584340bed12207808941155068f738"),
           unhex("138bdeaa9b8fa7fc61f97742e72248ee5ae6ae5360d1ae6a5f54f373fa543b6a"))
    vector(KWP, kek, unhex("466f7250617369"), unhex("afbeb0f07dfbf5419200f2ccb50bb24f"))
    # Test-only single AES blocks with invalid MLI (0, 9), nonzero padding, and wrong AIV prefix.
    for invalid in ("24c80f1d5aeb81e92960eeb88762136a", "016935017d0a9d5a45993b9acbe5a484",
                    "cf177fd662b82f6cedf3bcb00ec5f7cb", "0e90f42bf13e26a2eb998c70967dbf21"):
        call(KWP + 1, bytes(range(16)), unhex(invalid), 8, status=0, wipe=True)
    for length in (0, 8, 15, 17):
        call(KW, kek, bytes(length), length + 8, status=0)
        call(KW + 1, kek, bytes(length + 8), length, status=0)
    call(KWP, kek, b"", 0, status=0)
    call(KWP + 1, kek, bytes(15), 7, status=0)
    if c.sizeof(N) == 8:
        assert wrapped_size(2**57 - 8, 0) == 2**57 and wrapped_size(2**57, 0) == 0
        assert wrapped_size(2**32 - 1, 1) == 2**32 + 8 and wrapped_size(2**32, 1) == 0

    # IEEE 1619-2007 full blocks and ciphertext stealing. The first example
    # uses the first four full blocks of the 512-byte data unit.
    xts128 = unhex("2718281828459045235360287471352631415926535897932384626433832795")
    xts256 = unhex("2718281828459045235360287471352662497757247093699959574966967627"
                   "3141592653589793238462643383279502884197169399375105820974944592")
    vector(XTS, xts128, bytes(range(64)),
           unhex("27a7479befa1d476489f308cd4cfa6e2a96e4bbe3208ff25287dd3819616e89c"
                 "c78cf7f5e543445f8333d8fa7f56000005279fa5d8b5e4ad40e736ddb4d35412"), bytes(16))
    vector(XTS, xts256, bytes(range(17)), unhex("b5f737852b18e4cf31d7353ff220ca5e3a"), bytes(16))
    # Independent OpenSSL EVP reference case with a nonzero little-endian unit number.
    vector(XTS, unhex("fffefdfcfbfaf9f8f7f6f5f4f3f2f1f0bfbebdbcbbbab9b8b7b6b5b4b3b2b1b0"),
           bytes(range(34)), unhex("edbf9dace45d6f6a7306e64be5dd824b9dc31efeb418c373ce073b66755529982538"),
           unhex("9a785634120000000000000000000000"))
    for key in (xts128, xts256):
        for length in (*range(16, 48), *range(127, 161), 255, 256, 257, 513, 4097):
            plain = bytes(i % 251 for i in range(length))
            enc = call(XTS, key, plain, length, iv)
            buf = c.create_string_buffer(plain, length)
            for op, expected in ((XTS, enc), (XTS + 1, plain)):
                assert run(buf, length, key, len(key), iv, 16, None, 0, buf, length, op)
                assert buf.raw == expected, (op, length)
    for op in (XTS, XTS + 1):
        for key in (bytes(32), bytes(64), bytes(range(48))):
            call(op, key, bytes(16), 16, iv, status=0)
        call(op, xts128, bytes(15), 15, iv, status=0)
    too_long = c.create_string_buffer(2**24 + 1)
    assert not run(too_long, len(too_long), xts128, len(xts128), iv, 16, None, 0, too_long, len(too_long), XTS)
    assert too_long[0] == b"\0" and too_long[-1] == b"\0"

    # RFC 8452 Appendix C.1, C.2 and both counter-wrap examples in C.3.
    key = b"\x01" + bytes(15)
    nonce = b"\x03" + bytes(11)
    vector(GCM_SIV, key, b"", unhex("dc20e2d83f25705bb49e439eca56de25"), nonce)
    vector(GCM_SIV, key, b"\x01" + bytes(7), unhex("b5d839330ac7b786578782fff6013b815b287c22493a364c"), nonce)
    vector(GCM_SIV, unhex("36864200e0eaf5284d884a0e77d31646"), unhex("7a806c"),
           unhex("af60eb711bd85bc1e4d3e0a462e074eea428a8"), unhex("bae8e37fc83441b16034566b"), unhex("46bb91c3c5"))
    vector(GCM_SIV, key + bytes(16), b"\x03" + bytes(15) + b"\x04\0",
           unhex("462401724b5ce6588d5a54aae5375513a075cfcdf5042112aa29685c912fc2056543"),
           nonce, b"\x01" + bytes(15) + b"\x02" + bytes(3))
    vector(GCM_SIV, bytes(32), bytes(16) + unhex("4db923dc793ee6497c76dcc03a98e108"),
           unhex("f3f80f2cf0cb2dd9c5984fcda908456cc537703b5ba70324a6793a7bf218d3ea") + b"\xff" * 4 + bytes(12), bytes(12))
    vector(GCM_SIV, bytes(32), unhex("eb3640277c7ffd1303c7a542d02d3e4c") + bytes(8),
           unhex("18ce4f0b8cb4d0cac65fea8f79257b20888e53e72299e56d") + b"\xff" * 4 + bytes(12), bytes(12))
    call(GCM_SIV, bytes(24), b"", 16, nonce, status=0)
    call(GCM_SIV + 1, key, bytes(15), 0, nonce, status=0)
    for size in (255, 256, 257, 513, 4096):
        plain = bytes(i % 251 for i in range(size))
        sealed = call(GCM_SIV, key, plain, size + 16, nonce, plain[:129])
        assert call(GCM_SIV + 1, key, sealed, size, nonce, plain[:129]) == plain
        call(GCM_SIV + 1, key, sealed, size, nonce, plain[:128], 0)
    print("AES-CBC, KW, KWP, XTS and GCM-SIV standards and failure cases passed")


if __name__ == "__main__":
    if "--primitives-only" in sys.argv:
        sys.argv.remove("--primitives-only")
        run_checks([("aes_modes", check_primitives)])
    else:
        run_checks([(("aes_modes", "aes_modes_api"), check)])
