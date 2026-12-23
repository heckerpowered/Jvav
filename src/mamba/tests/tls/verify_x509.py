"""Short-lived, private test PKI. No operating system trust store is read or changed."""

import ctypes as c
from dataclasses import dataclass
import ipaddress
from pathlib import Path
import subprocess
import time


@dataclass
class Certificate:
    key: Path
    pem: Path
    der: bytes
    public: bytes


class PKI:
    def __init__(self, openssl, directory):
        self.openssl = openssl
        self.directory = Path(directory)
        self.serial = 0

    def run(self, *args):
        result = subprocess.run([self.openssl, *args], capture_output=True, timeout=30)
        if result.returncode:
            raise RuntimeError(result.stderr.decode())
        return result.stdout

    def issue(self, name, issuer=None, algorithm='Ed25519', ca=False, depth=1, san='DNS:localhost,DNS:*.example.test,IP:127.0.0.1,IP:::1', usage=None, eku='serverAuth', extra='', options=()):
        self.serial += 1
        stem = self.directory / f'cert{self.serial}'
        key, pem, request, config = (stem.with_suffix(suffix) for suffix in ('.key', '.pem', '.csr', '.cnf'))
        if algorithm.startswith('P-'):
            generate = ['-algorithm', 'EC', '-pkeyopt', 'ec_paramgen_curve:' + algorithm]
        else:
            generate = ['-algorithm', algorithm]
        self.run('genpkey', *generate, '-out', key)
        self.run('req', '-new', '-key', key, '-subj', f'/CN={name}', '-out', request)
        constraint = f'CA:TRUE,pathlen:{depth}' if ca else 'CA:FALSE'
        if usage is None:
            usage = 'keyCertSign,cRLSign' if ca else 'digitalSignature'
        extensions = [f'basicConstraints=critical,{constraint}', f'keyUsage=critical,{usage}']
        if not ca:
            extensions.append(f'extendedKeyUsage={eku}')
            if san:
                extensions.append(f'subjectAltName={san}')
        config.write_text('\n'.join([*extensions, extra, '']))
        signer = ['-CA', issuer.pem, '-CAkey', issuer.key] if issuer else ['-signkey', key]
        self.run('x509', '-req', '-in', request, *signer, '-days', '2', '-set_serial', str(self.serial), '-extfile', config, *options, '-out', pem)
        der = self.run('x509', '-in', pem, '-outform', 'DER')
        public = self.run('pkey', '-in', key, '-pubout', '-outform', 'DER')
        return Certificate(key, pem, der, public)


