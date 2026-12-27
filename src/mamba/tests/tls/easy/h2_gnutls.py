"""Optional GnuTLS peer for the TLS 1.3 CCM_8 suite, independent of OpenSSL."""

from contextlib import contextmanager
import ctypes as c
import os
import socket
import subprocess

from h2_frames import HEADERS, SETTINGS, GOAWAY, PREFACE, expect, frame, number, read, receive, reply, setting, drain


class Datum(c.Structure):
    _fields_ = [('data', c.c_void_p), ('size', c.c_uint)]


Hook = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint, c.c_uint, c.c_uint, c.POINTER(Datum))


class Records:
    def __init__(self, library, session):
        self.lib = library
        self.session = session

    def check(self, result):
        if result < 0:
            raise RuntimeError(self.lib.gnutls_strerror(result).decode())
        return result

    def recv(self, size):
        buf = c.create_string_buffer(size)
        # Processing a post-handshake KeyUpdate can return E_AGAIN even
        # on a blocking socket. Require progress from this bounded fixture.
        for _ in range(8):
            n = self.lib.gnutls_record_recv(self.session, buf, size)
            if n not in (-28, -52):  # GNUTLS_E_AGAIN, GNUTLS_E_INTERRUPTED
                return buf.raw[:self.check(n)]
        raise RuntimeError("GnuTLS read made no progress")

    def sendall(self, data):
        while data:
            n = self.check(self.lib.gnutls_record_send(self.session, data, len(data)))
            if not n:
                raise RuntimeError("GnuTLS write made no progress")
            data = data[n:]


@contextmanager
def channel(lib, sock, root, group, leaf=None):
    # Blocking sockets on POSIX. Let GnuTLS set a deadline for each read.
    sock.setblocking(True)
    session, cred = c.c_void_p(), c.c_void_p()
    io = Records(lib, session)
    check = io.check
    server, client, no_tickets = 1, 2, 1024
    pem, certificate, mandatory = 1, 1, 1
    address = b'127.0.0.1'
    alpn = Datum(c.cast(c.c_char_p(b'h2'), c.c_void_p), 2)
    check(lib.gnutls_init(c.byref(session), (server if leaf else client) | no_tickets))
    try:
        check(lib.gnutls_certificate_allocate_credentials(c.byref(cred)))
        if leaf:
            check(lib.gnutls_certificate_set_x509_key_file(cred, os.fsencode(leaf.pem), os.fsencode(leaf.key), pem))
        else:
            assert check(lib.gnutls_certificate_set_x509_trust_file(cred, os.fsencode(root.pem), pem)) > 0
            lib.gnutls_session_set_verify_cert(session, address, 0)
        check(lib.gnutls_credentials_set(session, certificate, cred))
        priority = b'NORMAL:-VERS-ALL:+VERS-TLS1.3:-CIPHER-ALL:+AES-128-CCM-8:-GROUP-ALL:+GROUP-' + group
        check(lib.gnutls_priority_set_direct(session, priority, None))
        check(lib.gnutls_alpn_set_protocols(session, c.byref(alpn), 1, mandatory))
        lib.gnutls_transport_set_int2(session, sock.fileno(), sock.fileno())
        lib.gnutls_handshake_set_timeout(session, 12000)
        lib.gnutls_record_set_timeout(session, 12000)
        check(lib.gnutls_handshake(session))
        actual = Datum()
        check(lib.gnutls_alpn_get_selected_protocol(session, c.byref(actual)))
        assert actual.size == 2 and c.string_at(actual.data, actual.size) == b'h2'
        assert lib.gnutls_cipher_get_name(lib.gnutls_cipher_get(session)) == b'AES-128-CCM-8'
        assert lib.gnutls_group_get_name(lib.gnutls_group_get(session)) == group
        updates = []

        @Hook
        def observe(_, kind, after, incoming, message):
            if incoming and after and kind == 24:
                updates.append(c.string_at(message.contents.data, message.contents.size))
            return 0

        lib.gnutls_handshake_set_hook_function(session, 24, 1, observe)
        check(lib.gnutls_session_key_update(session, 1))
        yield io
        # GnuTLS reports premature EOF as an error. Expect authenticated
        # end-of-stream after GOAWAY, even on a live server shutdown.
        assert io.recv(1) == b''
        assert updates == [b'\x00'], updates
    finally:
        lib.gnutls_deinit(session)
        if cred:
            lib.gnutls_certificate_free_credentials(cred)


@contextmanager
def endpoint(exe, env):
    with subprocess.Popen([exe], env=env, cwd=exe.parent, stdout=subprocess.PIPE, text=True) as process:
        try:
            yield process
            assert process.wait(timeout=15) == 0
        finally:
            if process.poll() is None:
                process.terminate()


def check_gnutls(library, client, server, root, leaf):
    lib = c.CDLL(os.fspath(library))
    lib.gnutls_strerror.restype = lib.gnutls_cipher_get_name.restype = lib.gnutls_group_get_name.restype = c.c_char_p
    for op in (lib.gnutls_record_recv, lib.gnutls_record_send):
        op.restype = c.c_ssize_t
        op.argtypes = [c.c_void_p, c.c_void_p, c.c_size_t]
    for op in (lib.gnutls_deinit, lib.gnutls_certificate_free_credentials, lib.gnutls_session_set_verify_cert, lib.gnutls_handshake_set_timeout, lib.gnutls_record_set_timeout, lib.gnutls_transport_set_int2, lib.gnutls_handshake_set_hook_function):
        op.restype = None
    check_pair(lib, client, server, root, leaf, b'X25519')
    if lib.gnutls_group_get_id(b'X25519-MLKEM768') > 0:
        check_pair(lib, client, server, root, leaf, b'X25519-MLKEM768')


def check_pair(lib, client, server, root, leaf, group):
    options = dict(os.environ)
    options.pop('JVAV_H2_HYBRID', None)
    if group == b'X25519-MLKEM768':
        options['JVAV_H2_HYBRID'] = '1'
    for mode in ('close-tls', 'close-tls-sync'):
        with socket.socket() as listener:
            listener.bind(('127.0.0.1', 0))
            listener.listen(1)
            listener.settimeout(15)
            env = dict(options, JVAV_H2_PORT=str(listener.getsockname()[1]), JVAV_H2_CASE=mode)
            with endpoint(client, env), listener.accept()[0] as conn, channel(lib, conn, root, group, leaf) as tls:
                assert read(tls, len(PREFACE)) == PREFACE
                kind, flags, stream, data = receive(tls)
                assert (kind, flags, stream) == (SETTINGS, 0, 0) and setting(2, 0) in data
                expect(tls, HEADERS, 1)
                tls.sendall(frame(SETTINGS) + frame(SETTINGS, 1) + reply())
                assert expect(tls, GOAWAY, 0) == (0, number(0) + number(0))
    env = dict(options, JVAV_H2_TLS='1', JVAV_H2_CCM8='1')
    with endpoint(server, env) as process:
        port = int(process.stdout.readline())
        with socket.create_connection(('127.0.0.1', port), timeout=10) as conn, channel(lib, conn, root, group) as tls:
            drain(tls)
    print(f'GnuTLS TLS_AES_128_CCM_8_SHA256 {group.decode()}, KeyUpdate, ALPN h2, GOAWAY and close_notify passed in both directions', flush=True)
