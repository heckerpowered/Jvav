"""AEAD packet tests. Use --primitives-only for --no-simd and JVAV_TEST_LIBSODIUM for a local oracle."""

import ctypes as c
import ctypes.util
import os
import sys

from verify import I, P, run_checks
from verify_https import aead_function


def flipped(data, index):
    return data[:index] + bytes([data[index] ^ 1]) + data[index + 1:]


def xchacha_vector():
    # draft-irtf-cfrg-xchacha-03 section A.3.1.
    key = bytes(range(128, 160))
    nonce = bytes(range(64, 88))
    aad = bytes.fromhex("50515253c0c1c2c3c4c5c6c7")
    msg = (b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
           b"sunscreen would be it.")
    expected = bytes.fromhex(
        "bd6d179d3e83d43b9576579493c0e939572a1700252bfaccbed2902c21396cbb"
        "731c7f1b0b4aa6440bf3a82f4eda7e39ae64c6708c54c216cb96b72e1213b452"
        "2f8c9ba40db5d945b11b69b982c1bb9e3f3fac2bc369488f76b2383565d3fff9"
        "21f9664c97637da9768812f615c68b13b52ec0875924c1c7987947deafd8780acf49")
    return key, nonce, aad, msg, expected


def check_xchacha(lib):
    # draft-irtf-cfrg-xchacha-03 section 2.2.1.
    call = aead_function(lib)
    key = bytes(range(32))
    nonce = bytes.fromhex("000000090000004a0000000031415927")
    assert call(2, 32, key, nonce).hex() == "82413b4227b27bfed30e42508a877d73a0f9e4d58a74a853c12ec41326d3ecdc"
    call(2, 31, key, nonce, ok=False)
    call(2, 32, key[:-1], nonce, ok=False)
    call(2, 32, key, nonce[:-1], ok=False)
    key, nonce, aad, msg, expected = xchacha_vector()
    assert call(0, len(expected), key, nonce, aad, msg) == expected
    assert call(1, len(msg), key, nonce, aad, expected) == msg
    for bad_nonce in (nonce[:-1], nonce + b"x", bytes(12)):
        call(0, len(expected), key, bad_nonce, aad, msg, False)
        call(1, len(msg), key, bad_nonce, aad, expected, False)
    call(0, len(expected) - 1, key, nonce, aad, msg, False)
    call(1, len(msg) + 1, key, nonce, aad, expected, False)
    call(0, len(expected), key[:-1], nonce, aad, msg, False)
    call(1, len(msg), key[:-1], nonce, aad, expected, False)
    call(1, len(msg), key, nonce, aad + b"x", expected, False)
    for index in (0, len(msg), len(expected) - 1):
        call(1, len(msg), key, nonce, aad, flipped(expected, index), False)
    print("HChaCha20 and XChaCha20-Poly1305 vectors and output preservation passed")
    check_sodium(call)


def check_packets(call):
    key, nonce, aad, msg, expected = xchacha_vector()
    for mode in (40, 41):
        assert call(mode, len(expected) + 24, key, nonce, aad, msg) == nonce + expected

    # Independent fixtures from Python HMAC-SHA256 (RFC 5869) and OpenSSL 3.6 EVP.
    # Use the first eight bytes as info, then the next 24 as salt. Split OKM into
    # a key of the original width followed by a 12-byte nonce.
    salt = bytes(range(32, 56))
    for op, key, body in (
        (10, bytes(range(16)), "eb511b953705c594995acf432116c5845c6618ef22"),
        (20, bytes(range(32)), "627c2e3b446c5b4a4dbd4215f297dc2ca2514b92dd"),
    ):
        marker = b"JvavAE\x01" + bytes([op // 10])
        expected = marker + salt + bytes.fromhex(body)
        assert call(op, len(expected), key, salt, b"header", b"Hello") == expected
        assert call(op + 2, 5, key, b"", b"header", expected) == b"Hello"

        # A legacy explicit nonce can begin with all eight marker bytes.
        iv = marker + b"test"
        payload = bytes(range(64))
        packet = call(op + 1, len(payload) + 28, key, iv, b"legacy", payload)
        assert packet.startswith(iv)
        assert call(op + 2, len(payload), key, b"", b"legacy", packet) == payload

    for op, nk, nn, prefix in ((10, 16, 12, 32), (20, 32, 12, 32), (30, 16, 12, 12),
                              (30, 32, 12, 12), (40, 32, 24, 24)):
        key = bytes(range(nk))
        coins = salt[:12] if op == 30 else salt
        aad = b"test\x00header"
        msg = bytes(range(128)) + b"tail"
        packet_size = len(msg) + prefix + 16
        packet = call(op, packet_size, key, coins, aad, msg)
        assert call(op + 2, len(msg), key, b"", aad, packet) == msg
        assert call(op, packet_size, key, flipped(coins, 0), aad, msg) != packet
        blank = call(op, prefix + 16, key, flipped(coins, 1))
        assert call(op + 2, 0, key, src=blank) == b""
        call(op, packet_size, key[:-1], coins, aad, msg, False)
        call(op + 1, len(msg) + nn + 16, key, bytes(nn - 1), aad, msg, False)
        call(op + 2, 0, key, src=bytes(nn + 15), ok=False)
        call(op + 2, len(msg), key, b"", aad + b"x", packet, False)
        call(op + 2, len(msg), flipped(key, 0), b"", aad, packet, False)
        for index in (0, 6, 7, 8, prefix - 1, prefix, len(packet) - 1):
            call(op + 2, len(msg), key, b"", aad, flipped(packet, index), False)
    print("AEAD automatic and explicit packets, legacy nonce collisions and failure handling passed")


def check_sodium(call):
    library = os.getenv("JVAV_TEST_LIBSODIUM") or c.util.find_library("sodium")
    if not library:
        print("libsodium unavailable, skipped optional XChaCha20-Poly1305 comparison")
        return
    sodium = c.CDLL(library)
    assert sodium.sodium_init() >= 0
    encrypt = sodium.crypto_aead_xchacha20poly1305_ietf_encrypt
    encrypt.argtypes = [P, P, P, c.c_ulonglong, P, c.c_ulonglong, P, P, P]
    encrypt.restype = I
    for size in (0, 1, 15, 16, 17, 63, 64, 65, 511, 512, 513, 1023, 1024, 1025, 2560, 8193):
        key = bytes(range(32))
        nonce = size.to_bytes(8, "little") + bytes(range(16))
        msg = (bytes(range(256)) * (size // 256 + 1))[:size]
        aad = bytes(range(size % 33))
        out = c.create_string_buffer(size + 16)
        length = c.c_ulonglong()
        assert encrypt(out, c.byref(length), msg, size, aad, len(aad), None, nonce, key) == 0
        assert length.value == size + 16
        assert call(0, size + 16, key, nonce, aad, msg) == out.raw
        assert call(1, size, key, nonce, aad, out.raw) == msg
    print("XChaCha20-Poly1305 libsodium comparison passed")


def check(lib):
    live = lib["std.memory.resource.remaining"]()
    status = lib.run_packet_errors()
    assert status == 0, status
    check_packets(aead_function(lib))
    assert lib["std.memory.resource.remaining"]() == live
    assert lib["std.memory.resource.dirty_bytes"]() == 0
    print("AEAD shared-key clearing, entropy failures and secret cleanup passed")


if __name__ == "__main__":
    checks = [("xchacha", check_xchacha)]
    if "--primitives-only" in sys.argv:
        sys.argv.remove("--primitives-only")
    else:
        checks.append((("aead_packets", "cryptography_random", "cryptography_heap"), check))
    run_checks(checks)
