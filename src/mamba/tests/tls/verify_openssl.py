"""Actual TLS over loopback. Only the independent test endpoint runs OpenSSL."""

from contextlib import contextmanager
import socket
import subprocess
import time

from peer import GROUPS, SUITES, Peer, signing_key
from verify_x509 import PKI


HOST = '127.0.0.1'
TIMEOUT = 15


def read_exact(sock, n):
    result = bytearray()
    while len(result) < n:
        data = sock.recv(n - len(result))
        if not data:
            raise EOFError(f'closed after {len(result)} of {n} bytes')
        result.extend(data)
    return bytes(result)


def read_record(sock):
    header = read_exact(sock, 5)
    size = int.from_bytes(header[3:], 'big')
    assert size <= 16640
    return header + read_exact(sock, size)


def hello(sock, peer):
    while True:
        record = read_record(sock)
        assert peer.check_control(record, 22) and record[0] == 22, record[:7].hex()
        for message in peer.messages(record[5:]):
            return message


def receive(sock, peer):
    while True:
        record = read_record(sock)
        if not peer.used and peer.check_control(record, 21):
            continue
        kind, text = peer.open(record)
        assert kind, (peer.phase, record[:7].hex())
        if kind == 22:
            for message in peer.messages(text):
                yield kind, message
        else:
            yield kind, text