def check(lib, openssl, directory):
    ptr, size = c.c_void_p, c.c_size_t
    lib.validate_chain.argtypes = [ptr, size, ptr, size, ptr, size, c.c_int, c.c_int64]
    lib.x509_check_signature.argtypes = [ptr, size, c.c_uint16, ptr, size, ptr, size, c.c_int]
    lib.pem_decode.argtypes = [ptr, size, ptr, size]
    lib.pem_decode.restype = size
    pki = PKI(openssl, directory)
    root = pki.issue('root', ca=True)
    issuer = pki.issue('issuing CA', root, ca=True, depth=0)
    leaf = pki.issue('ignored.test', issuer)
    chain = leaf.der + issuer.der

    def decode(pem, capacity=None):
        buffer = c.create_string_buffer(len(pem) if capacity is None else capacity)
        used = lib.pem_decode(buffer, len(buffer), pem, len(pem))
        return buffer.raw[:used]

    pem = leaf.pem.read_bytes() + b'\n# Intermediate\n' + issuer.pem.read_bytes()
    assert decode(pem) == chain
    assert decode(pem.replace(b'\n', b'\r\n')) == chain
    assert decode(pem.rstrip().replace(b'\n', b'\r')) == chain
    assert not decode(pem, len(chain) - 1)
    assert not decode(pem[:-10])
    assert not decode(pem.replace(b'END CERTIFICATE', b'END PUBLIC KEY'))
    assert not decode(pem + leaf.key.read_bytes())
    for invalid in (b'MAMCAQF=', b'MAMCAQE', b'MAMCAQE==', b'!!!!', b'AAAA', b'MAMCAQEwAwIBAQ=='):
        assert not decode(b'-----BEGIN CERTIFICATE-----\n' + invalid + b'\n-----END CERTIFICATE-----\n')

    def validate(code, data=chain, anchors=root.der, host=b'localhost', ip=False, delta=0):
        result = lib.validate_chain(data, len(data), anchors, len(anchors), host, len(host), ip, int(time.time()) + delta)
        assert result == code, (result, code, len(data), host, delta)

    validate(0)
    validate(0, decode(pem), decode(root.pem.read_bytes()))
    validate(0, chain + root.der)
    validate(0, host=b'WWW.Example.TEST')
    for addr in ('127.0.0.1', '::1'):
        validate(0, host=ipaddress.ip_address(addr).packed, ip=True)
    for name in (b'ignored.test', b'example.test', b'x.y.example.test', b'*.example.test', b'127.0.0.1', b'localhost\x00'):
        validate(4, host=name)
    validate(4, host=bytes(4), ip=True)
    validate(2, delta=-86400)
    validate(2, delta=3 * 86400)
    validate(8, leaf.der)
    validate(8, chain + root.der, anchors=b'')
    other = pki.issue('root', ca=True)
    # A server may include a cross-signed copy of the trusted CA, as on google.com.
    # Keep its subject and key, but issue the certificate under a different parent.
    bridge = pki.issue('Bridge CA', ca=True, depth=3)

    def cross_signed(ca):
        return pki.run('x509', '-req', '-in', ca.pem.with_suffix('.csr'), '-CA', bridge.pem, '-CAkey', bridge.key, '-set_serial', '9876', '-days', '2', '-extfile', root.pem.with_suffix('.cnf'), '-outform', 'DER')

    crossed = chain + cross_signed(root)
    validate(0, crossed)
    validate(0, crossed, anchors=bridge.der)
    validate(8, crossed, anchors=other.der)
    validate(8, crossed, anchors=b'')
    validate(4, crossed, host=b'wrong.test')
    validate(7, anchors=other.der)
    validate(0, anchors=other.der + root.der)
    validate(7, leaf.der[:-1] + bytes([leaf.der[-1] ^ 1]) + issuer.der)
    for data in (chain + b'\x00', b'\x30\x80' + chain[2:], b'\x30\x83\x00' + chain[2:], leaf.der[:-1], b''):
        validate(1, data)
    for options, failure in [({'eku': 'clientAuth'}, 3), ({'usage': 'keyEncipherment'}, 3), ({'san': ''}, 4), ({'extra': '1.2.3.4=critical,DER:05:00'}, 1)]:
        validate(failure, pki.issue('localhost', root, **options).der)
    for options, failure in [({'ca': False}, 5), ({'ca': True, 'usage': 'digitalSignature'}, 5), ({'ca': True, 'extra': 'nameConstraints=critical,permitted;email:.test'}, 1)]:
        bad = pki.issue('bad issuer', root, **options)
        validate(failure, pki.issue('localhost', bad).der + bad.der)
    lower = pki.issue('too deep', issuer, ca=True)
    validate(6, pki.issue('localhost', lower).der + lower.der + issuer.der)
    constrained = pki.issue('restricted', root, ca=True, extra='nameConstraints=critical,permitted;DNS:example.test,excluded;DNS:admin.example.test,permitted;IP:192.0.2.0/255.255.255.0')
    for san, status in [('DNS:www.example.test,IP:192.0.2.1', 0), ('DNS:www.example.test,IP:192.0.3.1', 9), ('DNS:www.example.test,DNS:admin.example.test', 9), ('DNS:www.example.test,DNS:badexample.test', 9), ('DNS:*.example.test', 9), ('DNS:www.example.test,DNS:*.sub.example.test', 0)]:
        child = pki.issue('service', constrained, san=san)
        validate(status, child.der + constrained.der, host=b'www.example.test')
    restricted_root = pki.issue('restricted root', ca=True, extra='nameConstraints=critical,permitted;DNS:.example.test')
    intermediate = pki.issue('issuer', restricted_root, ca=True)
    for name, expected in [('example.test', 9), ('sub.example.test', 0), ('example.org', 9)]:
        child = pki.issue('service', intermediate, san='DNS:' + name)
        validate(expected, child.der + intermediate.der, restricted_root.der, name.encode())
        validate(expected, child.der + intermediate.der + restricted_root.der, restricted_root.der, name.encode())
        validate(expected, child.der + intermediate.der + cross_signed(restricted_root), restricted_root.der, name.encode())
    print('X.509 chain, name, time, purpose, trust, CA constraints and malformed DER passed')

    message = Path(directory, 'signature-input')
    msg = b'TLS 1.3 binary\x00signature input'
    message.write_bytes(msg)
    for algorithm, scheme, digest in [('Ed25519', 0x807, ''), ('P-256', 0x403, 'sha256'), ('P-384', 0x503, 'sha384'), ('P-521', 0x603, 'sha512'), ('RSA', 0x804, 'sha256'), ('RSA-PSS', 0x809, 'sha256'), ('ML-DSA-44', 0x904, ''), ('ML-DSA-65', 0x905, ''), ('ML-DSA-87', 0x906, '')]:
        signer = pki.issue('signer', algorithm=algorithm, ca=True)
        options = ['-' + digest] if digest else []
        validate(0, pki.issue('localhost', signer, options=options).der, signer.der)
        if algorithm == 'RSA':
            validate(0, pki.issue('localhost', signer, options=[*options, '-sigopt', 'rsa_padding_mode:pss', '-sigopt', 'rsa_pss_saltlen:digest']).der, signer.der)

        def verify(sig, code=scheme, tls=True, pk=signer.public):
            return lib.x509_check_signature(pk, len(pk), code, sig, len(sig), msg, len(msg), tls)

        args = ['pkeyutl', '-sign', '-rawin', '-inkey', signer.key, '-in', message]
        if digest:
            args.extend(['-digest', digest])
        if algorithm.startswith('RSA'):
            if algorithm == 'RSA':
                v15 = pki.run(*args)
                assert verify(v15, 0x401, False) and not verify(v15, 0x401)
            args.extend(['-pkeyopt', 'rsa_padding_mode:pss', '-pkeyopt', 'rsa_pss_saltlen:digest'])
        signature = pki.run(*args)
        assert verify(signature), algorithm
        assert not verify(signature[:-1])
        assert not verify(signature, code=scheme + 1)
        assert not verify(signature, pk=signer.public + b'\x00')
        print(algorithm, 'certificate and TLS signature verification passed')
