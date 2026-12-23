"""Build and run the embedded TLS, DNS, X.509 and ML-DSA tests on macOS or Linux."""

import argparse
import ctypes as c
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from peer import bind
import verify_dns
import verify_handshake
import verify_mldsa
import verify_openssl
import verify_record
import verify_x509


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('compiler', type=Path)
    parser.add_argument('-O', choices='0123sz', default='2')
    parser.add_argument('--openssl', default=os.getenv('OPENSSL', 'openssl'), help='OpenSSL command with ML-DSA and RFC 10024 group support')
    parser.add_argument('--vectors-only', action='store_true', help='only checked-in vectors and record checks, without sockets or OpenSSL')
    args = parser.parse_args()
    if not __debug__:
        parser.error('run Python without -O so that test assertions are enabled')
    sources = sorted(Path(__file__).resolve().parent.glob('*.jvav'))
    with tempfile.TemporaryDirectory(prefix='jvav-tls-') as directory:
        obj = Path(directory, 'peer.o')
        library = Path(directory, 'peer.so')
        subprocess.run([args.compiler.resolve(), '-c', '-O' + args.O, *sources, '-o', obj], check=True)
        shared = '-dynamiclib' if sys.platform == 'darwin' else '-shared'
        subprocess.run(['cc', shared, obj, '-o', library], check=True)
        lib = c.CDLL(str(library))
        bind(lib)
        verify_record.check(lib)
        verify_mldsa.check_acvp(lib)
        if args.vectors_only:
            return
        print(subprocess.check_output([args.openssl, 'version'], text=True).strip())
        verify_dns.check(lib)
        for module in (verify_mldsa, verify_x509, verify_handshake, verify_openssl):
            with tempfile.TemporaryDirectory(dir=directory) as work:
                module.check(lib, args.openssl, work)


if __name__ == '__main__':
    main()
