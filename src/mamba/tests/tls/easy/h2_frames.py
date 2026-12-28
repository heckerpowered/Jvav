"""RFC 9113 interactions outside the server-only h2spec suite.

The peer writes prescribed frames and checks the return stream, including
whether a failure resets one stream or terminates the whole connection.
"""

from contextlib import contextmanager
import os
import socket
import struct
import subprocess
import time


PREFACE = b'PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n'
HEADERS, RST, SETTINGS, PUSH, PING, GOAWAY, WINDOW, CONTINUATION = 1, 3, 4, 5, 6, 7, 8, 9


def number(value):
    return struct.pack('!I', value)


def setting(key, value):
    return struct.pack('!HI', key, value)


def frame(kind, flags=0, stream=0, data=b''):
    return len(data).to_bytes(3, 'big') + bytes([kind, flags]) + number(stream) + data


def headers(data, flags=5, stream=1):
    return frame(HEADERS, flags, stream, data)


def literal(name, value, index=False):
    assert len(name) < 127 and len(value) < 127
    return bytes([64 if index else 0, len(name)]) + name + bytes([len(value)]) + value


def reply(stream=1):
    return headers(b'\x88', 4, stream) + frame(0, 1, stream, b'ok')


def goaway(last, code=0):
    return frame(GOAWAY, 0, 0, number(last) + number(code))


def read(conn, n):
    data = bytearray()
    while len(data) < n:
        chunk = conn.recv(n - len(data))
        if not chunk:
            raise AssertionError('EOF before expected frame')
        data.extend(chunk)
    return bytes(data)


def receive(conn):
    head = read(conn, 9)
    return head[3], head[4], int.from_bytes(head[5:], 'big') & 0x7fff_ffff, read(conn, int.from_bytes(head[:3], 'big'))


def expect(conn, kind, stream):
    for _ in range(32):
        actual, flags, identifier, data = receive(conn)
        if (actual, identifier) == (kind, stream):
            return flags, data
        if actual not in (SETTINGS, WINDOW, 0):
            raise AssertionError((actual, identifier, data[:32], 'expected', kind, stream))
    raise AssertionError('too many unrelated frames')


@contextmanager
def peer(exe, mode):
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen(1)
        listener.settimeout(8)
        port = listener.getsockname()[1]
        env = dict(os.environ, JVAV_H2_PORT=str(port), JVAV_H2_CASE=mode)
        with subprocess.Popen([exe], env=env) as process:
            try:
                with listener.accept()[0] as conn:
                    conn.settimeout(6)
                    assert read(conn, len(PREFACE)) == PREFACE
                    kind, flags, stream, data = receive(conn)
                    assert (kind, flags, stream) == (SETTINGS, 0, 0)
                    assert setting(2, 0) in data
                    expect(conn, HEADERS, 1)
                    yield conn
                    assert process.wait(timeout=8) == 0, (mode, process.returncode)
            finally:
                if process.poll() is None:
                    process.terminate()


