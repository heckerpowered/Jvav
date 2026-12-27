"""Check RFC 9000 section 13.4.1 through the public UDP listener and wire ACKs."""

import os
import socket
import subprocess

from aioquic.buffer import Buffer
from aioquic.quic.crypto import CryptoPair
from aioquic.quic.packet import QuicFrameType, QuicPacketType, pull_ack_frame, pull_quic_header
from aioquic.quic.packet_builder import QuicPacketBuilder


def initial(crypto, src, dst, number, client):
    builder = QuicPacketBuilder(host_cid=src, peer_cid=dst, is_client=client, max_datagram_size=1200, packet_number=number, version=1)
    builder.start_packet(QuicPacketType.INITIAL, crypto)
    builder.start_frame(QuicFrameType.PING)
    packets, _ = builder.flush()
    assert len(packets) == 1 and len(packets[0]) == 1200
    return packets[0]


def exchange(sender, level, option, first=None):
    crypto = CryptoPair()
    client = first is None
    src = os.urandom(8)
    dst = os.urandom(8) if client else first.source_cid
    crypto.setup_initial(dst if client else first.destination_cid, client, 1)
    counts = [0, 0, 0]
    for number, ecn in enumerate((0, 2, 1, 3, 2, 3, 0)):
        request = initial(crypto, src, dst, number, client)
        sender.setsockopt(level, option, ecn)
        sender.send(request)
        reply = sender.recv(1472)
        reader = Buffer(data=reply)
        header = pull_quic_header(reader)
        assert header.packet_type == QuicPacketType.INITIAL and header.destination_cid == src
        _, payload, _ = crypto.decrypt_packet(reply, reader.tell(), number)
        if ecn:
            counts[{2: 0, 1: 1, 3: 2}[ecn]] += 1
        ack = Buffer(data=payload)
        kind = ack.pull_uint_var()
        assert kind == (QuicFrameType.ACK_ECN if any(counts) else QuicFrameType.ACK), (number, kind, counts)
        ranges, _ = pull_ack_frame(ack)
        assert list(ranges) == [range(0, number + 1)]
        if any(counts):
            observed = [ack.pull_uint_var() for _ in counts]
            assert observed == counts, (number, observed, counts)
        # A client Initial, even ACK-only, must fill a 1200-byte datagram.
        if not client:
            assert len(reply) >= 1200
        assert not any(payload[ack.tell():])
        if number == 2:
            # A duplicate with a different mark must not advance any count.
            sender.setsockopt(level, option, 3)
            sender.send(request)


def check_ecn(work, app):
    for family, address, level, option in [(socket.AF_INET, '127.0.0.1', socket.IPPROTO_IP, socket.IP_TOS), (socket.AF_INET6, '::1', socket.IPPROTO_IPV6, socket.IPV6_TCLASS)]:
        env = dict(os.environ, JVAV_TEST_H3SPEC='6' if family == socket.AF_INET6 else '4')
        for key in ('JVAV_TEST_PEER', 'JVAV_TEST_RETRY', 'JVAV_H3_MODES'):
            env.pop(key, None)
        with subprocess.Popen([app], cwd=work, env=env, stdout=subprocess.PIPE, text=True) as server:
            try:
                port = int(server.stdout.readline())
                with socket.socket(family, socket.SOCK_DGRAM) as sender:
                    sender.connect((address, port))
                    sender.settimeout(4)
                    exchange(sender, level, option)
            finally:
                if server.poll() is None:
                    server.terminate()
        print(f'QUIC ACK_ECN on {address} passed all four codepoints, duplicate and cumulative counts', flush=True)
    # Act as a server on a fresh path. Only the Initial exchange is under
    # test, so release the client fixture before it waits for ServerHello.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        sender.bind(('127.0.0.1', 0))
        sender.settimeout(5)
        env = dict(os.environ, JVAV_TEST_AIO='aes128', JVAV_AIO_PORT=str(sender.getsockname()[1]))
        with subprocess.Popen([app], cwd=work, env=env) as client:
            try:
                packet, remote = sender.recvfrom(1472)
                sender.connect(remote)
                first = pull_quic_header(Buffer(data=packet))
                assert first.packet_type == QuicPacketType.INITIAL
                exchange(sender, socket.IPPROTO_IP, socket.IP_TOS, first)
            finally:
                if client.poll() is None:
                    client.terminate()
    print('QUIC client ACK_ECN passed duplicate handling, counts and padding', flush=True)
