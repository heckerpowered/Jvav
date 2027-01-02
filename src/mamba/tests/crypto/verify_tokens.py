"""Check std.cryptography random helpers and one-time passwords with public fixtures."""

import ctypes as c
import hmac

from verify import I, N, P, run_checks


def check_tokens(lib):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    for name in ("random", "failures", "window", "clock"):
        status = lib["run_tokens_" + name]()
        assert status == 0, (name, status)
        assert lib[heap + "remaining"]() == live, name
        assert lib[heap + "dirty_bytes"]() == 0, name

    run = lib.run_tokens_vector
    run.argtypes = [P, N, c.c_uint64, P, N, I, I]
    run.restype = I

    def check(key, factor, expected, algorithm=0, timed=False):
        status = run(key, len(key), factor, expected.encode("ascii"), len(expected), algorithm, timed)
        assert status == 0, (algorithm, factor, expected, status)

    # RFC 4226 Appendix D and RFC 6238 Appendices A and B.
    keys = [(b"1234567890" * 7)[:size] for size in (20, 32, 64)]
    for counter, code in enumerate(("755224", "287082", "359152", "969429", "338314",
                                    "254676", "287922", "162583", "399871", "520489")):
        check(keys[0], counter, code)
    for seconds, *codes in (
        (59, "94287082", "46119246", "90693936"),
        (1111111109, "07081804", "68084774", "25091201"),
        (1111111111, "14050471", "67062674", "99943326"),
        (1234567890, "89005924", "91819424", "93441116"),
        (2000000000, "69279037", "90698825", "38618901"),
        (20000000000, "65353130", "77737706", "47863826"),
    ):
        for algorithm, code in enumerate(codes):
            check(keys[algorithm], seconds, code, algorithm, timed=True)

    # Independently check the full counter range and both HMAC block boundaries.
    for algorithm, digest in enumerate(("sha1", "sha256", "sha512")):
        for size in (16, 64, 65, 128, 129):
            key = bytes(range(size))
            for counter in (0, 2**32 + 1, 2**63, 2**64 - 1):
                tag = hmac.digest(key, counter.to_bytes(8, "big"), digest)
                offset = tag[-1] & 15
                value = int.from_bytes(tag[offset:offset + 4], "big") & 0x7fffffff
                for digits in (6, 7, 8):
                    check(key, counter, str(value).zfill(digits)[-digits:], algorithm)
    assert lib[heap + "remaining"]() == live
    assert lib[heap + "dirty_bytes"]() == 0
    print("Secure random, HOTP and TOTP passed")


if __name__ == "__main__":
    run_checks([(("tokens", "tokens_clock", "cryptography_random", "cryptography_heap"), check_tokens)])
