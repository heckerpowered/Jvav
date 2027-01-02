"""PBKDF2 RFC 6070 and binary differential vectors. Pass a Mamba path and optional flags."""

import ctypes as c
import hashlib

from verify import I, N, P, run_checks


def check(lib):
    assert lib.run_password_kdf() == 0
    derive = lib.run_pbkdf2
    derive.argtypes = [P, N, P, N, P, N, c.c_uint32, I]
    derive.restype = I

    def compare(bits, password, salt, rounds, length, known=None):
        out = c.create_string_buffer(b'\xa5' * length, length)
        expected = bytes.fromhex(known) if known else hashlib.pbkdf2_hmac(
            'sha' + str(bits), password, salt, rounds, length)
        assert derive(out, length, password, len(password), salt, len(salt), rounds, bits)
        assert out.raw == expected, (bits, len(password), len(salt), rounds, length)

    compare(1, b"password", b"salt", 4096, 20, "4b007901b765489abead49d926f721d065a429c1")
    compare(1, b"passwordPASSWORDpassword", b"saltSALTsaltSALTsaltSALTsaltSALTsalt", 4096, 25,
            "3d2eec4fe41c849b80c8d83662c0e44a8b291a964cf2f07038")
    compare(1, b"pass\0word", b"sa\0lt", 4096, 16, "56fa6aa75548099dcc37d7f03425e0c3")
    for size in (16, 24, 32):
        compare(1, "互操作".encode() + b"-" * 96, bytes(range(size // 2)), 1000, size * 2 + 2)
    for bits, size in ((1, 20), (256, 32), (384, 48), (512, 64)):
        out = c.create_string_buffer(b'\xa5' * size, size)
        for length, rounds in ((size, 0), (0, 1)):
            assert not derive(out, length, None, 0, None, 0, rounds, bits)
            assert out.raw == b'\xa5' * size
        for n in (0, 1, 51, 52, 55, 56, 59, 60, 61, 63, 64, 65, 107, 108, 111, 112, 127, 128, 129, 255):
            compare(bits, bytes(range(n)), bytes(range(n)), 3, size + 3)
        for length in (1, size - 1, size, size * 2, 256 * size + 1):
            compare(bits, b'password', b'salt', 2, length)
    print('PBKDF2 SHA-1/256/384/512, RFC 6070, WinZip, partial and 257-block outputs passed')


if __name__ == '__main__':
    run_checks([('password_kdf', check)])