def client_errors(exe, mode):
    interim = literal(b':status', b'103')
    initial = frame(SETTINGS) + frame(SETTINGS, 1)
    errors = [
        ('missing settings', headers(b'\x88'), GOAWAY, 1),
        ('first frame ACK', frame(SETTINGS, 1), GOAWAY, 1),
        ('invalid settings length', frame(SETTINGS, data=b'x'), GOAWAY, 6),
        ('server enables push', frame(SETTINGS, data=setting(2, 1)), GOAWAY, 1),
        ('window overflow', frame(SETTINGS, data=setting(4, 1 << 31)), GOAWAY, 3),
        ('small frame limit', frame(SETTINGS, data=setting(5, 1000)), GOAWAY, 1),
        ('large frame limit', frame(SETTINGS, data=setting(5, 1 << 24)), GOAWAY, 1),
        ('nonempty ACK', initial + frame(SETTINGS, 1, 0, setting(1, 0)), GOAWAY, 6),
        ('bad ping length', initial + frame(PING, data=b'1234567'), GOAWAY, 6),
        ('data on idle stream', initial + frame(0, 1, 3), GOAWAY, 1),
        ('data on server stream', initial + frame(0, 1, 2), GOAWAY, 1),
        ('data before headers', initial + frame(0, 1, 1), RST, 1),
        ('invalid padding', initial + headers(b'\x01', 13), GOAWAY, 1),
        ('interrupted continuation', initial + headers(b'\x88', 0) + frame(PING, data=b'12345678'), GOAWAY, 1),
        ('unexpected continuation', initial + frame(CONTINUATION, 4, 1), GOAWAY, 1),
        ('bad compression index', initial + headers(b'\x80'), GOAWAY, 9),
        ('push after ACK', initial + frame(PUSH, 4, 1, number(2) + b'\x82'), GOAWAY, 1),
        ('increasing GOAWAY', initial + goaway(1) + goaway(3), GOAWAY, 1),
        ('zero connection credit', initial + frame(WINDOW, data=number(0)), GOAWAY, 1),
        ('zero stream credit', initial + frame(WINDOW, 0, 1, number(0)), RST, 1),
        ('connection credit overflow', initial + frame(WINDOW, data=number(0x7fff_ffff)), GOAWAY, 3),
        ('stream credit overflow', initial + frame(WINDOW, 0, 1, number(0x7fff_ffff)), RST, 3),
        ('window overflow after setting', initial + frame(WINDOW, 0, 1, number(0x7fff_0000)) + frame(SETTINGS, data=setting(4, 65536)), GOAWAY, 3),
        ('priority on wrong stream', initial + frame(2, 0, 0, bytes(5)), GOAWAY, 1),
        ('bad PRIORITY on idle stream', initial + frame(2, 0, 5, bytes(4)), GOAWAY, 6),
        ('bad PRIORITY on active stream', initial + frame(2, 0, 1, bytes(4)), RST, 6),
        ('missing status', initial + headers(b''), RST, 1),
        ('duplicate status', initial + headers(b'\x88\x88'), RST, 1),
        ('request pseudo field', initial + headers(b'\x88\x82'), RST, 1),
        ('interim end stream', initial + headers(interim), RST, 1),
        ('status 101', initial + headers(literal(b':status', b'101')), RST, 1),
        ('invalid status', initial + headers(literal(b':status', b'20x')), RST, 1),
        ('uppercase field', initial + headers(b'\x88' + literal(b'X', b'a')), RST, 1),
        ('leading whitespace', initial + headers(b'\x88' + literal(b'x', b' a')), RST, 1),
        ('trailing tab', initial + headers(b'\x88' + literal(b'x', b'a\t')), RST, 1),
        ('embedded NUL', initial + headers(b'\x88' + literal(b'x', b'a\0b')), RST, 1),
        ('connection-specific field', initial + headers(b'\x88' + literal(b'connection', b'close')), RST, 1),
        ('TE response', initial + headers(b'\x88' + literal(b'te', b'trailers')), RST, 1),
        ('length mismatch', initial + headers(b'\x88' + literal(b'content-length', b'1')), RST, 1),
        ('length on 103', initial + headers(interim + literal(b'content-length', b'0'), 4), RST, 1),
        ('length on 204', initial + headers(b'\x89' + literal(b'content-length', b'0')), RST, 1),
        ('body on 205 before FIN', initial + headers(literal(b':status', b'205'), 4) + frame(0, 0, 1, b'x'), RST, 1),
        ('excess DATA before FIN', initial + headers(b'\x88' + literal(b'content-length', b'0'), 4) + frame(0, 0, 1, b'x'), RST, 1),
        ('body on 204', initial + headers(b'\x89', 4) + frame(0, 1, 1, b'1'), RST, 1),
        ('pseudo trailer', initial + headers(b'\x88', 4) + headers(b'\x88'), RST, 1),
        ('trailers without FIN', initial + headers(b'\x88', 4) + headers(b'', 4), RST, 1),
    ]
    for case, wire, expected, code in errors:
        try:
            with peer(exe, mode) as conn:
                conn.sendall(wire)
                _, data = expect(conn, expected, 0 if expected == GOAWAY else 1)
                actual = data[4:8] if expected == GOAWAY else data
                assert actual == number(code), (actual, code)
        except Exception as error:
            raise AssertionError((mode, case)) from error
    return len(errors)


