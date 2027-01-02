"""Argon2id, PHC and JPE v1 vectors. Pass a Mamba path and optional compiler flags."""

import ctypes as c
import os
import shutil
import subprocess

from verify import I, N, P, run_checks


def openssl_argon2():
    executable = shutil.which(os.environ.get("OPENSSL", "openssl"))
    if executable:
        listing = subprocess.run([executable, "list", "-kdf-algorithms"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if listing.returncode == 0 and b"ARGON2ID" in listing.stdout.upper():
            return executable
    return None


def check_argon2(lib):
    derive = lib.run_argon2id
    word = c.c_uint32
    derive.argtypes = [P, N, P, N, P, N, word, word, word, P, N, P, N, P, N]
    derive.restype = I
    openssl = openssl_argon2()

    def compare(m, t, p, length, password, salt, secret=b"", ad=b"", known=None):
        out = c.create_string_buffer(length)
        workspace = (c.c_uint64 * (m * 128))()
        c.memset(workspace, 0xa5, c.sizeof(workspace))
        assert derive(out, length, password, len(password), salt, len(salt), m, t, p,
                      workspace, len(workspace), secret, len(secret), ad, len(ad))
        used = (m - m % (4 * p)) * 1024
        assert bytes(workspace) == bytes(used) + b"\xa5" * (m * 1024 - used), "workspace wipe"
        if known:
            assert out.raw.hex() == known, (m, t, p, length, out.raw.hex())
        if openssl:
            args = [openssl, "kdf", "-binary", "-keylen", str(length)]
            for name, value in (("hexpass", password.hex()), ("hexsalt", salt.hex()), ("memcost", m),
                                ("iter", t), ("lanes", p), ("hexsecret", secret.hex()), ("hexad", ad.hex())):
                if value or name == "hexpass":
                    args.extend(["-kdfopt", f"{name}:{value}"])
            expected = subprocess.check_output([*args, "ARGON2ID"])
            assert out.raw == expected, (m, t, p, length)

    # RFC 9106 section 5.3, then OpenSSL 4 EVP_KDF vectors. Include the first
    # multi-digest output, memory rounding and a second address block.
    compare(32, 3, 4, 32, b"\x01" * 32, b"\x02" * 16, b"\x03" * 8, b"\x04" * 12,
            "0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659")
    compare(8, 1, 1, 4, b"", b"12345678", known="d5943821")
    compare(37, 1, 2, 64, b"123456", b"12345678",
            known="98ef547c0efbd09dc3b7f352ee9c8665a16f2a95d28374763fcb20065005333f"
                  "3fe092e0af6340181038b0683ddbea068b7ed60f0fdb27da83845f6525ec2879")
    compare(64, 4, 2, 65, b"123456", b"12345678",
            known="f646eaff6edcf04c38c40ee11f4d08c445b8fdd5b83fc9a5a722d4512bc097a3"
                  "9290b76b2f0444a4f3c7d77270bda6243c0bac3f73b1908ad0109871f3a0b696e3")
    compare(3133, 2, 3, 129, b"password", b"1234567890123456",
            known="17452fb93bf55fa79dbda5ecd7773f55a99d9c005442f8e993208d079b56788d"
                  "55089f3e5b2a349da77f5f55cb7b4d93ee66ac79fc6d6b5d2c5a2ab25ec31d9e"
                  "c5510b6ec1b69a2a93ef77a11cfff5177c3cbbcbe66b8aa6db5b77329c48fc1b"
                  "c93e213cdd70af19f848875d6b77a402cd05f6c5bfddfde0747c310d015f9a2508")
    compare(1131, 6, 1, 87, bytes(range(256)), bytes(range(64)), b"secret", b"data",
            "20bf77f16326cdf48d0f3afafe2d6f21ec573fb14f396a0f84f5af2d8f8a321c"
            "f256328be18b3df31afc3fc1585ef97ece9ee4bdac11c8bcc260f23b53fcd0e8"
            "e337c0d73ebbbb10b9c4088179c6c4e25783b52a0da412")
    if openssl:
        for m, t, p in ((508, 1, 1), (512, 2, 1), (516, 3, 1), (2081, 2, 4), (129, 3, 16)):
            compare(m, t, p, 97, b"password\0test", bytes(range(16)))
        print("OpenSSL Argon2id differential vectors passed")
    else:
        print("OpenSSL Argon2id unavailable, using fixed vectors only")

    # Insufficient space, invalid cost and tag size must preserve both buffers.
    output = c.create_string_buffer(b"\xa5" * 32, 32)
    scratch = (c.c_uint64 * 1024)()
    c.memset(scratch, 0x5a, c.sizeof(scratch))
    for length, m, t, p, words in ((3, 8, 1, 1, 1024), (32, 8, 1, 1, 1023), (32, 7, 1, 1, 1024),
                                   (32, 8, 0, 1, 1024), (32, 8, 1, 0, 1024), (32, 8, 1, 2, 1024),
                                   (32, 0xffffffff, 1, 1, 1024), (32, 8, 1, 0x1000000, 1024)):
        assert not derive(output, length, None, 0, b"12345678", 8, m, t, p, scratch, words, None, 0, None, 0)
        assert output.raw == b"\xa5" * 32 and bytes(scratch) == b"\x5a" * 8192
    print("Argon2id RFC 9106, variable output, workspace clearing and invalid lengths passed")


def check_passwords(lib):
    check_argon2(lib)
    remaining = lib["std.memory.resource.remaining"]
    dirty = lib["std.memory.resource.dirty_bytes"]
    before = remaining()
    for name in ("defaults", "hashes", "packets", "failures"):
        status = lib["run_password_" + name]()
        assert status == 0, (name, status)
        assert remaining() == before and dirty() == 0, name

    bad_phc = lib.run_bad_phc
    bad_phc.argtypes = [P, N]
    bad_phc.restype = I
    good = b"$argon2id$v=19$m=32,t=3,p=4$AAECAwQFBgcICQoLDA0ODw$dza19Y2PZDivwbRbhvyji1WRcLqdTl2itMsQHesy47g"
    cases = [b"", b"x" * 257, good + b"$", good + b"=", good + b"\0", good + b"\n",
             good[:-1] + b"h", good[:-1] + b"!", good[:-1] + b"-", good[:28], good[:48],
             good.replace(b"ODw$", b"ODx$"), good.replace(b"ODw$", b"ODw==$"), good.replace(b"$", b""),
             good.replace(b"argon2id", b"argon2i"), good.replace(b"v=19", b"v=16"),
             good.replace(b"t=3,p=4", b"p=4,t=3"), good.replace(b"t=3", b"t=3,t=3"),
             good.replace(b"32", "三二".encode()), good.replace(b"ODw", "渐".encode())]
    for value in (b"", b"0", b"-1", b"31", b"032", b"+32", b"4294967328", b"262145", b"9" * 100):
        cases.append(good.replace(b"m=32", b"m=" + value))
    for value in (b"0", b"11", b"4294967299"):
        cases.append(good.replace(b"t=3", b"t=" + value))
    for value in (b"0", b"17", b"4294967300"):
        cases.append(good.replace(b"p=4", b"p=" + value))
    cases.append(good.replace(b"m=32,t=3", b"m=262144,t=4"))
    for text in cases:
        status = bad_phc(text, len(text))
        assert status == 0, (text, status)
        assert remaining() == before and dirty() == 0, text
    print(f"Password hashing, JPE v1, cleared inputs, random failures and {len(cases)} malformed PHC records passed")


if __name__ == "__main__":
    run_checks([(("argon2_vectors", "password_vectors", "cryptography_random", "cryptography_heap"), check_passwords)])
