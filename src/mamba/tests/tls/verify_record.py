"""RFC 8448 section 3 and TLS record/fragment invariants."""

import ctypes as c
import hashlib
import hmac
import json
from pathlib import Path


def trace():
    path = Path(__file__).resolve().parents[1] / 'crypto' / 'rfc8448.json'
    return {k: bytes.fromhex(v) for k, v in json.loads(path.read_text()).items()}


def check(lib):
    ptr, size = c.c_void_p, c.c_size_t
    lib.record_run.argtypes = [ptr, size, c.c_uint16, ptr, size, c.c_uint64, c.c_uint8, ptr, size, size, c.c_int]
    lib.fragment_run.argtypes = [ptr, size, size, ptr, size]

    def run(data, kind=0, key=bytes(32), seq=0, suite=0x1301, padding=0, cap=16645, update=False, error=None):
        dst = c.create_string_buffer(b'\x5a' * cap, cap)
        result = lib.record_run(dst, cap, suite, key, len(key), seq, kind, data, len(data), padding, update)
        if error is not None:
            assert result == error and dst.raw == b'\x5a' * cap, (result, error, kind, suite)
        elif kind:
            assert result > 0, result
            return dst.raw[:result]
        elif suite == 0:
            return result
        else:
            assert result > 0, (result, suite)
            return result >> 16, dst.raw[:result & 0xffff]

    def digest(data):
        return hashlib.sha256(data).digest()

    def expand(key, label, transcript):
        label = b'tls13 ' + label
        info = b'\x00\x20' + bytes([len(label)]) + label + b'\x20' + digest(transcript)
        return hmac.digest(key, info + b'\x01', 'sha256')

    records = trace()
    for role in ('client_hello', 'server_hello'):
        record = records[role]
        assert run(record, suite=0)
        assert run(record[5:], 22, suite=0) == b'\x16\x03\x03' + record[3:]
    assert not run(b'\x16\x03\x03\x00\x00', suite=0)
    assert run(b'\x14\x03\x03\x00\x01\x01', suite=0)
    assert not run(b'\x14\x03\x03\x00\x01\x02', suite=0)
    assert not run(records['server_handshake'], suite=0)

    def compare(name, key, sequence, kind):
        ciphertext = records[name]
        typ, plain = run(ciphertext, key=key, seq=sequence)
        assert typ == kind
        assert run(plain, typ, key, sequence) == ciphertext
        return plain

    transcript = records['client_hello'][5:] + records['server_hello'][5:]
    handshake = bytes.fromhex('1dc826e93606aa6fdc0aadc12f741b01046aa6b99f691ed221a9f0ca043fbeac')
    server = expand(handshake, b's hs traffic', transcript)
    client = expand(handshake, b'c hs traffic', transcript)
    assert server.hex() == 'b67b7d690cc16c4e75e54213cb2d37b4e9c912bcded9105d42befd59d391ad38'
    flight = compare('server_handshake', server, 0, 22)
    transcript += flight
    assert compare('client_finished', client, 0, 22)[:4] == b'\x14\x00\x00\x20'
    main = hmac.digest(expand(handshake, b'derived', b''), bytes(32), 'sha256')
    for name, seq in (('client', 0), ('server', 1)):
        key = expand(main, name[:1].encode() + b' ap traffic', transcript)
        if seq:
            assert compare('ticket', key, 0, 22)[:4] == b'\x04\x00\x00\xc9'
        assert compare(name + '_data', key, seq, 23) == bytes(range(50))
        assert compare(name + '_close', key, seq + 1, 21) == b'\x01\x00'
    print('RFC 8448 plaintext and seven byte-exact protected records passed')

    for suite in range(0x1301, 0x1306):
        key = bytes(range(48 if suite == 0x1302 else 32))
        for plain, kind, padding in [(b'xyz', 23, 17), (b'', 23, 0), (b'\x01\x00', 21, 1), (bytes(16384), 22, 0)]:
            sealed = run(plain, kind, key, 7, suite, padding)
            assert run(sealed, 0, key, 7, suite, cap=len(plain)) == (kind, plain)
            run(sealed, 0, key, 6, suite, error=-10)
            run(sealed[:-1] + bytes([sealed[-1] ^ 1]), 0, key, 7, suite, error=-10)
        updated = run(b'xyz', 23, key, 7, suite, update=True)
        assert run(updated, 0, key, 0, suite, update=True) == (23, b'xyz')
        run(updated, 0, key, 0, suite, error=-10)
        run(updated, 0, key, 0, suite, update=True, cap=2, error=-7)
    run(b'x', kind=23, cap=1, error=0)
    run(b'x', kind=23, padding=16384, error=0)
    run(b'', kind=22, error=0)
    run(b'\x01', kind=21, error=0)
    run(b'\x01', kind=20, error=0)
    run(b'x', kind=23, seq=1 << 20, error=0)
    run(b'x', kind=23, seq=(1 << 64) - 1, error=0)
    run(b'x', kind=23, key=bytes(48), error=-1)
    run(b'\x17\x03\x03\x41\x01' + bytes(16641), error=-11)
    run(b'\x16\x03\x03\x00\x01\x00', error=-12)
    run(b'\x17\x03\x03\x00\x01\x00', error=-10)

    buffer = c.create_string_buffer(len(flight))

    def fragment(data, used=0):
        return lib.fragment_run(buffer, len(buffer), used, data, len(data))

    offset = 0
    kinds = []
    while offset < len(flight):
        size = fragment(flight[offset:])
        assert size > 0 and buffer.raw[:size] == flight[offset:offset + size]
        kinds.append(flight[offset])
        offset += size
    assert kinds == [8, 11, 15, 20]
    final = flight[-36:]
    for split in range(1, len(final)):
        assert fragment(final[:split]) == 0
        assert fragment(final[split:], split) == len(final) - split
        assert buffer.raw[:len(final)] == final
    assert fragment(final + final) == -2
    assert fragment(b'\x01\xff\xff\xff') == -1
    print('Five record suites, key rotation, padding, failure paths and handshake framing passed')
