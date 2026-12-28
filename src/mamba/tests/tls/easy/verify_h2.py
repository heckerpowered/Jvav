"""Run the built-in HTTP/2 client/server, RFC 7541 examples and h2spec strict mode."""

import argparse
from contextlib import closing
import http.client
import os
import re
import secrets
import shutil
from pathlib import Path
import subprocess
import tempfile
import xml.etree.ElementTree as ET

from verify import PKI, build
from h2_frames import check_client, check_closed, check_fields, check_reset_and_padding, check_shutdown, check_window


def check_h2specd(exe, binary, report, mode, leaf=None):
    # h2specd launches one client for each test, appending its loopback
    # URL to --exec. It returns zero even on failed assertions and does
    # not implement --junit-report, so check the actual client summary.
    path = shutil.which(binary)
    if not path:
        raise FileNotFoundError(binary)
    command = [Path(path).resolve(), '-h', '127.0.0.1', '-S', '-o', '1', '-e', f'./{exe.name} {mode}']
    env = dict(os.environ)
    if leaf:
        command.extend(['-t', '-c', leaf.pem, '-k', leaf.key])
        env['GODEBUG'] = (env.get('GODEBUG', '') + ',tlsmlkem=1').lstrip(',')
    # The tool binds a contiguous range rather than individual port-zero
    # listeners. Retry only a bind conflict before any case can run.
    for _ in range(5):
        port = 20000 + secrets.randbelow(20000)
        result = subprocess.run([*command, '-f', str(port)], cwd=exe.parent, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=200)
        output = result.stdout.decode(errors='replace').replace('\r', '')
        if 'address already in use' not in output or 'Generic tests' in output:
            break
    report.write_bytes(result.stdout)
    summary = re.search(r'(?m)^(\d+) tests, (\d+) passed, (\d+) skipped, (\d+) failed$', output)
    if result.returncode or not summary or int(summary[1]) < 57 or summary[1] != summary[2] or int(summary[3]) or int(summary[4]):
        raise RuntimeError(f'h2specd failed or skipped tests. See {report}')
    print(f'h2specd {mode} {"TLS" if leaf else "cleartext"} passed {summary[1]} cases without skips', flush=True)


def run_h2spec(h2spec, port, report, tls=False):
    env = dict(os.environ)
    cmd = [h2spec, '-h', '127.0.0.1', '-p', str(port), '-S', '-o', '5']
    if tls:
        # h2spec's go.mod targets Go 1.12. With a modern Go toolchain,
        # opt into the hybrid group explicitly. -k is local to this peer.
        env['GODEBUG'] = (env.get('GODEBUG', '') + ',tlsmlkem=1').lstrip(',')
        cmd.extend(['-t', '-k'])
    # Parse a newly written report even when a previous run used this path.
    with tempfile.TemporaryDirectory(prefix='h2spec-') as directory:
        fresh = Path(directory, 'result.xml')
        result = subprocess.run([*cmd, '-j', fresh], env=env, timeout=420)
        if fresh.exists():
            Path(report).write_bytes(fresh.read_bytes())
        result.check_returncode()
        suites = ET.parse(fresh).getroot().findall('testsuite')
    count = sum(int(suite.get('tests')) for suite in suites)
    if any(int(suite.get(key, 0)) for suite in suites for key in ('failures', 'errors', 'skipped')):
        raise RuntimeError(f'h2spec failed or skipped cases. See {report}')
    if count < 147 or any(int(suite.get('tests')) != len(suite.findall('testcase')) for suite in suites):
        raise RuntimeError(f'incomplete h2spec report {report}')
    print(f'h2spec passed {count} cases with no skips', flush=True)


