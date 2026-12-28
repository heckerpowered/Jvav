"""Compile and run both HTTP suites with every independent peer, preserving the evidence."""

import argparse
import hashlib
from importlib.metadata import version
import json
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

from udp_path import ECN_PATHS, FLIGHT_PATHS


HERE = Path(__file__).resolve().parent


def digest(path):
    with open(path, 'rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def test_digest():
    root = HERE.parent
    sources = [p for p in root.rglob('*') if p.suffix in {'.py', '.go', '.jvav'} or p.name in {'go.mod', 'go.sum'}]
    sources.append(root.parent / 'crypto' / 'rfc8448.json')
    fingerprints = {p.relative_to(root.parent).as_posix(): digest(p) for p in sources}
    return hashlib.sha256(json.dumps(fingerprints, sort_keys=True).encode()).hexdigest()


def run(directory, name, script, args):
    log = directory / (name + '.log')
    print(f'Running {name}, output in {log}', flush=True)
    with log.open('w') as output:
        result = subprocess.run([sys.executable, '-u', script, *args], stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        print('\n'.join(log.read_text(errors='replace').splitlines()[-20:]), file=sys.stderr)
        result.check_returncode()


def counts(directory, impaired_runs):
    # Each child already validates its own fresh report, including skips.
    # Keep the two h2spec runs separate since they exercise the same cases.
    results = {}
    for name in ('h2spec', 'h2spec-tls'):
        cases = ET.parse(directory / (name + '.xml')).findall('testsuite/testcase')
        results[name] = len(cases)
        for mode in ('sync', 'async'):
            client = (directory / f'{name}.{mode}.log').read_text(errors='replace')
            key = name.replace('h2spec', 'h2specd') + '-' + mode
            results[key] = int(re.search(r'(?m)^(\d+) tests, (\d+) passed,', client)[2])
    h3 = (directory / 'h3spec.log').read_text()
    results['h3spec'] = int(re.search(r'(?m)^(\d+) examples?,', h3)[1])
    output = (directory / 'multiplex.log').read_text()
    h2 = (directory / 'http2.log').read_text()
    results['h2_client_frames'] = int(re.search(r'(?m)^(\d+) independent HTTP/2 client frame sequences passed$', h2)[1])
    results['h3_client_frames'] = int(re.search(r'(?m)^(\d+) independent HTTP/3 client frame sequences passed$', output)[1])
    results['h2_server_fields'] = int(re.search(r'(?m)^(\d+) additional HTTP/2 server field sequences passed$', h2)[1])
    results['h3_wire_errors'] = int(re.search(r'(?m)^(\d+) HTTP/3 wire error codes passed$', output)[1])
    results['h3_request_errors'] = int(re.search(r'(?m)^(\d+) HTTP/3 request errors,', output)[1])
    if 'HTTP/2 unknown reset code, padded HEADERS and DATA, both windows and echo passed' not in h2:
        raise RuntimeError('missing HTTP/2 reset and padding checks')
    if 'HTTP/2 idle shutdown with first HEADERS in transit passed' not in h2:
        raise RuntimeError('missing HTTP/2 idle connection shutdown check')
    if 'QUIC DATA_BLOCKED, STREAM_DATA_BLOCKED and resumed offsets passed' not in output:
        raise RuntimeError('missing QUIC connection and stream credit checks')
    if 'HTTP/3 path routing and nonincreasing GOAWAY push IDs passed' not in output:
        raise RuntimeError('missing HTTP/3 path and GOAWAY checks')
    mixed = re.search(r'(?m)^libcurl HTTP/1\.1, HTTP/2 and HTTP/3 passed (\d+) echoes in parallel on one listener, reuse and shutdown$', output)
    if not mixed or int(mixed[1]) < 33 or 'QUIC pacing and batched ACK processing passed' not in output:
        raise RuntimeError('missing QUIC pacing or mixed protocol checks')
    results['mixed_echoes'] = int(mixed[1])
    for protocol in (2, 3):
        checks = re.search(rf'(?m)^(\d+) HTTP/{protocol} open upload checks passed ', output)
        if not checks or int(checks[1]) < 5:
            raise RuntimeError(f'missing HTTP/{protocol} open request stream checks')
        results[f'h{protocol}_open_uploads'] = int(checks[1])
    results['quic_frame_types_per_level'] = int(re.search(r'QUIC passed (\d+) frame types at each of four encryption levels', output)[1])
    results['quic_handshake'] = int(re.search(r'QUIC transport parameters and TLS negotiation passed (\d+) cases', output)[1])
    hpack = re.search(r'HPACK passed (\d+) external blocks and (\d+) independently decoded Jvav blocks', output)
    results['hpack_external'], results['hpack_jvav'] = int(hpack[1]), int(hpack[2])
    results['qpack_qif'] = int(re.search(r'QPACK passed (\d+) QIF sections', output)[1])
    dynamic = re.findall(r'(?m)^ls-qpack capacity \d+, blocked limit \d+: (\d+) sections, Jvav resumed (\d+), ls-qpack resumed (\d+)$', output)
    if not dynamic:
        raise RuntimeError('missing independent QPACK results')
    for key, column in zip(('qpack_cross', 'unblocked_jvav', 'unblocked_ls_qpack'), zip(*dynamic)):
        results[key] = sum(map(int, column))
    for role in ('client', 'server'):
        measurement = re.search(rf'(?m)^QUIC {role} MTU probe (\d+), dropped (\d+) oversized packets, received (\d+) after reduction to 1200$', output)
        if not measurement or not 1200 < int(measurement[1]) <= 1472 or min(int(measurement[2]), int(measurement[3])) < 1:
            raise RuntimeError(f'incomplete {role} path MTU test')
        results[f'{role}_mtu_probe_bytes'] = int(measurement[1])
    variants = re.findall(r'(?m)^QUIC (client|server) ECN (\w+) passed,', output)
    expected = {(role, mode) for role in ('client', 'server') for mode in ECN_PATHS}
    if set(variants) != expected or len(variants) != len(expected):
        raise RuntimeError('incomplete ECN path checks')
    results['ecn_paths'] = len(variants)
    flights = re.findall(r'(?m)^QUIC (client|server) flight ([a-z-]+) passed,', output)
    expected = {(role, mode) for role in ('client', 'server') for mode in FLIGHT_PATHS}
    if set(flights) != expected or len(flights) != len(expected):
        raise RuntimeError('incomplete QUIC flight checks')
    results['flight_paths'] = len(flights)
    preferred = re.findall(r'(?m)^aioquic preferred address (\S+) to (\S+) (\w+),', output)
    hosts = ('127.0.0.1', '::1')
    expected = {(source, target, mode) for source in hosts for target in hosts for mode in ('migrate', 'retry', 'timeout')}
    if set(preferred) != expected or len(preferred) != len(expected):
        raise RuntimeError('incomplete preferred address checks')
    results['preferred_paths'] = len(preferred)
    results['impaired_transfers'] = len(re.findall(r'(?m)^UDP drops ', output))
    if results['impaired_transfers'] != 2 * impaired_runs:
        raise RuntimeError('incomplete impaired UDP run')
    return results


def peer_limits(directory):
    tls = directory / 'tls.log'
    if not tls.exists():
        return []
    # The standalone TLS suite discovers provider capabilities at run time.
    # Keep any omitted pair visible even if another provider covered it.
    return [line for line in tls.read_text().splitlines() if 'skipping this TLS' in line]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('compiler', type=Path)
    parser.add_argument('-O', choices='0123sz', default='0')
    parser.add_argument('--openssl', default='openssl')
    parser.add_argument('--go', default='go')
    parser.add_argument('--h2spec', default='h2spec')
    parser.add_argument('--h2specd', default='h2specd')
    parser.add_argument('--h3spec', default='h3spec')
    parser.add_argument('--gnutls', type=Path, required=True, help='libgnutls shared library')
    parser.add_argument('--hpack-corpus', type=Path, required=True)
    parser.add_argument('--qpack-corpus', type=Path, required=True)
    parser.add_argument('--output', type=Path, default=Path('build/http-reports'), help='parent directory for fresh reports')
    parser.add_argument('--impaired-runs', type=int, default=1)
    parser.add_argument('--regressions', action='store_true', help='also run the existing TLS and HTTP/1 application suites')
    args = parser.parse_args()
    if not __debug__ or args.impaired_runs < 1:
        parser.error('enable Python assertions and use a positive --impaired-runs')
    inputs = {'compiler': args.compiler, 'gnutls': args.gnutls, 'hpack': args.hpack_corpus, 'qpack': args.qpack_corpus}
    for name in ('openssl', 'go', 'h2spec', 'h2specd', 'h3spec'):
        command = getattr(args, name)
        resolved = shutil.which(command)
        if not resolved:
            parser.error(f'missing {name} executable {command}')
        inputs[name] = Path(resolved)
    for path in inputs.values():
        if not path.is_file():
            parser.error(f'missing input {path}')
    hashes = {name: digest(path) for name, path in inputs.items()}
    hashes['tests'] = test_digest()
    packages = {name: version(name) for name in ('aioquic', 'pylsqpack', 'curl-cffi')}
    args.output.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix='http-O' + args.O + '-', dir=args.output)).resolve()
    print(f'Reports in {directory}', flush=True)
    report = directory / 'summary.json'
    data = dict(platform=platform.platform(), python=platform.python_version(), optimization=args.O, packages=packages, sha256=hashes, passed=[], status='running')
    for name in ('openssl', 'go'):
        data[name] = subprocess.check_output([inputs[name], 'version'], text=True).strip()
    common = [args.compiler, '-O', args.O, '--openssl', args.openssl]
    suites = [
        ('http2', HERE / 'verify_h2.py', [*common, '--h2spec', args.h2spec, '--h2specd', args.h2specd, '--report', directory / 'h2spec.xml', '--tls-report', directory / 'h2spec-tls.xml', '--gnutls', args.gnutls]),
        ('multiplex', HERE / 'verify_multiplex.py', [*common, '--go', args.go, '--aioquic', '--curl', '--h3spec', args.h3spec, '--h3spec-report', directory / 'h3spec.log', '--hpack-corpus', args.hpack_corpus, '--qpack-corpus', args.qpack_corpus, '--impaired-runs', str(args.impaired_runs)]),
    ]
    if args.regressions:
        suites.extend([('tls', HERE.parent / 'verify.py', common), ('applications', HERE / 'verify.py', common)])
    try:
        for name, script, params in suites:
            data['running'] = name
            report.write_text(json.dumps(data, indent=2) + '\n')
            run(directory, name, script, params)
            changed = [key for key, path in inputs.items() if digest(path) != hashes[key]]
            if test_digest() != hashes['tests']:
                changed.append('tests')
            if changed:
                raise RuntimeError(f"inputs changed during this run: {', '.join(changed)}")
            data['passed'].append(name)
            del data['running']
        data['counts'] = counts(directory, args.impaired_runs)
        gnutls = (directory / 'http2.log').read_text()
        groups = re.findall(r'(?m)^GnuTLS TLS_AES_128_CCM_8_SHA256 ([A-Z0-9-]+), KeyUpdate, ALPN h2, GOAWAY and close_notify passed in both directions$', gnutls)
        if 'X25519' not in groups:
            raise RuntimeError('missing GnuTLS CCM_8 interoperability evidence')
        data['gnutls_ccm8_groups'] = groups
        data['peer_limits'] = peer_limits(directory)
        for limitation in data['peer_limits']:
            print(limitation, flush=True)
            if 'TLS_AES_128_CCM_8_SHA256' not in limitation or 'X25519-MLKEM768' not in groups:
                raise RuntimeError('missing an independent peer for a TLS regression case. For CCM_8, supply GnuTLS with X25519-MLKEM768 support')
            print('GnuTLS passed the X25519-MLKEM768 CCM_8 exchange in both roles', flush=True)
        data['status'] = 'passed'
    except BaseException:
        data['status'] = 'failed'
        raise
    finally:
        report.write_text(json.dumps(data, indent=2) + '\n')
    print(f"Passed {', '.join(data['passed'])} {data['counts']}")


if __name__ == '__main__':
    main()
