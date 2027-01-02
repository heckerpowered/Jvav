"""BLAKE2 and BLAKE3 primitives and application API. Run with the Mamba compiler path."""

import ctypes as c
import hashlib

from verify import I, N, P, run_checks


def check_blake2(lib):
    run = lib.run_blake2
    run.argtypes = [P, N, P, N, P, N, N, I]
    run.restype = I
    # RFC 7693 appendices A and B.
    vectors = (
        (hashlib.blake2b, "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
                           "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923"),
        (hashlib.blake2s, "508c5e8c327c14e2e1a72ba34eeb452f37458b209ed63a294d999b4c86675982"),
    )
    for variant, (algorithm, abc) in enumerate(vectors):
        size = algorithm.MAX_DIGEST_SIZE
        block = algorithm().block_size
        out = c.create_string_buffer(size)
        assert run(out, size, b"abc", 3, None, 0, 0, variant)
        assert out.raw.hex() == abc
        for n in (0, 1, block - 1, block, block + 1, block * 2, 1024, 4097):
            data = bytes(i % 251 for i in range(n))
            for nk in (0, 1, size - 1, size):
                key = bytes(range(nk))
                op = variant + (2 if nk else 0)
                for length in (range(1, size + 1) if n == block else (1, 17, size - 1, size)):
                    expected = algorithm(data, digest_size=length, key=key).digest()
                    for step in (0, 1, block - 1, block, block + 1, 997):
                        dst = c.create_string_buffer(b"!" * (length + 1), length + 1)
                        assert run(dst, length, data, n, key, nk, step, op)
                        assert dst.raw == expected + b"!", (algorithm.__name__, n, nk, length, step, dst.raw.hex())
        for length, nk in ((0, 0), (size + 1, 0), (size, 0), (size, size + 1), (0, size), (size + 1, size)):
            dst = c.create_string_buffer(b"!" * (size + 1), size + 1)
            op = variant if nk == 0 and length != size else variant + 2
            assert not run(dst, length, b"abc", 3, bytes(nk), nk, 0, op)
            assert dst.raw == b"!" * (size + 1)
    print("BLAKE2b and BLAKE2s RFC 7693, hashlib, keyed, incremental and invalid lengths passed")


