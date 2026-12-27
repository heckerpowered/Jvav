"""Two independent Jvav TLS states. Bind the exact wire transcript and exercise terminal failures."""

import hashlib

from peer import GROUPS, SUITES, Peer, signing_key
from verify_x509 import PKI


def flip(value):
    return value[:-1] + bytes([value[-1] ^ 1])


def pair(lib, suite=0x1301, group=0x11ec, require_mldsa=False):
    client, server = Peer(lib, suite, group), Peer(lib, suite, group)
    hello = client.client(require_mldsa=require_mldsa)
    reply = server.server(hello)
    assert hello and reply and client.accept(reply), (client.phase, server.phase)
    assert client.phase == server.phase == 2
    return client, server, hello + reply


def round_trip(lib, suite, group, chain, anchor, scheme, key):
    client, server, transcript = pair(lib, suite, group, scheme >= 0x904)
    hasher = hashlib.sha384 if suite == 0x1302 else hashlib.sha256
    assert client.control(27) == server.control(27) == hasher(transcript).digest()
    assert not client.seal(b'too soon', 23)
    assert client.check_control(b'\x14\x03\x03\x00\x01\x01', 21)
    extensions = server.extensions()
    assert server.check_extensions(extensions)
    certificate = server.certificate(chain)
    assert server.check_certificate(certificate, local=True)
    signature = server.sign(scheme, key)
    assert signature and server.phase == 5
    # Coalesce adjacent messages, split headers and fragment large certificates.
    flight = extensions + certificate + signature
    offset = 0
    for chunk in [1, 2, len(extensions) + 8, 123, 1024, 2048, 4096, 16384]:
        if offset >= len(flight):
            break
        piece = flight[offset:offset + chunk]
        kind, received = client.open(server.seal(piece))
        assert kind == 22 and received == piece
        offset += len(piece)
        for message in client.messages(received):
            if client.phase == 2:
                assert client.check_extensions(message)
            elif client.phase == 3:
                assert client.check_certificate(message, anchor) == server.pk
            else:
                assert client.verify(message)
    assert client.used == 0 and client.phase == 5
    transcript += flight
    assert client.control(27) == server.control(27) == hasher(transcript).digest()
    for sender, receiver in ((server, client), (client, server)):
        assert not sender.control(20, cap=2)
        kind, finished = receiver.open(sender.control(20))
        assert kind == 22 and receiver.check_control(finished)
        transcript += finished
        assert sender.control(27) == receiver.control(27) == hasher(transcript).digest()
    assert client.phase == server.phase == 7
    assert not client.check_control(b'\x14\x03\x03\x00\x01\x01', 21)
    for sender, receiver in ((server, client), (client, server)):
        data = b'\x00Jvav\xff'
        assert receiver.open(sender.seal(data, 23)) == (23, data)
    assert not client.control(25, cap=1)
    kind, request = server.open(client.control(25))
    assert kind == 22 and request == b'\x18\x00\x00\x01\x01'
    assert server.check_control(request, 24)
    assert server.update_requested and not server.seal(b'pending', 23) and not server.control(25)
    kind, response = client.open(server.control(24))
    assert kind == 22 and client.check_control(response, 24)
    assert not client.update_requested and not server.update_requested
    for sender, receiver in ((server, client), (client, server)):
        assert receiver.open(sender.seal(b'after rekey', 23)) == (23, b'after rekey')
    assert server.open(client.control(21)) == (21, b'\x01\x00')
    assert not client.seal(b'closed', 23) and not client.control(21)
    assert client.open(server.control(21)) == (21, b'\x01\x00')
    assert client.phase == server.phase == 8
    print(GROUPS[group], SUITES[suite], hex(scheme), 'handshake, transcript, KeyUpdate and close_notify passed')