def check_tls_server(exe, h2spec, report, openssl):
    with subprocess.Popen([exe], env=dict(os.environ, JVAV_H2_TLS="1"), cwd=exe.parent, stdout=subprocess.PIPE, text=True) as server:
        try:
            port = int(server.stdout.readline())
            run_h2spec(h2spec, port, report, tls=True)
            # Independently check the fixture CA and the server's IP SAN.
            request = b'GET /stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n'
            args = [openssl, 's_client', '-quiet', '-connect', f'127.0.0.1:{port}', '-alpn', 'http/1.1', '-tls1_3', '-groups', 'X25519MLKEM768', '-verify_return_error', '-verify_ip', '127.0.0.1', '-CAfile', 'root.pem']
            response = subprocess.run(args, cwd=exe.parent, input=request, capture_output=True, timeout=15)
            if response.returncode or not response.stdout.startswith(b'HTTP/1.1 200'):
                raise RuntimeError(f'HTTP/2 test fixture shutdown failed {response.stderr!r}')
            if server.wait(timeout=10):
                raise RuntimeError('HTTP/2 TLS server failed at shutdown')
        finally:
            if server.poll() is None:
                server.terminate()


def check_server(exe, h2spec, report):
    with subprocess.Popen([exe], stdout=subprocess.PIPE, text=True) as server:
        port = None
        try:
            port = int(server.stdout.readline())
            check_fields(port)
            check_closed(port)
            check_reset_and_padding(port)
            check_window(port)
            run_h2spec(h2spec, port, report)
            check_shutdown(port)
            server.wait(timeout=10)
        finally:
            if port is not None and server.poll() is None:
                try:
                    with closing(http.client.HTTPConnection('127.0.0.1', port, timeout=5)) as peer:
                        peer.request('GET', '/stop')
                        peer.getresponse().read()
                    server.wait(timeout=10)
                finally:
                    if server.poll() is None:
                        server.terminate()
        if server.returncode:
            raise RuntimeError(f'HTTP/2 test server returned {server.returncode}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('compiler', type=Path)
    parser.add_argument('--h2spec', default='h2spec')
    parser.add_argument('--h2specd', help='run the independent sync and async HTTP/2 client suite')
    parser.add_argument('--report', default='h2spec.xml', type=Path)
    parser.add_argument('--tls-report', type=Path, help='repeat the strict suite over TLS and save a separate JUnit report')
    parser.add_argument('--gnutls', type=Path, help='optional libgnutls path for an independent TLS 1.3 CCM_8 HTTP/2 peer on POSIX')
    parser.add_argument('--openssl', default='openssl')
    parser.add_argument('-O', choices='0123sz', default='0')
    args = parser.parse_args()
    if args.tls_report and args.report.with_suffix('').resolve() == args.tls_report.with_suffix('').resolve():
        parser.error('the cleartext and TLS reports require different paths')
    if not __debug__:
        parser.error('run Python without -O so test assertions are enabled')
    with tempfile.TemporaryDirectory(prefix='jvav-h2-') as directory:
        work = Path(directory)
        pki = PKI(args.openssl, work)
        root = pki.issue('Root', ca=True)
        leaf = pki.issue('localhost', root)
        (work / 'root.pem').write_bytes(root.pem.read_bytes())
        (work / 'leaf.pem').write_bytes(leaf.pem.read_bytes())
        (work / 'seed.bin').write_bytes(pki.run('pkey', '-in', leaf.key, '-outform', 'DER')[-32:])
        for name in ('hpack', 'h2_client'):
            subprocess.run([build(args, work, name)], cwd=work, check=True, timeout=90)
        client = build(args, work, 'h2_wire')
        check_client(client)
        if args.h2specd:
            for mode in ('sync', 'async'):
                check_h2specd(client, args.h2specd, args.report.with_suffix(f'.{mode}.log'), mode)
                if args.tls_report:
                    check_h2specd(client, args.h2specd, args.tls_report.with_suffix(f'.{mode}.log'), mode, leaf)
        server = build(args, work, 'h2_server')
        check_server(server, args.h2spec, args.report)
        if args.gnutls:
            from h2_gnutls import check_gnutls
            check_gnutls(args.gnutls, client, server, root, leaf)
        if args.tls_report:
            check_tls_server(server, args.h2spec, args.tls_report, args.openssl)


if __name__ == '__main__':
    main()