def upload(conn, count, last=False):
    while count:
        kind, flags, stream, data = receive(conn)
        assert (kind, stream) == (0, 1) and 0 < len(data) <= min(16384, count)
        assert not any(data)
        count -= len(data)
        assert flags == int(last and count == 0)


def check_client(exe):
    count = client_errors(exe, "invalid") + client_errors(exe, "blocking")
    initial = frame(SETTINGS) + frame(SETTINGS, 1)
    for mode in ('close', 'close-sync'):
        with peer(exe, mode) as conn:
            conn.sendall(initial + reply())
            assert expect(conn, GOAWAY, 0) == (0, number(0) + number(0))
    with peer(exe, 'conditional') as conn:
        conn.sendall(initial + headers(b'\x8b' + literal(b'content-length', b'1234')))
    with peer(exe, 'octets') as conn:
        info = headers(literal(b':status', b'103'), 4)
        main = headers(b'\x88\x00', 0) + frame(CONTINUATION, 4, 1, b'\x01x\x01\xff')
        padded = frame(0, 8, 1, b'\x02ok\0\0')
        end = headers(literal(b'x-end', b'yes'))
        conn.sendall(initial + frame(0xf0, 255, 0) + frame(PING, data=b'12345678') + info + main + padded + end)
        assert expect(conn, PING, 0) == (1, b'12345678')
    with peer(exe, 'reset') as conn:
        conn.sendall(initial + headers(b'\x88\x88', 4))
        assert expect(conn, RST, 1)[1] == number(1)
        expect(conn, HEADERS, 3)
        # A late field block on the reset stream changes the table.
        late = headers(literal(b'x-late', b'yes', True), 4)
        conn.sendall(late + frame(0, 1, 1, b'x') + headers(b'\x88\xbe', 5, 3))
    with peer(exe, 'drain') as conn:
        conn.sendall(initial + reply())
        expect(conn, HEADERS, 3)
        expect(conn, HEADERS, 5)
        conn.sendall(goaway(3) + reply(3))
    with peer(exe, 'early') as conn:
        conn.sendall(initial + headers(literal(b':status', b'413')) + frame(RST, 0, 1, number(0)))
    with peer(exe, 'resize') as conn:
        conn.sendall(frame(SETTINGS, data=setting(1, 0) + setting(1, 64)) + reply())
        assert expect(conn, SETTINGS, 0) == (1, b'')
        assert expect(conn, HEADERS, 3)[1].startswith(b'\x20\x3f\x21')
        conn.sendall(reply(3))
    count += 8
    # The parent is half-closed (remote) after the early response. This
    # is a connection error even before the server ACKs ENABLE_PUSH=0.
    for mode in ('promise-ended', 'promise-ended-sync'):
        with peer(exe, mode) as conn:
            upload(conn, 65535)
            conn.sendall(frame(SETTINGS) + headers(literal(b':status', b'413')) + frame(PUSH, 4, 1, number(2) + b'\x82'))
            assert expect(conn, GOAWAY, 0) == (0, number(0) + number(1))
            count += 1
    for mode in ('invalid', 'blocking'):
        with peer(exe, mode) as conn:
            # A previously cancelled push is never a client-initiated parent.
            conn.sendall(frame(SETTINGS) + frame(PUSH, 4, 1, number(2) + b'\x82'))
            assert expect(conn, RST, 2)[1] == number(1)
            conn.sendall(frame(PUSH, 4, 2, number(4) + b'\x82'))
            assert expect(conn, GOAWAY, 0) == (0, number(2) + number(1))
            count += 1
    for mode in ('window', 'window-sync'):
        with peer(exe, mode) as conn:
            upload(conn, 65535)
            conn.sendall(frame(SETTINGS, data=setting(4, 0)) + frame(SETTINGS, 1))
            assert receive(conn) == (SETTINGS, 1, 0, b'')
            # Leave the stream in debt by one octet after replenishing
            # connection credit. Verify both negative and zero via PING.
            conn.sendall(frame(WINDOW, 0, 0, number(34465)) + frame(WINDOW, 0, 1, number(65534)))
            for marker in (b'negative', b'zerowind'):
                if marker == b'zerowind':
                    conn.sendall(frame(WINDOW, 0, 1, number(1)))
                conn.sendall(frame(PING, data=marker))
                assert receive(conn) == (PING, 1, 0, marker)
            conn.sendall(frame(WINDOW, 0, 1, number(34465)))
            upload(conn, 34465, True)
            conn.sendall(reply())
            count += 1
    for mode in ('slots', 'slots-sync', 'slots-goaway', 'slots-idle'):
        with peer(exe, mode) as conn:
            conn.sendall(frame(SETTINGS, data=setting(3, 0)) + frame(SETTINGS, 1) + reply())
            assert receive(conn) == (SETTINGS, 1, 0, b'')
            # Let the caller queue its next request. Neither that request
            # nor the following one can bypass the peer's current limit.
            time.sleep(0.05)
            conn.sendall(frame(PING, data=b'no slots'))
            assert receive(conn) == (PING, 1, 0, b'no slots')
            if mode == 'slots-goaway':
                conn.sendall(goaway(1))
            elif mode == 'slots-idle':
                conn.sendall(frame(RST, 0, 3, number(0)))
                assert expect(conn, GOAWAY, 0)[1][4:8] == number(1)
            else:
                conn.sendall(frame(SETTINGS, data=setting(3, 1)))
                assert receive(conn) == (SETTINGS, 1, 0, b'')
                assert expect(conn, HEADERS, 3)[0] == 5
                conn.sendall(frame(PING, data=b'one slot'))
                assert receive(conn) == (PING, 1, 0, b'one slot')
                conn.sendall(reply(3))
                assert expect(conn, HEADERS, 5)[0] == 5
                conn.sendall(reply(5))
            count += 1
    for mode in ('idle', 'idle-sync', 'partial', 'partial-sync'):
        with peer(exe, mode) as conn:
            conn.sendall(initial + reply())
            assert expect(conn, SETTINGS, 0) == (1, b'')
            time.sleep(0.02)
            ping = frame(PING, data=b'fragment')
            conn.sendall(ping[:5])
            if mode.startswith('idle'):
                time.sleep(0.02)
                conn.sendall(ping[5:] + frame(SETTINGS, data=setting(1, 0)))
                assert receive(conn) == (PING, 1, 0, b'fragment')
                assert receive(conn) == (SETTINGS, 1, 0, b'')
                assert expect(conn, HEADERS, 3)[1].startswith(b'\x20')
                conn.sendall(reply(3))
            assert receive(conn) == (GOAWAY, 0, 0, number(0) + number(0))
            count += 1
    for case in ('get', 'head', 'missing path', 'post', 'authority', 'scheme', 'host only', 'body', 'trailers', 'oversized'):
        with peer(exe, 'promise') as conn:
            authority = f'127.0.0.1:{conn.getsockname()[1]}'.encode()
            origin = literal(b':authority', authority)
            valid = b'\x82\x86\x84' + origin
            request, code = {
                'get': (valid, 8),
                'head': (literal(b':method', b'HEAD') + b'\x86\x84' + origin, 8),
                'missing path': (b'\x82\x86' + origin, 1),
                'post': (b'\x83\x86\x84' + origin, 1),
                'authority': (b'\x82\x86\x84' + literal(b':authority', b'elsewhere'), 1),
                'scheme': (b'\x82\x87\x84' + origin, 1),
                'host only': (b'\x82\x86\x84' + literal(b'host', authority), 1),
                'body': (valid + literal(b'content-length', b'1'), 1),
                'trailers': (valid + literal(b'trailer', b'x-late'), 1),
                'oversized': (valid + literal(b'x', b'a' * 100, True) + b'\xbe' * 500, 11),
            }[case]
            # Split the field block, then send late data for the cancelled
            # push. Neither a reset nor an oversized promise ends stream 1.
            conn.sendall(frame(SETTINGS) + frame(PUSH, 0, 1, number(2) + request[:2]) + frame(CONTINUATION, 4, 1, request[2:]))
            assert expect(conn, RST, 2)[1] == number(code), case
            conn.sendall(frame(SETTINGS, 1) + frame(0, 1, 2, b'x') + reply())
            assert expect(conn, GOAWAY, 0) == (0, number(2) + number(0)), case
            count += 1
    print(f'{count} independent HTTP/2 client frame sequences passed', flush=True)


