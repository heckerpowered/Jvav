"""Thin ctypes bindings for peer.jvav. No TLS implementation or SSL binding is used here."""

import ctypes as c
import time


GROUPS = {0x0017: 'secp256r1', 0x0018: 'secp384r1', 0x001d: 'X25519', 0x11ec: 'X25519MLKEM768', 0x11eb: 'SecP256r1MLKEM768', 0x11ed: 'SecP384r1MLKEM1024'}
SUITES = {0x1301: 'TLS_AES_128_GCM_SHA256', 0x1302: 'TLS_AES_256_GCM_SHA384', 0x1303: 'TLS_CHACHA20_POLY1305_SHA256', 0x1304: 'TLS_AES_128_CCM_SHA256', 0x1305: 'TLS_AES_128_CCM_8_SHA256'}


def bind(lib):
    p, n, u, i = c.c_void_p, c.c_size_t, c.c_uint16, c.c_int
    lib.peer_size.argtypes = []
    lib.peer_size.restype = n
    lib.peer_init.argtypes = [p]
    lib.peer_init.restype = None
    lib.peer_phase.argtypes = [p]
    lib.peer_client.argtypes = [p, p, n, p, p, n, p, n, u, u, i]
    lib.peer_server.argtypes = [p, p, n, p, n, u, u]
    lib.peer_accept.argtypes = [p, p, n, p, n, p, n]
    lib.peer_extensions.argtypes = [p, n, p, n, i]
    lib.peer_check_extensions.argtypes = [p, p, n, p, n, p, n]
    lib.peer_certificate.argtypes = [p, n, p, n]
    lib.peer_check_certificate.argtypes = [p, p, n, p, n, p, p, n, p, n, c.c_int64, i]
    lib.peer_sign.argtypes = [p, p, n, p, n, u, p, n]
    lib.peer_verify.argtypes = [p, p, n, p, n]
    lib.peer_control.argtypes = [p, p, n, i]
    lib.peer_check_control.argtypes = [p, p, n, i]
    lib.peer_seal.argtypes = [p, p, n, p, n, c.c_uint8]
    lib.peer_open.argtypes = [p, p, n, p, n, n]
    lib.fragment_run.argtypes = [p, n, n, p, n]
    lib.dsa_keygen.argtypes = [p, n, p, n, p]


class Peer:
    def __init__(self, lib, suite=0x1301, group=0x11ec):
        self.lib = lib
        self.state = c.create_string_buffer(lib.peer_size())
        lib.peer_init(self.state)
        self.suite = suite
        self.group = group
        sizes = {0x0017: 32, 0x0018: 48, 0x001d: 32, 0x11ed: 3216}
        self.private = c.create_string_buffer(sizes.get(group, 2432))
        self.out = c.create_string_buffer(131072)
        self.message = c.create_string_buffer(131072)
        self.used = 0
        self.pk = b''
        self.hello = b''
        assert self.phase == 0

    @property
    def phase(self):
        return self.lib.peer_phase(self.state)

    def result(self, size):
        assert 0 <= size <= len(self.out), (size, self.phase)
        return self.out.raw[:size]

    def client(self, name=b'localhost', protocols=b'\x02h2\x08http/1.1', require_mldsa=False, capacity=None):
        self.hello = self.result(self.lib.peer_client(self.state, self.out, capacity or len(self.out), self.private, name, len(name), protocols, len(protocols), self.suite, self.group, require_mldsa))
        return self.hello

    def server(self, hello, capacity=None):
        self.hello = hello
        return self.result(self.lib.peer_server(self.state, self.out, capacity or len(self.out), hello, len(hello), self.suite, self.group))

    def accept(self, server):
        ok = self.lib.peer_accept(self.state, self.hello, len(self.hello), server, len(server), self.private, len(self.private))
        assert not any(self.private.raw)
        return ok

    def extensions(self, protocol=b'h2', ack=True):
        return self.result(self.lib.peer_extensions(self.out, len(self.out), protocol, len(protocol), ack))

    def check_extensions(self, msg, protocol=b'h2'):
        return self.lib.peer_check_extensions(self.state, self.hello, len(self.hello), msg, len(msg), protocol, len(protocol))

    def certificate(self, chain):
        return self.result(self.lib.peer_certificate(self.out, len(self.out), chain, len(chain)))

    def check_certificate(self, msg, roots=b'', name=b'localhost', local=False):
        scratch = c.create_string_buffer(len(msg))
        self.pk = self.result(self.lib.peer_check_certificate(self.state, self.out, len(self.out), msg, len(msg), scratch, roots, len(roots), name, len(name), int(time.time()), local))
        return self.pk

    def sign(self, scheme, key):
        return self.result(self.lib.peer_sign(self.state, self.out, len(self.out), self.pk, len(self.pk), scheme, key, len(key)))

    def verify(self, msg):
        return self.lib.peer_verify(self.state, self.pk, len(self.pk), msg, len(msg))

    @property
    def update_requested(self):
        return bool(self.lib.peer_control(self.state, self.out, len(self.out), 26))

    def control(self, kind, cap=16645):
        return self.result(self.lib.peer_control(self.state, self.out, cap, kind))

    def check_control(self, msg, kind=20):
        return self.lib.peer_check_control(self.state, msg, len(msg), kind)

    def seal(self, data, kind=22):
        return self.result(self.lib.peer_seal(self.state, self.out, len(self.out), data, len(data), kind))

    def open(self, record):
        result = self.lib.peer_open(self.state, self.out, len(self.out), record, len(record), self.used)
        return result >> 16, self.result(result & 65535)

    def messages(self, content):
        while content:
            used = self.lib.fragment_run(self.message, len(self.message), self.used, content, len(content))
            assert used >= 0, used
            if not used:
                self.used += len(content)
                return
            message = self.message.raw[:self.used + used]
            self.used = 0
            content = content[used:]
            yield message

    def clear(self):
        self.control(0)


def signing_key(lib, pki, certificate, scheme):
    der = pki.run('pkey', '-in', certificate.key, '-outform', 'DER')
    if scheme == 0x0807:
        assert der[-34:-32] == b'\x04\x20'
        return der[-32:]
    np, ns = {0x904: (1312, 2560), 0x905: (1952, 4032), 0x906: (2592, 4896)}[scheme]
    # OpenSSL's default ML-DSA PKCS#8 contains the 32-byte seed and expanded private key.
    seed_marker = der.index(b'\x04\x20', 12)
    seed = der[seed_marker + 2:seed_marker + 34]
    public, private = c.create_string_buffer(np), c.create_string_buffer(ns)
    assert lib.dsa_keygen(public, np, private, ns, seed)
    assert certificate.public.endswith(public.raw)
    return private.raw
