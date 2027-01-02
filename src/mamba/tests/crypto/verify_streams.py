"""Native streaming hashes, authenticated segments and optional Node/OpenSSL interoperability."""

import ctypes as c
import hashlib
import hmac
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from verify import HERE, I, N, P, run_checks


def check_hashes(lib):
    run = lib.run_stream_hash
    run.argtypes = [P, N, P, N, I, I]
    run.restype = I
    file_stream = lib.run_file_stream
    file_stream.argtypes = [P, N]
    file_stream.restype = I

    def digest(op, source, size, file=False):
        out = c.create_string_buffer(size)
        status = run(out, size, source, len(source), op, file)
        assert status == 0, (op, len(source), size, file, status)
        return out.raw

    names = ("sha224", "sha256", "sha384", "sha512", "sha512_224", "sha512_256",
             "sha3_224", "sha3_256", "sha3_384", "sha3_512", "shake_128", "shake_256")
    with tempfile.TemporaryDirectory() as tmp:
        filename = str(Path(tmp, "missing.bin")).encode()
        assert run(None, 0, filename, len(filename), 1, 1) == 4
        for data in (b"", b"abc", bytes(range(256)) * 512 + b"tail"):
            path = Path(tmp, f"哈希-{len(data)}.bin")
            filename = str(path).encode()
            path.write_bytes(data)
            assert file_stream(filename, len(filename)) == 0
            assert Path(str(path) + ".recovered").read_bytes() == data
            expected = {}
            for op, name in enumerate(names):
                state = hashlib.new(name, data)
                expected[op] = state.digest(179) if name.startswith("shake") else state.digest()
            for op, name in enumerate(("sha256", "sha384", "sha512"), 12):
                expected[op] = hmac.digest(b"stream test", data, name)
            for op, algorithm in enumerate((hashlib.blake2b, hashlib.blake2s), 15):
                expected[op] = algorithm(data).digest()
                assert digest(op, data, 17) == algorithm(data, digest_size=17).digest()
            if not data:
                expected[17] = bytes.fromhex("af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262")
                assert digest(17, data, 9) == expected[17][:9]
            if data == b"abc":
                expected[18] = bytes.fromhex("66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0")
            for op, value in expected.items():
                assert digest(op, data, len(value)) == value, (op, len(data))
                if op in (1, 7, 11, 12, 15, 16, 17):
                    assert digest(op, filename, len(value), file=True) == value, (op, path)
    print("Streaming SHA-2, SHA-3, SHAKE, HMAC, BLAKE2, BLAKE3, SM3 and file hashes passed")


def flipped(value, index):
    return value[:index] + bytes([value[index] ^ 1]) + value[index + 1:]


def check_segments(lib, references):
    run = lib.run_stream
    run.argtypes = [P, N, P, P, N, P, N, P, N, I]
    run.restype = I

    def transfer(op, key, data, aad, expected=0):
        capacity = len(data) + 4096
        out = c.create_string_buffer(capacity)
        written = N()
        status = run(out, capacity, c.byref(written), data, len(data), key, len(key), aad, len(aad), op)
        assert status == expected, (op, len(key), len(data), status, expected)
        return out.raw[:written.value]

    # Independent Node/OpenSSL fixtures. Plaintext "stream", associated data "header".
    for op, key_size, encoded in (
        (0, 16, "182122232425262728292a2b2c2d2e2f30313233343536372bbe642ddc1909ca95514c7ee46c738289f9d8e7f997"),
        (0, 32, "282122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f4041424344454647"
                "59a66ee3076999a296db70aa39d1d3e39021c99eccf1"),
        (2, 32, "202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f"
                "dd30939357b6bf6bcb4436fc62b22a1f73a92c6967d5"),
    ):
        key = bytes(range(key_size))
        assert transfer(op + 1, key, bytes.fromhex(encoded), b"header") == b"stream"
        header = key_size + 8 if op == 0 else 32
        first = 4096 - header - 16 if op == 0 else 65536
        block = 4080 if op == 0 else 65536
        aad = b"file\x00label"
        for size in (0, 1, first - 1, first, first + 1, first + block, first + block * 2 + 7):
            data = (bytes(range(256)) * (size // 256 + 1))[:size]
            packet = transfer(op, key, data, aad)
            count = 1 + (max(0, size - first) + block - 1) // block
            assert len(packet) == header + size + 16 * count
            assert transfer(op + 1, key, packet, aad) == data
            if size in (0, first, first + block * 2 + 7):
                references.append([key_size, op, 0, packet.hex(), size])
            if size == first:
                assert not transfer(op + 1, key, packet + b"x", aad, 2)
        assert packet != transfer(op, key, data, aad)
        assert not transfer(op, key[:-1], data, aad, 3)
        assert not transfer(op + 1, key[:-1], packet, aad, 3)
        assert not transfer(op + 1, flipped(key, 0), packet, aad, 2)
        assert not transfer(op + 1, key, packet, aad + b"x", 2)
        start = header + first + 16
        stride = block + 16
        for n in (0, header - 1, header, header + 15, start - 1, start):
            assert not transfer(op + 1, key, packet[:n], aad, 2)
        for index in (0, 1, header - 1, header, start - 1):
            assert not transfer(op + 1, key, flipped(packet, index), aad, 2)
        # A failed segment writes nothing. Earlier authenticated segments can remain.
        for candidate in (flipped(packet, start), packet[:start + 1], packet[:start + stride],
                          packet[:start] + packet[start + stride:start + 2 * stride] +
                          packet[start:start + stride] + packet[start + 2 * stride:]):
            assert transfer(op + 1, key, candidate, aad, 2) == data[:first]
        for candidate in (packet[:-1], packet + b"x", flipped(packet, len(packet) - 1)):
            assert transfer(op + 1, key, candidate, aad, 2) == data[:-7]
    assert lib.run_stream_errors() == 0
    print("AES-GCM and ChaCha20-Poly1305 stream vectors, short I/O, order, EOF and failures passed")


def check_hybrid(lib, references):
    run = lib.run_hybrid_stream
    run.argtypes = [I, I, P, N]
    run.restype = I
    for kem, prefix in ((512, 768), (768, 1088), (1024, 1568)):
        for algorithm in (0, 1):
            size = 65537
            overhead = 40 + 17 * 16 if algorithm == 0 else 32 + 2 * 16
            out = c.create_string_buffer(prefix + size + overhead)
            status = run(kem, algorithm, out, len(out))
            assert status == 0, (kem, algorithm, status)
            references.append([32, algorithm * 2, kem, out.raw.hex(), size])
    print("ML-KEM-512/768/1024 streams with both ciphers and recipient failures passed")


def check_streams(lib):
    references = []
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    check_hashes(lib)
    assert lib[heap + "remaining"]() == live
    check_segments(lib, references)
    assert lib[heap + "remaining"]() == live
    check_hybrid(lib, references)
    assert lib[heap + "remaining"]() == live
    assert lib[heap + "dirty_bytes"]() == 0
    if shutil.which("node"):
        subprocess.run(["node", HERE / "stream_oracle.cjs"], input=json.dumps(references).encode(), check=True)
    else:
        print("Node unavailable, skipped optional live OpenSSL comparison")


if __name__ == "__main__":
    run_checks([(("streams", "cryptography_heap"), check_streams)])
