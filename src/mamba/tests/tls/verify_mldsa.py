"""Pure ML-DSA interoperability with a local OpenSSL 3.5+ installation."""

import ctypes as c
import hashlib
import json
from pathlib import Path
import subprocess


def check_acvp(lib):
    # usnistgov/ACVP-Server, gen-val/json-files/ML-DSA-keyGen-FIPS204. Each row holds
    # SHA-256 of the decoded pk and sk from expectedResults.json, keyed by tcId.
    lib.dsa_keygen.argtypes = [c.c_void_p, c.c_size_t, c.c_void_p, c.c_size_t, c.c_void_p]
    sizes = {'ML-DSA-44': (1312, 2560), 'ML-DSA-65': (1952, 4032), 'ML-DSA-87': (2592, 4896)}
    cases = json.loads(Path(__file__).with_name('mldsa_keygen.json').read_text())
    assert len(cases) == 75
    for case in cases:
        np, ns = sizes[case['parameterSet']]
        pk, sk = c.create_string_buffer(np), c.create_string_buffer(ns)
        assert lib.dsa_keygen(pk, np, sk, ns, bytes.fromhex(case['seed']))
        assert hashlib.sha256(pk.raw).hexdigest() == case['pkSHA256'], case['tcId']
        assert hashlib.sha256(sk.raw).hexdigest() == case['skSHA256'], case['tcId']
    print('NIST ACVP FIPS 204 key generation passed for', len(cases), 'vectors')


def check(lib, openssl, directory):
    def run(*args):
        return subprocess.run([openssl, *args], check=True, capture_output=True).stdout

    ptr, size = c.c_void_p, c.c_size_t
    lib.dsa_keygen.argtypes = [ptr, size, ptr, size, ptr]
    lib.dsa_sign.argtypes = [ptr, size, ptr, size, ptr, size, ptr, size, ptr]
    lib.dsa_verify.argtypes = [ptr, size, ptr, size, ptr, size, ptr, size]
    seed = bytes(range(32))
    msg = bytes(range(256)) * 2
    data = Path(directory, 'message')
    data.write_bytes(msg)
    for level, np, ns, nz in [(44, 1312, 2560, 2420), (65, 1952, 4032, 3309), (87, 2592, 4896, 4627)]:
        name = f'ML-DSA-{level}'
        key = Path(directory, name + '.pem')
        run('genpkey', '-algorithm', name, '-pkeyopt', 'hexseed:' + seed.hex(), '-out', key)
        public = run('pkey', '-in', key, '-pubout', '-outform', 'DER')[-np:]
        pk, sk, sig = (c.create_string_buffer(n) for n in (np, ns, nz))
        assert not lib.dsa_keygen(pk, np, sk, ns - 1, seed)
        assert lib.dsa_keygen(pk, np, sk, ns, seed)
        assert pk.raw == public, (name, 'keygen')
        for context in (b'', b'Jvav\x00TLS', bytes(range(255))):
            params = ['-rawin', '-inkey', key, '-in', data]
            if context:
                params.extend(['-pkeyopt', 'hexcontext-string:' + context.hex()])
            expected = run('pkeyutl', '-sign', *params, '-pkeyopt', 'deterministic:1')
            args = (msg, len(msg), context, len(context))
            assert lib.dsa_verify(expected, nz, pk, np, *args), (name, 'OpenSSL signature')
            assert lib.dsa_sign(sig, nz, sk, ns, *args, bytes(32))
            assert sig.raw == expected, (name, 'deterministic signature')
            assert lib.dsa_sign(sig, nz, sk, ns, *args, seed)
            assert sig.raw != expected and lib.dsa_verify(sig, nz, pk, np, *args)
            signature = Path(directory, 'signature')
            signature.write_bytes(sig.raw)
            run('pkeyutl', '-verify', *params, '-sigfile', signature)
            assert not lib.dsa_verify(sig, nz - 1, pk, np, *args)
            assert not lib.dsa_verify(sig, nz, pk, np, msg, 3, context, len(context))
            assert not lib.dsa_verify(sig, nz, pk, np, msg, len(msg), b'!', 1)
            bad = sig.raw[:-1] + b'\xff'
            assert not lib.dsa_verify(bad, nz, pk, np, *args)
        saved = sig.raw
        assert not lib.dsa_sign(sig, nz, sk, ns, msg, len(msg), bytes(256), 256, seed)
        assert not lib.dsa_sign(sig, nz, sk.raw[:128] + b'\xff' + sk.raw[129:], ns, *args, seed)
        assert sig.raw == saved
        print(name, 'key generation, signing, verification and invalid inputs passed')