# https://github.com/BLAKE3-team/BLAKE3/blob/master/test_vectors/test_vectors.json
# Each value is SHA-256 of the three decoded 131-byte outputs in file order
# (hash, keyed_hash, derive_key). This keeps all official cases in a small offline fixture.
BLAKE3_VECTORS = {
    0: "ec987184139dba8cef174792c93a11aed741412732f78c1d63b454f0c44f3adf",
    1: "6411d8b53a27f86edf2d147b23669ecfb784433417b77e9d05863dd545cfab6b",
    2: "9717e587e97226f56b9383d169018df4fad9aceecf49863a734a25ac5da6b956",
    3: "0a0d9dd5de775621517052a6f3a6195c19c36a699bc0b0ff3a4b2c2940d0b368",
    4: "e305fc1c0ea99cd1f8222cb1b93aea358b69434d35686c10011d901551b529f5",
    5: "39817143add395e57bb5927a840eea9ae05443e9a4aa679318201f4aa4bfa1e1",
    6: "410a040ec28b85a9c71ca8881e8116490dce4c58201d284de85422137f6e41be",
    7: "d61ceba132e1af87d7fb7897a93f95426eb6850a1721b3a076db19d66293ba74",
    8: "6086201468560d37b8fb885b35050e1cc6ea4f12e2665f2f3829ea944c96fefc",
    63: "811f8991adf1f434e12ed736defde237a7d06cb9596b6aabd49651f083792a1d",
    64: "fa0a7474d40a880c9dcbdb7cb107bb799b25c328cb89768aba1843371fe20e8d",
    65: "80e5c58fad7d2f8a08d4713a03910356bb5c7727183af80ebdef98782867593e",
    127: "48dfa0da83d41bb08b3edc4d079c03ab1be0299cb5939d86af1680476290457d",
    128: "29657fa10b8cabdf0f40039265b1a43aa6e7a7fa7bcab48880bd08491daa7367",
    129: "12bf2aeb8ba4db08f27df9634629f48ab49d8bebde08d420cf3aedf992b5a2ba",
    1023: "5cdaf35f84b3f2ce697485e1f2c56c19c96cbd52bb48f699d47bf08350d14e23",
    1024: "d5bb125263f74c75a25638f4cd17a09c7589229cfe4f5a8da551114a0edabed2",
    1025: "5b13b1651eb41567bb204c177870de959c7460ffc151eea43e7d9eda85e3b483",
    2048: "25aa0f0d0022e94453916370b6410462839f4f79f477dbf720ed1c82f97491e0",
    2049: "1dad22891f0f98f4c8f253c2c19d0eb2b9fcc1f94784c82c86a04efa24230e46",
    3072: "df0d7be5914b4f5dcd9c87126ace98594e0406d5bcf2f692ed615391e264740d",
    3073: "d8057a8a744fab49f6797d709227e4c343ee2a4b38d9387e1c5895b9cf294f0d",
    4096: "7f7d928a1eafee9b3e3ad390f489fafa666786a00461c33746855c52afbebaac",
    4097: "0368ddbb569b19c1c2407afa307d63dbd512d29328e3060d6c94d8eaf86a0a48",
    5120: "f53429728fc5e51a24282c54e1378c4e451a79de219d2337b901334d6b06f1a8",
    5121: "a15532c63c308f7c412d4b4c09dbb682502a6a105c5ff06d19d62ed7d0bfa309",
    6144: "4c64c69fe8ea409f97aa4f58167979976a4410a01b9ec30d4092ee1294775b63",
    6145: "906639d31d9882060d4d2d22a8171bbf69f59f54b425ec9c7c2a4c8ca736165d",
    7168: "1d4f8846f7bc08d10491f98e0885f5064ca58d802050d265da602452e18cdd2b",
    7169: "2afa5186b51853ba1c048b24eae1dd2a693d5077006f1c425065ef72a4e4048b",
    8192: "e459747612c865814fe14c5468db656dde0def4f75bef5a739507767dbece67d",
    8193: "784b6c3d36b6e9e6b68003d2a9a26b8c04fcca83ffa75a0ef57d482575805f89",
    16384: "60eb118915258ddd7d536d21368af1bc6b1bdaa21fafcb605d61f7e0e2c7965a",
    31744: "8e9eebc7d2f6dd1ac2added69ec40f0cd26b41ad2d2344b013c3acc54ee2e8a0",
    102400: "0448d073be68e5ecb0fe7a7db5df8c03f86f16a20f4e3fa7876b5d629e4968ca",
}


def check_blake3(lib):
    run = lib.run_blake3
    run.argtypes = [P, N, P, N, P, N, I, N, c.c_uint64]
    run.restype = I
    keys = (b"", b"whats the Elvish word for friend", b"BLAKE3 2019-12-27 16:29:52 test vectors context")
    for n, expected in BLAKE3_VECTORS.items():
        data = bytes(i % 251 for i in range(n))
        outputs = []
        for mode, key in enumerate(keys):
            def digest(length, step=0, offset=0):
                dst = c.create_string_buffer(b"!" * (length + 1), length + 1)
                assert run(dst, length, data, n, key, len(key), mode, step, offset)
                assert dst.raw[-1:] == b"!"
                return dst.raw[:-1]

            output = digest(131)
            outputs.append(output)
            assert digest(32) == output[:32], (mode, n)
            assert digest(0) == b""
            for step in (1, 63, 64, 65, 1023, 1024, 1025, 4096):
                assert digest(131, step) == output, (mode, n, step)
            for offset in (1, 63, 64, 65, 128, 131):
                assert digest(131 - offset, 127, offset) == output[offset:], (mode, n, offset)
        actual = hashlib.sha256(b"".join(outputs)).hexdigest()
        assert actual == expected, (n, actual, expected)
    for size in (0, 31, 33):
        dst = c.create_string_buffer(b"!" * 32, 32)
        assert not run(dst, 32, b"", 0, bytes(size), size, 1, 0, 0)
        assert dst.raw == b"!" * 32
    print("BLAKE3 official hash, keyed, derive_key, incremental, XOF, seek and invalid key vectors passed")


def check_api(lib):
    for algorithm in ("blake2", "blake3"):
        result = lib[f"run_{algorithm}_api"]()
        assert result == 0, (algorithm, result)
    print("BLAKE2 and BLAKE3 high-level snapshots, resets, key ownership and errors passed")


if __name__ == "__main__":
    run_checks([("blake", check_blake2), ("blake3_vectors", check_blake3), ("blake_api", check_api)])
