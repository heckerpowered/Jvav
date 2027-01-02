"""Run hosted std.network application tests against local peers without changing system trust."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import http.client
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from verify_openssl import endpoint_options, process, read_exact
from verify_x509 import PKI


def build(args, directory, name, port=0):
    source = directory / (name + '.jvav')
    source.write_text((HERE / source.name).read_text().replace('TEST_PORT', str(port)))
    exe = directory / name
    timeout = 180 if args.O == '0' else 900
    result = subprocess.run([args.compiler.resolve(), '-O' + args.O, source, '-o', exe], capture_output=True, text=True, timeout=timeout)
    if result.returncode:
        raise RuntimeError(result.stderr + result.stdout)
    return exe


def jvav_peer(args, work):
    exe = build(args, work, 'server')
    with subprocess.Popen([exe], cwd=work, stdout=subprocess.PIPE) as server:
        try:
            assert select.select([server.stdout], [], [], 20)[0], 'listener startup timed out'
            port = int(server.stdout.readline())
            client = build(args, work, 'client', port)
            subprocess.run([client], cwd=work, check=True, timeout=90)
            assert server.wait(timeout=15) == 0
        finally:
            if server.poll() is None:
                server.terminate()
    print('Jvav TLS streams, HTTPS framing, request methods and response errors passed')


def openssl_peer(args, work, leaf, source, connections):
    with socket.socket() as reserve:
        reserve.bind(('127.0.0.1', 0))
        port = reserve.getsockname()[1]
        exe = build(args, work, source, port)
    with process(args.openssl, 's_server', '-accept', f'127.0.0.1:{port}', '-naccept', str(connections), '-www', '-cert', leaf.pem, '-key', leaf.key, *endpoint_options(0x1301, 0x11ec)):
        time.sleep(0.25)
        subprocess.run([exe], cwd=work, check=True, timeout=60)


def dns_peer(args, work):
    def answer(query, kind, data):
        assert query[12:] == b'\x04demo\x04test\0' + struct.pack('!HH', kind, 1)
        return query[:2] + struct.pack('!5H', 0x8180, 1, 1, 0, 0) + query[12:] + struct.pack('!HHHIH', 0xc00c, kind, 1, 42, len(data)) + data

    def serve(udp, tcp):
        query, addr = udp.recvfrom(512)
        udp.sendto(answer(query, 1, socket.inet_aton('192.0.2.10')), addr)
        query, addr = udp.recvfrom(512)
        udp.sendto(query[:2] + b'\x83\x80' + query[4:], addr)
        with tcp.accept()[0] as conn:
            conn.settimeout(10)
            assert read_exact(conn, 2 + len(query)) == struct.pack('!H', len(query)) + query
            packet = answer(query, 28, socket.inet_pton(socket.AF_INET6, '2001:db8::1'))
            conn.sendall(struct.pack('!H', len(packet)) + packet)
        query, addr = udp.recvfrom(512)
        udp.sendto(query[:2] + b'\x81\x83' + query[4:], addr)

    with socket.socket() as tcp, socket.socket(type=socket.SOCK_DGRAM) as udp, ThreadPoolExecutor(max_workers=1) as pool:
        tcp.bind(('127.0.0.1', 0))
        udp.bind(tcp.getsockname())
        tcp.listen()
        tcp.settimeout(10)
        udp.settimeout(15)
        exe = build(args, work, 'lookup', tcp.getsockname()[1])
        task = pool.submit(serve, udp, tcp)
        subprocess.run([exe], cwd=work, check=True, timeout=40)
        task.result()
    print('ML-DSA, DNS A, AAAA over TCP after truncation and negative answers passed')


def run_http_peer(args, work, name, serve):
    with socket.socket() as tcp, ThreadPoolExecutor(max_workers=1) as pool:
        tcp.bind(('127.0.0.1', 0))
        tcp.listen()
        tcp.settimeout(10)
        exe = build(args, work, name, tcp.getsockname()[1])
        task = pool.submit(serve, tcp)
        result = subprocess.run([exe], cwd=work, timeout=30)
        if task.done():
            task.result()
        result.check_returncode()
        task.result()


def read_head(conn):
    conn.settimeout(5)
    data = bytearray()
    while not data.endswith(b'\r\n\r\n'):
        data += read_exact(conn, 1)
        assert len(data) < 8192
    return data


def protocol_replies(args, work):
    def serve(listener):
        valid = (b'220 ready\r\n250-first line\r\nmore\r\n' + '250 你好\r\n'.encode() +
                 b'250 \xff\r\n250 ' + b'x' * 4092 + b'\r\n*' +
                 bytes(i % 251 for i in range(17003)) + b'221\r\n')
        replies = [
            valid, b'220 invalid\n', b'220\x00more\r\n', b'220 invalid\r!',
            b'250 ' + b'x' * 4092 + b'\x00', b'250 ' + b'x' * 4093 + b'\r\n',
            b'220 truncated\r', b'2A0 invalid\r\n',
            b'250-start\r\n' + b'250-more\r\n' * 128,
        ]
        for data in replies:
            conn, _ = listener.accept()
            with conn:
                conn.settimeout(5)
                conn.sendall(data)

    run_http_peer(args, work, 'protocol', serve)
    print('Protocol replies, byte reads, limits and close on error passed')


def mqtt_frames(args, work):
    def serve(listener):
        conn, _ = listener.accept()
        with conn:
            conn.settimeout(5)

            def check(header, body):
                assert read_exact(conn, len(header)) == header
                assert read_exact(conn, len(body)) == body

            check(b'\x10\x10', b'\x00\x04MQTT\x04\x02\x00\x00\x00\x04test')
            conn.sendall(b'\x20\x02\x00\x00')
            check(b'\x82\x0e', b'\x00\x01\x00\x09' + 'bus/+/值'.encode() + b'\x00')
            conn.sendall(b'\x90\x03\x00\x01\x00')
            # The two-byte topic length and nine UTF-8 bytes are part of Remaining Length.
            lengths = [0, 1, 116, 117, 118, 16372, 16373, 16374]
            encoded = [b'\x0b', b'\x0c', b'\x7f', b'\x80\x01', b'\x81\x01', b'\xff\x7f', b'\x80\x80\x01', b'\x81\x80\x01']
            for size, prefix in zip(lengths, encoded):
                topic = b'\x00\x09' + 'bus/1/值'.encode()
                check(bytes([0x30 | (size & 1)]) + prefix, topic + bytes(i & 255 for i in range(size)))
            assert read_exact(conn, 2) == b'\xe0\x00'
            assert conn.recv(1) == b''

    run_http_peer(args, work, 'mqtt', serve)
    print('MQTT CONNECT, SUBSCRIBE, Remaining Length, QoS 0 and DISCONNECT passed')


def plain_http(args, work):
    def serve(listener):
        replies = [
            b'HTTP/1.0 200 Custom  Status\r\nX-Test: yes\r\n\r\nclosed',
            b'HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n\xe4\xbd\r\n4\r\n\xa0\xe5\xa5\xbd\r\n0\r\n\r\n',
            b'HTTP/1.1 201 Created\r\nContent-Length: 8\r\n\r\nreceived',
            b'HTTP/1.1 200 \r\nContent-Length: 99\r\n\r\n',
            b'HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nab',
            b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab',
            b'HTTP/1.1 200 OK\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n',
            b'HTTP/1.1 200 OK\r\nX-Long: ' + b'a' * 8184 + b'\r\nX-After: done\r\nContent-Length: 2\r\n\r\nok',
            b'HTTP/1.1 200 OK\r\nX-First: first\r\n' + b'X-Tag: v\r\n' * 128 + b'X-Last: last\r\nContent-Length: 0\r\n\r\n',
            b'HTTP/1.1 200 OK\r\nX-Long: ' + b'a' * 8185 + b'\r\n\r\n',
            b'HTTP/1.1 200 OK\r\n' + (b'X-Many: ' + b'a' * 4086 + b'\r\n') * 16 + b'Z: x\r\n\r\n',
        ]
        for i, reply in enumerate(replies):
            with listener.accept()[0] as conn:
                data = read_head(conn)
                assert f'Host: 127.0.0.1:{listener.getsockname()[1]}\r\n'.encode() in data
                if i == 2:
                    assert data.startswith(b'POST / HTTP/1.1\r\n') and b'Content-Length: 6\r\n' in data
                    assert read_exact(conn, 6) == '你好'.encode()
                if i == 3:
                    assert data.startswith(b'HEAD / HTTP/1.1\r\n')
                if i == 7:
                    # Split across the small scratch space and across CRLF.
                    conn.sendall(reply[:271])
                    conn.sendall(reply[271:8210])
                    conn.sendall(reply[8210:])
                else:
                    conn.sendall(reply)

    run_http_peer(args, work, 'http', serve)
    print('Plain HTTP, original status lines, framing, limits and scheme separation passed')


def downloads(args, work):
    binary = bytes(range(256)) * 128 + b'\xff'
    def serve(listener):
        replies = [
            b'200 OK\r\nContent-Length: 5\r\n\r\nhello',
            b'201 Created\r\nContent-Length: 0\r\n\r\n',
            b'200 OK\r\nTransfer-Encoding: chunked\r\n\r\n8000\r\n' + binary[:-1] + b'\r\n1\r\n\xff\r\n0\r\nX-End: yes\r\n\r\n',
            b'200 OK\r\nContent-Length: 2\r\n\r\nok',
            b'404 Missing\r\nContent-Length: 0\r\n\r\n',
            b'200 OK\r\nContent-Length: 3\r\n\r\nbig',
            b'200 OK\r\nContent-Length: 5\r\n\r\nbad',
            b'200 OK\r\nConnection: close\r\n\r\nstream',
            b'200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nwo\r\n3\r\nrld\r\n0\r\n\r\n',
            b'200 OK\r\nContent-Length: 3\r\n\r\nend',
        ]
        for index, reply in enumerate(replies):
            with listener.accept()[0] as conn:
                head = read_head(conn)
                if index == 0:
                    assert b'X-Source: test\r\n' in head
                if index in (1, 3):
                    assert head.startswith(b'PUT /file HTTP/1.1\r\n')
                    expected = b'hello' if index == 1 else binary
                    assert read_exact(conn, len(expected)) == expected
                conn.sendall(b'HTTP/1.1 ' + reply)
        # Release the body only after the client has inspected the headers.
        with listener.accept()[0] as first:
            read_head(first)
            first.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n')
            with listener.accept()[0] as second:
                assert read_head(second).startswith(b'GET /continue HTTP/1.1\r\n')
                second.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok')
            first.sendall(b'tail')
        # A one-byte read followed by scope exit must release the connection
        # while the caller is still alive, without waiting for the rest.
        with listener.accept()[0] as partial:
            read_head(partial)
            partial.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 42\r\n\r\nabc')
            assert partial.recv(1) == b''
        with listener.accept()[0] as next_request:
            read_head(next_request)
            next_request.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nclosed')
    run_http_peer(args, work, 'download', serve)
    assert not list(work.glob('.jvav-download-*'))
    print('Streaming HTTP, file uploads, limits and failed download cleanup passed')


def shortcuts(args, work):
    def serve(listener):
        item = b'{"value":42}'
        replies = [
            (b'GET /items/42', 200, item),
            (b'GET /items/42', 200, item),
            (b'GET /items/42', 200, item),
            (b'POST /', 201, b'created'),
            (b'PUT /items/42', 200, b'saved'),
            (b'GET /', 200, b'\0\xff'),
            (b'GET /', 200, '你好'.encode()),
            (b'GET /', 404, b'missing'),
            (b'GET /', 404, b'missing'),
            (b'GET /', 200, b'{'),
            (b'GET /items/42', 200, item),
            (b'POST /echo', 200, b'hello'),
            (b'GET /', 200, b'page'),
            (b'PUT /items/42', 200, b'large'),
        ]
        uploads = {
            3: (item, b'application/json'),
            4: (b'original', b'application/octet-stream'),
            11: (b'hello', b'text/plain'),
            13: (b'changed', b'text/plain'),
        }
        for i, (line, status, body) in enumerate(replies):
            with listener.accept()[0] as conn:
                head = read_head(conn)
                assert head.startswith(line + b' HTTP/1.1\r\n'), head
                if i == 1:
                    assert b'Accept: application/json\r\n' in head
                    assert b'Authorization: Bearer test\r\n' in head
                if i == 3:
                    assert b'X-Request: json\r\n' in head
                if i in uploads:
                    payload, mime = uploads[i]
                    assert b'Content-Type: ' + mime + b'\r\n' in head
                    assert f'Content-Length: {len(payload)}\r\n'.encode() in head
                    assert read_exact(conn, len(payload)) == payload
                conn.sendall(f'HTTP/1.1 {status} Test\r\nContent-Length: {len(body)}\r\n\r\n'.encode() + body)

    run_http_peer(args, work, 'shortcuts', serve)
    print('URL shortcuts, asynchronous requests, JSON, snapshots and failures passed')


def duplex(args, work):
    exe = build(args, work, 'duplex')
    subprocess.run([exe], cwd=work, check=True, timeout=45)
    print('Two HTTPS exchanges on one scheduler, fragmented records and out-of-order completion passed')


def reactor(args, work):
    exe = build(args, work, 'reactor')
    subprocess.run([exe], cwd=work, check=True, timeout=30)
    print('Concurrent TCP, timeout, duplex, EOF, close and refused connection passed')


def http_server(args, work):
    exe = build(args, work, 'http_server')
    with subprocess.Popen([exe], cwd=work, stdout=subprocess.PIPE) as server:
        try:
            assert select.select([server.stdout], [], [], 45)[0], 'HTTPS loopback or startup timed out'
            line = server.stdout.readline()
            assert line, f'HTTPS loopback failed with exit {server.wait(timeout=5)}'
            address = ('127.0.0.1', int(line))

            def request(client, method, path, status, body=None, headers=None):
                client.request(method, path, body, headers or {})
                response = client.getresponse()
                data = response.read()
                assert response.status == status, (method, path, response.status, data)
                return response.headers, data

            client = http.client.HTTPConnection(*address, timeout=10)
            assert request(client, 'GET', '/', 200)[1] == b'hello'
            original = client.sock
            assert original is not None
            headers, data = request(client, 'HEAD', '/', 200)
            assert not data and headers['Content-Length'] == '5'
            assert request(client, 'GET', '/query?q=a%2Fb', 200)[1] == b'q=a%2Fb'
            binary = bytes(range(256)) * 129
            headers, data = request(client, 'POST', '/echo', 201, binary, {'X-Test': 'ok'})
            assert headers['X-Echo'] == 'ok' and data == binary
            headers, data = request(client, 'POST', '/json', 200, b'{"value":42}')
            assert headers['Content-Type'] == 'application/json' and data == b'{"value":42}'
            assert request(client, 'POST', '/json', 400, b'{')[1] == b'Bad Request'
            assert request(client, 'GET', '/record', 200)[1] == b'{"value":42}'
            assert not request(client, 'PUT', '/empty', 204)[1]
            assert request(client, 'GET', '/empty', 405)[0]['Allow'] == 'PUT, DELETE'
            assert request(client, 'GET', '/missing', 404)[1] == b'Not Found'
            assert client.sock is original
            assert request(client, 'GET', '/error', 500)[1] == b'Internal Server Error'
            assert request(client, 'GET', '/invalid', 500)[1] == b'Internal Server Error'
            client.close()

            def exchange(raw):
                with socket.create_connection(address, timeout=10) as conn:
                    conn.sendall(raw)
                    with conn.makefile('rb') as source:
                        return source.read()

            host = b'Host: localhost\r\n'
            post = b'POST /echo HTTP/1.1\r\n' + host
            pipeline = post + b'Transfer-Encoding: chunked\r\n\r\n2\r\nab\r\n1\r\nc\r\n0\r\n\r\n'
            pipeline += b'GET / HTTP/1.1\r\n' + host + b'Connection: close\r\n\r\n'
            wire = exchange(pipeline)
            assert wire.startswith(b'HTTP/1.1 201 ') and b'\r\n\r\nabcHTTP/1.1 200 ' in wire and wire.endswith(b'hello')
            for raw, status in [(b'GET / HTTP/1.1\r\n\r\n', 400), (post + host + b'\r\n', 400),
                                (post + b'Content-Length: 8388609\r\n\r\n', 413),
                                (post + b'X-Test: ' + b'a' * 8192 + b'\r\n\r\n', 431),
                                (b'GET /' + b'a' * 8192 + b' HTTP/1.1\r\n' + host + b'\r\n', 414),
                                (post + b'Expect: 100-continue\r\n\r\n', 417)]:
                assert exchange(raw).startswith(f'HTTP/1.1 {status} '.encode())

            def one(i):
                wire = exchange(b'GET / HTTP/1.1\r\n' + host + b'Connection: close\r\n\r\n')
                assert wire.endswith(b'hello'), i

            with ThreadPoolExecutor(max_workers=12) as workers:
                list(workers.map(one, range(32)))
            with socket.create_connection(address, timeout=10) as idle:
                idle.sendall(b'GET / HTTP/1.1\r\n')
                assert request(client, 'POST', '/stop', 200)[1] == b'done'
                assert idle.recv(1) == b''
                assert server.wait(timeout=10) == 0
            client.close()
        finally:
            if server.poll() is None:
                server.terminate()
    print('HTTP and HTTPS servers, routing, framing, concurrency, errors and graceful stop passed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('compiler', type=Path)
    parser.add_argument('-O', choices='0123sz', default='2')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    if not __debug__:
        parser.error('assertions required')
    with tempfile.TemporaryDirectory(prefix='jvav-net-') as directory:
        work = Path(directory)
        reactor(args, work)
        plain_http(args, work)
        protocol_replies(args, work)
        mqtt_frames(args, work)
        shortcuts(args, work)
        downloads(args, work)
        pki = PKI(args.openssl, work)
        root = pki.issue('Root', ca=True)
        leaf = pki.issue('localhost', root)
        (work / 'root.pem').write_bytes(root.pem.read_bytes())
        (work / 'leaf.pem').write_bytes(leaf.pem.read_bytes())
        (work / 'seed.bin').write_bytes(pki.run('pkey', '-in', leaf.key, '-outform', 'DER')[-32:])
        (work / 'other.pem').write_bytes(pki.issue('Other', ca=True).pem.read_bytes())
        openssl_peer(args, work, leaf, 'usage', 3)
        print('OpenSSL HTTPS, hostname and CA rejection, system resolver and API usage passed')
        if 'mldsa65' in pki.run('list', '-tls-signature-algorithms').decode().lower().split(':'):
            pq = pki.issue('PQ', algorithm='ML-DSA-65', ca=True)
            (work / 'pq.pem').write_bytes(pq.pem.read_bytes())
            openssl_peer(args, work, pki.issue('localhost', pq, algorithm='ML-DSA-65'), 'pq', 1)
            print('OpenSSL HTTPS with required ML-DSA-65 signatures passed')
        else:
            print('Skipping ML-DSA TLS signatures, unavailable in local OpenSSL')
        dns_peer(args, work)
        http_server(args, work)
        duplex(args, work)
        jvav_peer(args, work)


if __name__ == '__main__':
    main()