def check_fields(port):
    with socket.create_connection(('127.0.0.1', port), timeout=6) as conn:
        conn.sendall(PREFACE + frame(SETTINGS))
        expect(conn, SETTINGS, 0)
        conn.sendall(frame(SETTINGS, 1))
        prefix = b'\x82\x86' + literal(b':path', b'/cookie') + literal(b':authority', b'LOCALHOST')
        cookies = literal(b'cookie', b'a=1') + literal(b'cookie', b'b=2')
        conn.sendall(headers(prefix + literal(b'host', b'localhost:80') + cookies))
        expect(conn, HEADERS, 1)
        assert expect(conn, 0, 1) == (1, b'a=1; b=2')
        invalid = [
            prefix + literal(b'host', b'elsewhere'),
            prefix + literal(b'te', b'chunked'),
            b'\x82\x86\x84' + literal(b':authority', b'a@localhost'),
            b'\x82\x86\x84' + literal(b':authority', b'localhost/path'),
            literal(b':method', b'CONNECT') + literal(b'host', b'localhost:443'),
        ]
        for i, data in enumerate(invalid):
            stream = 3 + i * 2
            conn.sendall(headers(data, stream=stream))
            assert expect(conn, RST, stream)[1] == number(1)
        # Exceed the uncompressed field size, then reference the last
        # inserted entry in a valid request on the same connection.
        big = literal(b'x', b'a' * 100, True)
        conn.sendall(headers(prefix + big + b'\xbe' * 500 + literal(b'cookie', b'c=3', True), flags=4, stream=13))
        assert expect(conn, RST, 13)[1] == number(11)
        conn.sendall(frame(0, 1, 13, b'late') + frame(WINDOW, 0, 13, number(1)))
        conn.sendall(headers(prefix + b'\xbe', stream=15))
        expect(conn, HEADERS, 15)
        assert expect(conn, 0, 15) == (1, b'c=3')
    print('8 additional HTTP/2 server field sequences passed', flush=True)