def failures(lib, leaf, root, key):
    client, server, _ = pair(lib, require_mldsa=True)
    ee = server.extensions()
    assert client.check_extensions(ee) and server.check_extensions(ee)
    assert not client.check_certificate(server.certificate(leaf.der), root.der)
    assert client.phase < 0
    client = Peer(lib)
    assert not client.client(capacity=8) and client.phase == 0 and not any(client.private.raw)
    hello = client.client()
    version = b'\x00\x2b\x00\x03\x02\x03\x04'
    # Fixed prefix through random, then the legacy session ID, suites and compression.
    before = 4 + 2 + 32 + 33 + 4 + 2
    duplicate = bytearray(hello + version)
    duplicate[1:4] = (len(duplicate) - 4).to_bytes(3, 'big')
    duplicate[before:before + 2] = (len(duplicate) - before - 2).to_bytes(2, 'big')
    for bad in (hello[:-1], bytes(duplicate), hello.replace(version, version[:-1] + b'\x03', 1), hello[:-32] + bytes(32)):
        server = Peer(lib)
        assert not server.server(bad) and server.phase < 0
        assert server.control(22)[:1] == b'\x15' and not server.control(22)
    for suite, group in [(0x1302, 0x11ec), (0x1301, 0x11ed), (0x1301, 29)]:
        assert not Peer(lib, suite, group).server(hello)
    for group in (0x0017, 0x0018, 0x001d):
        classical = Peer(lib, group=group)
        offer = classical.client()
        assert not Peer(lib).server(offer)
        assert not Peer(lib, group=group).server(hello)
    server = Peer(lib)
    assert not server.server(hello, capacity=8) and server.phase == 0
    reply = server.server(hello)
    assert not client.accept(reply[:39] + flip(reply[39:71]) + reply[71:])
    assert client.phase < 0
    for failure in ('wrong client', 'share', 'downgrade', 'bad type'):
        client, server = Peer(lib), Peer(lib)
        response = server.server(client.client())
        if failure == 'wrong client':
            client.hello = flip(client.hello)
        elif failure == 'share':
            response = response[:-32] + bytes(32)
        elif failure == 'downgrade':
            response = response[:71] + b'\x13\x02' + response[73:]
        else:
            response = b'\x01' + response[1:]
        assert not client.accept(response) and client.phase < 0, failure
    for failure in ('order', 'ALPN', 'untrusted', 'local', 'certificate', 'substitute', 'signature', 'finished', 'record', 'duplicate'):
        client, server, _ = pair(lib)
        ee = server.extensions()
        cert = server.certificate(leaf.der)
        if failure == 'order':
            assert not client.check_control(b'')
        elif failure == 'ALPN':
            assert not client.check_extensions(server.extensions(b'not-offered'))
        elif failure == 'record':
            assert client.open(flip(server.seal(ee)))[0] == 0
        elif failure == 'duplicate':
            record = server.seal(ee)
            assert client.open(record) == (22, ee)
            assert client.open(record)[0] == 0
        else:
            assert client.check_extensions(ee) and server.check_extensions(ee)
            if failure == 'untrusted':
                assert not client.check_certificate(cert)
            elif failure == 'local':
                assert not client.check_certificate(cert, local=True)
            elif failure == 'certificate':
                assert not client.check_certificate(cert[:-1], root.der)
            else:
                assert client.check_certificate(cert, root.der)
                assert server.check_certificate(cert, local=True)
                cv = server.sign(0x0807, key)
                if failure == 'substitute':
                    client.pk = root.public
                    assert not client.verify(cv)
                elif failure == 'signature':
                    assert not client.verify(flip(cv))
                else:
                    assert client.verify(cv)
                    assert not client.check_control(b'\x14\x00\x00\x20' + bytes(32))
        assert client.phase < 0 and not client.seal(b'forbidden', 23), failure
        assert not client.control(22, cap=2)
        alert = client.control(22)
        assert alert and not client.control(22)
        kind, msg = server.open(alert)
        assert kind == 21 and msg == bytes([2, -1 - client.phase]), (failure, kind, msg)
        assert server.phase == client.phase and not server.control(22)
    print('Negotiation, certificate binding, signature, Finished, replay, tampering and fatal alert paths passed')


def check(lib, openssl, directory):
    pki = PKI(openssl, directory)
    root = pki.issue('Jvav test CA', ca=True)
    ed = pki.issue('localhost', root)
    ed_key = signing_key(lib, pki, ed, 0x807)
    for suite, group, scheme in [(0x1301, 0x11ec, 0x807), (0x1302, 0x11ed, 0x906), (0x1303, 0x11eb, 0x905), (0x1304, 0x11ec, 0x904), (0x1305, 0x11ec, 0x807), (0x1301, 0x0017, 0x807), (0x1302, 0x0018, 0x807), (0x1303, 0x001d, 0x807)]:
        if scheme == 0x807:
            round_trip(lib, suite, group, ed.der, root.der, scheme, ed_key)
        else:
            algorithm = 'ML-DSA-' + str({0x904: 44, 0x905: 65, 0x906: 87}[scheme])
            ca = pki.issue('ML-DSA CA', algorithm=algorithm, ca=True)
            leaf = pki.issue('localhost', ca, algorithm=algorithm)
            round_trip(lib, suite, group, leaf.der, ca.der, scheme, signing_key(lib, pki, leaf, scheme))
    failures(lib, ed, root, ed_key)
