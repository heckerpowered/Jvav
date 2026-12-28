"""Exercise native HTTP/2 and HTTP/3, then check both directions against independent peers."""

import argparse
import os
from pathlib import Path
import re
import select
import socket
import subprocess
import tempfile
import time

from verify import PKI, build, endpoint_options, process
from udp_path import ECN_PATHS, FLIGHT_PATHS, RETRY_PATHS, udp_path


def interop(work, app, peer, flow=False, path=None):
    env = dict(os.environ)
    env.pop("JVAV_TEST_PEER", None)
    env.pop("JVAV_TEST_FLOW", None)
    if flow:
        env["JVAV_TEST_FLOW"] = "1"
    timeout = 200 if flow else 50
    if path is not None and (path not in FLIGHT_PATHS or path in RETRY_PATHS):
        env["JVAV_TEST_RETRY"] = "1"
    else:
        env.pop("JVAV_TEST_RETRY", None)
    with subprocess.Popen([peer], cwd=work, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as server:
        try:
            port = int(server.stdout.readline())
            with udp_path(port, path, 0) as udp:
                subprocess.run([app], cwd=work, env=dict(env, JVAV_TEST_PEER=str(port), JVAV_TEST_UDP=str(udp)), timeout=timeout, check=True)
        finally:
            server.stdin.close()
    with subprocess.Popen([app], cwd=work, env=env, stdout=subprocess.PIPE, text=True) as server:
        try:
            port = int(server.stdout.readline())
            with udp_path(port, path, 1) as udp:
                subprocess.run([peer, str(port), str(udp)], cwd=work, env=env, timeout=timeout, check=True)
            if server.wait(timeout=12):
                raise RuntimeError("Jvav server failed during shutdown")
        finally:
            if server.poll() is None:
                server.terminate()


def cookie_retry(work, app, openssl, leaf):
    # s_server -stateless issues a cookie before accepting a key share.
    marker = 'cf21ad74e59a6111be1d8c021e65b891c2a211167abb8c5e079e09e2c8a8339c'
    for suite, mode in ((0x1301, 'sync'), (0x1301, 'async'), (0x1302, 'sync'), (0x1302, 'async')):
        trace = work / f'cookie-{suite}-{mode}.log'
        with socket.socket() as reserve:
            reserve.bind(('127.0.0.1', 0))
            port = reserve.getsockname()[1]
        env = dict(os.environ, JVAV_COOKIE_PORT=str(port), JVAV_COOKIE_MODE=mode)
        env.pop('JVAV_COOKIE_SHA384', None)
        if suite == 0x1302:
            env['JVAV_COOKIE_SHA384'] = '1'
        with process(openssl, 's_server', '-accept', f'127.0.0.1:{port}', '-naccept', '1', '-stateless', '-msg', '-msgfile', trace, '-cert', leaf.pem, '-key', leaf.key, *endpoint_options(suite, 0x11ec)) as server:
            # OpenSSL's built-in web server skips the stateless accept path.
            time.sleep(0.25)
            with subprocess.Popen([app], cwd=work, env=env) as client:
                try:
                    request = bytearray()
                    while not request.endswith(b'\r\n\r\n'):
                        if not select.select([server.stdout], [], [], 10)[0]:
                            raise TimeoutError(f'no HTTP request after TLS cookie (client {client.poll()})')
                        chunk = os.read(server.stdout.fileno(), 4096)
                        if not chunk or len(request) > 65536:
                            raise RuntimeError('incomplete request after TLS cookie')
                        request.extend(chunk)
                    assert request.startswith(b'GET / HTTP/1.1\r\n')
                    server.stdin.write(b'HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nok')
                    server.stdin.flush()
                    if client.wait(timeout=10):
                        raise RuntimeError('cookie retry client failed')
                finally:
                    if client.poll() is None:
                        client.terminate()
        messages = trace.read_text()
        count = ''.join(messages.split()).lower().count(marker)
        if count != 1:
            raise RuntimeError(f'expected one {mode} HelloRetryRequest for TLS suite {suite:#x}, saw {count} markers in {messages.count("ServerHello")} server and {messages.count("ClientHello")} client hellos')
    print('OpenSSL cookie retries passed for synchronous and asynchronous SHA-256 and SHA-384 handshakes', flush=True)


def hello_retry(work, app, peer):
    env = dict(os.environ, JVAV_TEST_P256='1', JVAV_TEST_RETRY='1')
    with subprocess.Popen([app], cwd=work, env=env, stdout=subprocess.PIPE, text=True) as server:
        try:
            port = int(server.stdout.readline())
            subprocess.run([peer, 'hrr', str(port)], cwd=work, timeout=45, check=True)
            if server.wait(timeout=12):
                raise RuntimeError('key share retry server failed during shutdown')
        finally:
            if server.poll() is None:
                server.terminate()


def alternatives(work, app, peer):
    with subprocess.Popen([peer, 'alternatives'], cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as server:
        try:
            port = int(server.stdout.readline())
            subprocess.run([app], cwd=work, env=dict(os.environ, JVAV_ALT_TCP=str(port)), timeout=50, check=True)
            server.stdin.close()
            if server.wait(timeout=10):
                raise RuntimeError('alternative service peer failed')
        finally:
            if server.poll() is None:
                server.terminate()


def stream_credit(work, app, peer):
    with subprocess.Popen([peer, 'credit'], cwd=work, stdout=subprocess.PIPE, text=True) as server:
        try:
            first, second = server.stdout.readline().split()
            env = dict(os.environ, JVAV_H3_ZERO=first, JVAV_H3_ONE=second)
            subprocess.run([app], cwd=work, env=env, timeout=35, check=True)
            output, _ = server.communicate(timeout=10)
            if server.returncode:
                raise RuntimeError('HTTP/3 stream credit peer failed')
            print(output, end='')
        finally:
            if server.poll() is None:
                server.terminate()


def responses(work, app, peer):
    with subprocess.Popen([peer, 'responses'], cwd=work, stdout=subprocess.PIPE, text=True) as server:
        try:
            port, modes = server.stdout.readline().split()
            env = dict(os.environ, JVAV_H3_PORT=port, JVAV_H3_MODES=modes)
            subprocess.run([app], cwd=work, env=env, timeout=120, check=True)
            output, _ = server.communicate(timeout=20)
            if server.returncode:
                raise RuntimeError('HTTP/3 independent response checks failed')
            print(output, end='')
        finally:
            if server.poll() is None:
                server.terminate()


def check_h3spec(work, app, h3spec, report):
    # h3spec 0.1.15 offers X25519 and uses its command-line host as SNI.
    # Use a DNS name and the same loopback address family as the peer.
    family = socket.getaddrinfo("localhost", 443, type=socket.SOCK_DGRAM)[0][0]
    env = dict(os.environ, JVAV_TEST_H3SPEC="6" if family == socket.AF_INET6 else "4")
    for key in ("JVAV_TEST_PEER", "JVAV_TEST_RETRY", "JVAV_H3_MODES"):
        env.pop(key, None)
    with subprocess.Popen([app], cwd=work, env=env, stdout=subprocess.PIPE, text=True) as server:
        try:
            port = int(server.stdout.readline())
            # This ephemeral certificate is trusted only by the local fixtures.
            # h3spec cannot load a per-run CA. Never change the system store.
            result = subprocess.run([h3spec, "localhost", str(port), "-n", "-t", "5000"], capture_output=True, text=True, timeout=480)
            output = result.stdout + result.stderr
            report.write_text(output)
            summary = re.search(r"(?m)^(\d+) examples?, (\d+) failures?(?:, (\d+) pending)?\s*$", output)
            if result.returncode or not summary or int(summary[1]) < 86 or int(summary[2]) or int(summary[3] or 0):
                raise RuntimeError(f"h3spec failed or left pending cases. See {report}\n{output[-2000:]}")
            print(f"h3spec passed {summary[1]} examples with no pending cases", flush=True)
        finally:
            if server.poll() is None:
                server.terminate()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('compiler', type=Path)
    parser.add_argument('-O', choices='0123sz', default='0')
    parser.add_argument('--openssl', default='openssl')
    parser.add_argument('--go', default='go')
    parser.add_argument('--impaired-runs', type=int, default=1, help='repeat the two-way Retry, loss and rebinding test')
    parser.add_argument('--hpack-corpus', type=Path, help='http2jp/hpack-test-case source tar.gz')
    parser.add_argument('--qpack-corpus', type=Path, help='qpackers/qifs source tar.gz')
    parser.add_argument('--aioquic', action='store_true', help='run the aioquic HTTP/3, ACK_ECN and live ls-qpack peers in this Python environment')
    parser.add_argument('--curl', action='store_true', help='verify strict HTTP/2 and HTTP/3 with curl-cffi using nghttp2, ngtcp2 and nghttp3')
    parser.add_argument('--h3spec', help='run the full external h3spec suite against the Jvav server')
    parser.add_argument('--h3spec-report', type=Path, help='save h3spec output (default h3spec.log)')
    args = parser.parse_args()
    if args.impaired_runs < 1:
        parser.error('--impaired-runs must be positive')
    if args.h3spec_report and not args.h3spec:
        parser.error('--h3spec-report requires --h3spec')
    if not __debug__:
        parser.error('run Python without -O so test assertions are enabled')
    with tempfile.TemporaryDirectory(prefix='jvav-http-') as directory:
        work = Path(directory)
        pki = PKI(args.openssl, work)
        root = pki.issue('Root', ca=True)
        leaf = pki.issue('localhost', root)
        (work / 'root.pem').write_bytes(root.pem.read_bytes())
        (work / 'leaf.pem').write_bytes(leaf.pem.read_bytes())
        (work / 'seed.bin').write_bytes(pki.run('pkey', '-in', leaf.key, '-outform', 'DER')[-32:])
        for name in ('hello_messages', 'qpack', 'quic_recovery', 'quic_packet', 'quic_parameters', 'quic_datagram', 'quic_ids', 'quic_frames', 'quic_levels', 'quic_early', 'multiplex'):
            subprocess.run([build(args, work, name)], cwd=work, check=True, timeout=90)
            print(f'{name} passed', flush=True)
        cookie_retry(work, build(args, work, 'hello_retry'), args.openssl, leaf)
        peer = work / ('peer.exe' if os.name == 'nt' else 'peer')
        subprocess.run([args.go, 'build', '-mod=readonly', '-o', peer, '.'], cwd=Path(__file__).parent / 'peer', check=True)
        if args.hpack_corpus or args.qpack_corpus:
            corpus = build(args, work, 'field_corpus')
            for codec, archive in [('hpack', args.hpack_corpus), ('qpack', args.qpack_corpus)]:
                if archive:
                    subprocess.run([peer, codec, corpus, archive.resolve()], cwd=work, timeout=240, check=True)
        if args.aioquic:
            from qpack_cross import check_dynamic
            check_dynamic(build(args, work, 'qpack_peer'), args.qpack_corpus)
        app = build(args, work, 'http_peer')
        if args.h3spec:
            check_h3spec(work, app, args.h3spec, args.h3spec_report or Path('h3spec.log'))
        if args.curl:
            from curl_peer import check_curl
            check_curl(work, app)
        if args.aioquic:
            import asyncio
            from h3_aioquic import check_aioquic
            from quic_ecn import check_ecn
            check_ecn(work, app)
            asyncio.run(check_aioquic(work, app, leaf))
            for mode in FLIGHT_PATHS:
                interop(work, app, peer, path=mode)
        hello_retry(work, app, peer)
        stream_credit(work, app, peer)
        alternatives(work, app, peer)
        responses(work, app, peer)
        interop(work, app, peer, flow=True)
        interop(work, app, peer, path='mtu')
        for mode in ECN_PATHS:
            interop(work, app, peer, path=mode)
        for _ in range(args.impaired_runs):
            interop(work, app, peer, path='impaired')
        print(f'{2 * args.impaired_runs} impaired UDP transfers passed', flush=True)


if __name__ == '__main__':
    main()