@contextmanager
def session(port, settings=b''):
    with socket.create_connection(('127.0.0.1', port), timeout=6) as conn:
        conn.sendall(PREFACE + frame(SETTINGS, data=settings))
        assert expect(conn, SETTINGS, 0)[0] == 0
        conn.sendall(frame(SETTINGS, 1))
        assert receive(conn) == (SETTINGS, 1, 0, b'')
        yield conn


def check_closed(port):
    request = b'\x82\x86\x84' + literal(b':authority', b'localhost')
    # A received reset closes both directions. A subsequent error can
    # close the connection but must never cause a new frame on stream 1.
    for late in (frame(0, 1, 1, b'late'), headers(b'')):
        with session(port) as conn:
            conn.sendall(headers(request, 4) + frame(RST, 0, 1, number(8)) + late)
            result = receive(conn)
            assert result == (GOAWAY, 0, 0, number(1) + number(5)), result
    # A locally sent reset can cross already queued frames. Do not lose
    # state just because many resets are outstanding. Carry a new HPACK
    # entry over to the next request and account for four DATA frames.
    with session(port) as conn:
        ids = range(1, 264, 2)
        conn.sendall(b''.join(headers(b'\x88', 4, i) for i in ids))
        ping = None
        for i in ids:
            result = receive(conn)
            if result[:3] == (PING, 0, 0):
                assert ping is None
                ping = result[3]
                result = receive(conn)
            assert result == (RST, 0, i, number(1)), result
        assert ping and len(ping) == 8
        # An unrelated PING acknowledgement must not retire these IDs.
        conn.sendall(frame(PING, 1, 0, bytes(b ^ 255 for b in ping)))
        conn.sendall(headers(literal(b'cookie', b'x=late', True), 4))
        conn.sendall(frame(0, 0, 1, b'x' * 8192) * 4)
        assert receive(conn) == (WINDOW, 0, 0, number(32768))
        conn.sendall(frame(PING, 1, 0, ping))
        next_request = b'\x82\x86' + literal(b':path', b'/cookie') + literal(b':authority', b'localhost') + b'\xbe'
        conn.sendall(headers(next_request, stream=265))
        expect(conn, HEADERS, 265)
        assert expect(conn, 0, 265) == (1, b'x=late')
    print('HTTP/2 closed streams, 132 outstanding resets, late HPACK and connection credit passed', flush=True)


