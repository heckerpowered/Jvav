"""DNS wire examples and a fragmented, loopback-only TCP exchange."""

import ctypes as c
import socket
import struct
from concurrent.futures import ThreadPoolExecutor


def check(lib):
    P, N, U = c.c_void_p, c.c_size_t, c.c_uint16
    run = lib.dns_run
    run.argtypes = [P, N, P, N, P, N, U, U, P]
    lib.dns_tcp_run.argtypes = [c.c_int, P, N, P, N, P, N]
    lib.dns_random_run.argtypes = [P, N, P, N]
    lib.dns_udp_run.argtypes = [c.c_int, P, N, P, N, c.c_int, c.c_int]
    name = b'www.example.com'
    encoded = b'\x03www\x07example\x03com\x00'
    ttl = c.c_uint32()
    buf = c.create_string_buffer(512)

    def query(host, typ):
        n = run(buf, len(buf), None, 0, host, len(host), 0x1234, typ, c.byref(ttl))
        return buf.raw[:n]

    q = query(name, 1)
    assert q == bytes.fromhex('123401000001000000000000') + encoded + b'\0\1\0\1'
    for bad in [b'', b'.test', b'a..org', b'bad-', b'ab\0c', b'a' * 64, b'a.' * 127 + b'b']:
        assert not query(bad, 1)
    assert not query(name, 15)

    def rr(owner, kind, timeout, data):
        return owner + struct.pack('!HHIH', kind, 1, timeout, len(data)) + data

    def response(records, kind=1, flags=0x8180):
        header = struct.pack('!HHHHHH', 0x1234, flags, 1, len(records), 0, 0)
        return header + query(name, kind)[12:] + b''.join(records)

    def decode(packet, kind=1, cap=128):
        out = c.create_string_buffer(b'\xa5' * cap, cap)
        n = run(out, cap, packet, len(packet), name.upper(), len(name), 0x1234, kind, c.byref(ttl))
        if n < 0:
            assert out.raw == b'\xa5' * cap
            return n
        return out.raw[:n * (4 if kind == 1 else 16)], ttl.value

    owner = b'\xc0\x0c'
    alias = b'\x03cdn\xc0\x10'
    addr = b'\xc0\0\x02\1'
    records = [rr(alias, 1, 45, addr), rr(owner, 5, 20, alias), rr(alias, 1, 60, addr)]
    packet = response(records)
    assert decode(packet) == (addr * 2, 20)
    assert decode(packet, cap=4) == -4
    assert decode(packet[:-1]) == -1
    assert decode(packet + b'\0') == -1
    assert decode(b'\x11' + packet[1:]) == -2
    assert decode(response([], flags=0x8380)) == -3
    assert decode(response([], flags=0x8183)) == -13
    assert decode(response([rr(alias, 1, 90, addr)])) == -6
    assert decode(response([rr(owner, 5, 90, owner)])) == -5
    assert decode(response([rr(owner, 1, 3, addr * 2)])) == -1
    assert decode(response([rr(b'\xc0\x21', 1, 3, addr)])) == -1
    assert decode(response([rr(b'\xff\xff', 1, 3, addr)])) == -1
    ipv6 = bytes.fromhex('20010db8000000000000000000000001')
    assert decode(response([rr(owner, 28, 180, ipv6)], 28), 28) == (ipv6, 180)

    for kind, width in [(1, 4), (28, 16)]:
        for count in (1, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129):
            packed = [bytes([i + 1]) * width for i in range(count)]
            size = width * count
            answers = [rr(owner, kind, 256 - i, data) for i, data in enumerate(packed)]
            address_packet = response(answers, kind)
            assert decode(address_packet, kind, size) == (b''.join(packed), 257 - count)
            assert decode(address_packet, kind, size - 1) == -4
            assert decode(address_packet + b'\0', kind, size) == -1
            aliases = [rr(alias, kind, 90, data) for data in packed]
            aliases.append(rr(owner, 5, 30, alias))
            assert decode(response(aliases, kind), kind, size) == (b''.join(packed), 30)

    random_question = lib.dns_random_run(buf, len(buf), name, len(name))
    assert random_question >> 16 == len(q)
    assert buf.raw[:2] == (random_question & 65535).to_bytes(2, 'big') and buf.raw[2:len(q)] == q[2:]

    def datagram(result, expected, capacity=512, family=socket.AF_INET):
        address = '127.0.0.1' if family == socket.AF_INET else '::1'

        def reply(sock):
            request, source = sock.recvfrom(1024)
            assert request == q
            if result is not None:
                sock.sendto(result, source)

        out = c.create_string_buffer(b'\x5a' * capacity, capacity)
        with socket.socket(family, socket.SOCK_DGRAM) as sock, ThreadPoolExecutor(max_workers=1) as pool:
            sock.bind((address, 0))
            sock.settimeout(3)
            responder = pool.submit(reply, sock)
            size = lib.dns_udp_run(sock.getsockname()[1], out, capacity, q, len(q), 1000 if result is not None else 50, family == socket.AF_INET6)
            responder.result()
            assert size == expected, (size, expected)
            if size > 0:
                assert out.raw[:size] == result
            else:
                assert out.raw == b'\x5a' * capacity

    datagram(packet, len(packet))
    if socket.has_ipv6:
        datagram(packet, len(packet), family=socket.AF_INET6)
    datagram(None, -5)
    datagram(packet, -4, capacity=12)
    datagram(packet[:11], -6)
    datagram(b'\0' + packet[1:], -2)
    datagram(response([], flags=0x8380), -3)
    datagram(packet + bytes(513), -3)
    assert lib.dns_udp_run(0, buf, 512, q, len(q), 100, 0) == -7
    assert lib.dns_udp_run(53, buf, 512, q, len(q), 0, 0) == -7

    def serve(sock):
        stream, _ = sock.accept()
        with stream:
            stream.settimeout(5)
            with stream.makefile('rb') as reader:
                assert reader.read(2) == len(q).to_bytes(2, 'big')
                assert reader.read(len(q)) == q
                stream.sendall(b'\x00')
                stream.sendall(bytes([len(packet)]) + packet[:11])
                stream.sendall(packet[11:])

    def tcp(family, address, packed):
        with socket.socket(family) as sock, ThreadPoolExecutor(max_workers=1) as pool:
            sock.bind((address, 0))
            sock.settimeout(5)
            sock.listen(1)
            server = pool.submit(serve, sock)
            size = lib.dns_tcp_run(sock.getsockname()[1], buf, len(buf), q, len(q), packed, len(packed or b''))
            server.result()
            assert size == len(packet) and buf.raw[:size] == packet

    tcp(socket.AF_INET, '127.0.0.1', None)
    ip4, _ = decode(response([rr(owner, 1, 60, socket.inet_aton('127.0.0.1'))]))
    tcp(socket.AF_INET, '127.0.0.1', ip4)
    if socket.has_ipv6:
        ip6, _ = decode(response([rr(owner, 28, 60, socket.inet_pton(socket.AF_INET6, '::1'))], 28), 28)
        tcp(socket.AF_INET6, '::1', ip6)
    assert lib.dns_tcp_run(53, buf, len(buf), q, len(q), b'bad', 3) == -1
    print('DNS query, response matching, aliases, TTL, A/AAAA, UDP timeout and TCP framing passed')
