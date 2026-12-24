"""Run hosted std.network application tests against local peers without changing system trust."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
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
    result = subprocess.run([args.compiler.resolve(), '-O' + args.O, source, '-o', exe], capture_output=True, text=True, timeout=180)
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
        ]
        for i, reply in enumerate(replies):
            with listener.accept()[0] as conn:
                conn.settimeout(5)
                data = bytearray()
                while not data.endswith(b'\r\n\r\n'):
                    data += read_exact(conn, 1)
                    assert len(data) < 8192
                assert f'Host: 127.0.0.1:{listener.getsockname()[1]}\r\n'.encode() in data
                if i == 2:
                    assert data.startswith(b'POST / HTTP/1.1\r\n') and b'Content-Length: 6\r\n' in data
                    assert read_exact(conn, 6) == '你好'.encode()
                if i == 3:
                    assert data.startswith(b'HEAD / HTTP/1.1\r\n')
                conn.sendall(reply)

    with socket.socket() as tcp, ThreadPoolExecutor(max_workers=1) as pool:
        tcp.bind(('127.0.0.1', 0))
        tcp.listen()
        tcp.settimeout(5)
        exe = build(args, work, 'http', tcp.getsockname()[1])
        task = pool.submit(serve, tcp)
        subprocess.run([exe], cwd=work, check=True, timeout=20)
        task.result()
    print('Plain HTTP, original status lines, framing, limits and scheme separation passed')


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
        plain_http(args, work)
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
        jvav_peer(args, work)


if __name__ == '__main__':
    main()