def check_reset_and_padding(port):
    # RFC 9113 sections 6.1 and 7. An unknown reset code affects only
    # that stream. Padding consumes both windows but is not content.
    prefix = b'\x83\x86' + literal(b':path', b'/echo') + literal(b':authority', b'localhost')
    chunk = bytes(range(256)) * 63
    body = chunk * 2 + b'ok'
    padded = bytes([255]) + chunk + bytes(255)
    with session(port) as conn:
        conn.sendall(headers(prefix, 4) + frame(RST, 0, 1, number(0xffffffff)))
        fields = prefix + literal(b'content-length', str(len(body)).encode())
        conn.sendall(headers(b'\x03' + fields + bytes(3), flags=12, stream=3) + frame(0, 8, 3, padded) * 2)
        assert receive(conn) == (WINDOW, 0, 0, number(32768))
        assert receive(conn) == (WINDOW, 0, 3, number(32768))
        conn.sendall(frame(0, 1, 3, b'ok'))
        expect(conn, HEADERS, 3)
        received = bytearray()
        while True:
            flags, data = expect(conn, 0, 3)
            received.extend(data)
            if flags & 1:
                break
        assert received == body
    print('HTTP/2 unknown reset code, padded HEADERS and DATA, both windows and echo passed', flush=True)


def check_window(port):
    request = b'\x82\x86\x84' + literal(b':authority', b'localhost')
    with session(port, setting(4, 5)) as conn:
        conn.sendall(headers(request))
        expect(conn, HEADERS, 1)
        assert receive(conn) == (0, 0, 1, b'hello')
        # The outstanding window becomes -5. A WINDOW_UPDATE of five
        # only restores zero. A PING round trip verifies the sender waits.
        conn.sendall(frame(SETTINGS, data=setting(4, 0)) + frame(WINDOW, 0, 1, number(5)) + frame(PING, data=b'negative'))
        assert receive(conn) == (SETTINGS, 1, 0, b'')
        assert receive(conn) == (PING, 1, 0, b'negative')
        conn.sendall(frame(WINDOW, 0, 1, number(2)))
        assert receive(conn) == (0, 0, 1, b' w')
        conn.sendall(frame(SETTINGS, data=setting(4, 4)))
        assert receive(conn) == (SETTINGS, 1, 0, b'')
        assert receive(conn) == (0, 1, 1, b'orld')
    print('HTTP/2 negative and zero stream credit, PING and resumed DATA passed', flush=True)