@contextmanager
def process(openssl, *args, expected=None):
    with subprocess.Popen([openssl, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
        try:
            yield child
            stdout, stderr = child.communicate(timeout=TIMEOUT)
            assert child.returncode == 0, (stdout[-200:], stderr[-800:])
            if expected is not None:
                assert stdout == expected, (stdout[-200:], stderr[-800:])
        except BaseException as exc:
            if child.poll() is None:
                child.terminate()
            _, stderr = child.communicate(timeout=TIMEOUT)
            if stderr and hasattr(exc, 'add_note'):
                exc.add_note(stderr.decode(errors='replace')[-1400:])
            raise


def endpoint_options(suite, group):
    return ['-tls1_3', '-quiet', '-ciphersuites', SUITES[suite], '-groups', GROUPS[group], '-no_ticket']


def connect(child, addr):
    deadline = time.monotonic() + TIMEOUT
    while True:
        try:
            return socket.create_connection(addr, timeout=TIMEOUT)
        except ConnectionRefusedError:
            if child.poll() is not None or time.monotonic() >= deadline:
                raise
            time.sleep(0.03)


def jvav_client(lib, pki, root, leaf, suite, group, expect_scheme):
    peer = Peer(lib, suite, group)
    with socket.socket() as probe:
        probe.bind((HOST, 0))
        addr = probe.getsockname()
    with process(pki.openssl, 's_server', '-accept', f'{HOST}:{addr[1]}', '-naccept', '1', '-www', '-num_tickets', '0', '-cert', leaf.pem, '-key', leaf.key, '-alpn', 'http/1.1', *endpoint_options(suite, group)) as child:
        with connect(child, addr) as sock:
            sock.sendall(peer.seal(peer.client(require_mldsa=expect_scheme >= 0x904), 0))
            reply = hello(sock, peer)
            assert peer.accept(reply), peer.phase
            messages = receive(sock, peer)
            for expected in (8, 11, 15, 20):
                kind, message = next(messages)
                assert kind == 22 and message[0] == expected, (expected, kind, message[:6].hex(), peer.phase)
                if expected == 8:
                    assert peer.check_extensions(message, b'http/1.1'), (peer.phase, message.hex())
                elif expected == 11:
                    assert peer.check_certificate(message, root.der) == leaf.public, peer.phase
                elif expected == 15:
                    assert int.from_bytes(message[4:6], 'big') == expect_scheme, message[4:6].hex()
                    assert peer.verify(message), peer.phase
                else:
                    assert peer.check_control(message), peer.phase
            sock.sendall(peer.control(20))
            assert peer.phase == 7
            sock.sendall(peer.control(25))
            sock.sendall(peer.seal(b'GET / HTTP/1.0\r\nHost: localhost\r\n\r\n', 23))
            updated = False
            output = bytearray()
            for kind, content in messages:
                if kind == 22:
                    assert peer.check_control(content, 24)
                    if content[0] == 24:
                        updated = True
                elif kind == 23:
                    assert updated
                    output.extend(content)
                else:
                    assert kind == 21 and content == b'\x01\x00', (kind, content[:10])
                    break
            assert output.startswith(b'HTTP/1.0 200 '), output[:32]
            sock.sendall(peer.control(21))
            assert peer.phase == 8
    print('Jvav client / OpenSSL server', GROUPS[group], SUITES[suite], hex(expect_scheme), 'KeyUpdate, HTTP and close_notify passed')


def jvav_server(lib, pki, root, leaf, suite, group, scheme):
    peer = Peer(lib, suite, group)
    key = signing_key(lib, pki, leaf, scheme)
    request = b'Jvav test request\n'
    response = b'Jvav test response\n'
    with socket.create_server((HOST, 0)) as listener:
        listener.settimeout(TIMEOUT)
        port = listener.getsockname()[1]
        with process(pki.openssl, 's_client', '-connect', f'{HOST}:{port}', '-nocommands', '-ign_eof', '-servername', 'localhost', '-alpn', 'h2', '-verify_return_error', '-verify_hostname', 'localhost', '-CAfile', root.pem, *endpoint_options(suite, group), expected=response) as child:
            child.stdin.write(request)
            child.stdin.flush()
            sock, _ = listener.accept()
            with sock:
                sock.settimeout(TIMEOUT)
                reply = peer.server(hello(sock, peer))
                assert reply, peer.phase
                sock.sendall(peer.seal(reply, 0))
                ee = peer.extensions()
                assert peer.check_extensions(ee)
                cert = peer.certificate(leaf.der)
                assert peer.check_certificate(cert, local=True) == leaf.public
                cv = peer.sign(scheme, key)
                assert cv, peer.phase
                flight = ee + cert + cv
                # Deliberately fragment a Certificate across different records.
                sock.sendall(peer.seal(flight[:len(ee) + 9]))
                sock.sendall(peer.seal(flight[len(ee) + 9:]))
                sock.sendall(peer.control(20))
                messages = receive(sock, peer)
                kind, finished = next(messages)
                assert kind == 22 and peer.check_control(finished), (peer.phase, kind, finished[:10])
                incoming = bytearray()
                while len(incoming) < len(request):
                    kind, content = next(messages)
                    assert kind == 23
                    incoming.extend(content)
                assert incoming == request
                sock.sendall(peer.seal(response, 23))
                sock.sendall(peer.control(21))
                assert next(messages) == (21, b'\x01\x00')
                assert peer.phase == 8
    print('OpenSSL client / Jvav server', GROUPS[group], SUITES[suite], hex(scheme), 'verified certificate, application data and close_notify passed')


def check(lib, openssl, directory):
    pki = PKI(openssl, directory)
    groups = pki.run('list', '-tls-groups').decode().strip().lower().split(':')
    assert all(group.lower() in groups for group in GROUPS.values()), groups
    schemes = pki.run('list', '-tls-signature-algorithms').decode().strip().lower().split(':')
    root = pki.issue('Jvav interop CA', ca=True)
    suites = pki.run('ciphers', '-s', '-tls1_3', '-ciphersuites', ':'.join(SUITES.values())).decode().strip().split(':')
    for suite, group, algorithm, scheme in [(0x1301, 0x11ec, 'Ed25519', 0x0807), (0x1302, 0x11ed, 'P-384', 0x0503), (0x1303, 0x11eb, 'RSA', 0x0804), (0x1304, 0x11ec, 'Ed25519', 0x0807), (0x1305, 0x11ec, 'Ed25519', 0x0807), (0x1301, 0x0017, 'Ed25519', 0x0807), (0x1302, 0x0018, 'Ed25519', 0x0807), (0x1303, 0x001d, 'Ed25519', 0x0807)]:
        if SUITES[suite] not in suites and suite in (0x1304, 0x1305):
            print('OpenSSL does not advertise', SUITES[suite], 'skipping this TLS interop pair')
            continue
        leaf = pki.issue('localhost', root, algorithm=algorithm)
        jvav_client(lib, pki, root, leaf, suite, group, scheme)
        if scheme != 0x807:
            leaf = pki.issue('localhost', root)
        jvav_server(lib, pki, root, leaf, suite, group, 0x0807)
    for level, scheme in [(44, 0x904), (65, 0x905), (87, 0x906)]:
        if f'mldsa{level}' not in schemes:
            print(f'OpenSSL does not advertise TLS mldsa{level}, skipping this TLS signature interop pair')
            continue
        algorithm = f'ML-DSA-{level}'
        ca = pki.issue('ML-DSA interop CA', algorithm=algorithm, ca=True)
        leaf = pki.issue('localhost', ca, algorithm=algorithm)
        jvav_client(lib, pki, ca, leaf, 0x1301, 0x11ec, scheme)
        jvav_server(lib, pki, ca, leaf, 0x1301, 0x11ec, scheme)