def open_upload():
    request = b'\x83\x86' + literal(b':path', b'/echo') + literal(b':authority', b'localhost')
    return headers(request + literal(b'content-length', b'4'), flags=4) + frame(0, 0, 1, b'bo')


def drain(conn):
    conn.sendall(PREFACE + frame(SETTINGS))
    expect(conn, SETTINGS, 0)
    request = b'\x82\x86' + literal(b':path', b'/drain') + literal(b':authority', b'localhost')
    conn.sendall(frame(SETTINGS, 1) + open_upload() + headers(request, stream=3))
    get = b'\x82\x86\x84' + literal(b':authority', b'localhost')
    boundaries = []
    responses = {}
    ping_seen = False
    upload_finished = False
    refused = False
    while not (refused and 1 in responses):
        kind, flags, stream, data = receive(conn)
        if kind == GOAWAY:
            assert stream == 0 and flags == 0 and data[4:8] == number(0)
            boundaries.append(int.from_bytes(data[:4], 'big'))
            assert boundaries == [0x7fff_ffff, 5][:len(boundaries)], boundaries
        elif kind == PING:
            assert boundaries == [0x7fff_ffff] and not ping_seen
            assert stream == flags == 0 and len(data) == 8
            ping_seen = True
            # Simulate stream 5 crossing the first GOAWAY. A different
            # PING ACK cannot confirm the shutdown round trip.
            conn.sendall(frame(PING, 1, 0, b'unlinked') + headers(get, stream=5) + frame(PING, 1, 0, data))
        elif kind == RST:
            assert stream == 7 and data == number(7) and upload_finished
            refused = True
        elif kind == 0:
            assert stream not in responses and flags == 1
            responses[stream] = data
        else:
            assert kind in (HEADERS, SETTINGS)
        if not upload_finished and len(boundaries) == 2 and 3 in responses and 5 in responses:
            # Only an incomplete body remains. Stream 7 is beyond the
            # final boundary, while stream 1 must still be served.
            conn.sendall(headers(get, stream=7) + frame(0, 1, 1, b'dy'))
            upload_finished = True
    assert ping_seen and boundaries == [0x7fff_ffff, 5]
    assert responses == {1: b'body', 3: b'finished', 5: b'hello world'}, responses


def check_shutdown(port):
    with session(port) as abandoned, session(port) as idle:
        abandoned.sendall(open_upload() + frame(PING, data=b'accepted'))
        assert receive(abandoned) == (PING, 1, 0, b'accepted')
        with socket.create_connection(('127.0.0.1', port), timeout=6) as conn:
            drain(conn)
            assert conn.recv(1) == b''
        # Even an idle session can have its first HEADERS in transit.
        # Deliver them before confirming receipt of the first GOAWAY.
        initial = receive(idle)
        assert initial == (GOAWAY, 0, 0, number(0x7fff_ffff) + number(0)), initial
        flags, ping = expect(idle, PING, 0)
        assert flags == 0 and len(ping) == 8
        idle.sendall(open_upload() + frame(PING, 1, 0, ping))
        assert receive(idle) == (GOAWAY, 0, 0, number(1) + number(0))
        idle.sendall(frame(0, 1, 1, b'dy'))
        expect(idle, HEADERS, 1)
        assert expect(idle, 0, 1) == (1, b'body')
        assert idle.recv(1) == b''
        # Neither acknowledge the shutdown PING nor finish sending the
        # request. A departed peer must not keep the server alive.
        assert receive(abandoned) == (GOAWAY, 0, 0, number(0x7fff_ffff) + number(0))
        assert receive(abandoned)[:3] == (PING, 0, 0)
        assert receive(abandoned) == (GOAWAY, 0, 0, number(1) + number(0))
        assert abandoned.recv(1) == b''
    print('HTTP/2 two-stage GOAWAY, in-flight HEADERS, delayed upload and abandoned peer passed', flush=True)
    print('HTTP/2 idle shutdown with first HEADERS in transit passed', flush=True)
