"""Independent QUIC v1 and HTTP/3 transfers on ephemeral loopback ports."""

import asyncio
import os

from aioquic.asyncio import QuicConnectionProtocol, connect, serve
from aioquic.buffer import BufferWriter
from aioquic.h3.connection import H3Connection
from aioquic.h3.events import DataReceived, HeadersReceived
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.connection import QuicConnectionId
from aioquic.quic.events import ConnectionTerminated, HandshakeCompleted, ProtocolNegotiated, StreamReset
from aioquic.quic.packet import QuicPreferredAddress, QuicProtocolVersion, QuicTransportParameters, push_quic_transport_parameters
from aioquic.tls import CipherSuite


SUITES = {
    'aes128': CipherSuite.TLS_AES_128_GCM_SHA256,
    'aes256': CipherSuite.TLS_AES_256_GCM_SHA384,
    'chacha': CipherSuite.TLS_CHACHA20_POLY1305_SHA256,
}


class Peer(QuicConnectionProtocol):
    def __init__(self, *args, serving=False, preferred=None, **kwargs):
        super().__init__(*args, **kwargs)
        self.serving = serving
        self.preferred = preferred
        self.delivered = []
        if preferred is not None:
            preferred.advertise(self)
        self.http = None
        self.handshake = None
        self.messages = {}
        self.pending = {}
        self.completed = []
        self.answered = asyncio.Event()
        self.answer_delay = 0

    def quic_event_received(self, event):
        if isinstance(event, ProtocolNegotiated):
            self.http = H3Connection(self.quic_connection)
        if isinstance(event, HandshakeCompleted):
            self.handshake = event
        if isinstance(event, (ConnectionTerminated, StreamReset)):
            for stream, pending in self.pending.items():
                if not pending.done() and (isinstance(event, ConnectionTerminated) or event.stream_id == stream):
                    pending.set_exception(RuntimeError(event))
        if self.http is None:
            return
        for part in self.http.handle_event(event):
            if not isinstance(part, (HeadersReceived, DataReceived)):
                continue
            stream = part.stream_id
            fields, body = self.messages.setdefault(stream, ([], bytearray()))
            if isinstance(part, HeadersReceived):
                fields.extend(part.headers)
            else:
                body.extend(part.data)
            if part.stream_ended:
                del self.messages[stream]
                if self.serving:
                    self.answer(stream, fields, bytes(body))
                else:
                    self.pending.pop(stream).set_result((fields, bytes(body)))

    def answer(self, stream, fields, body):
        valid = (b':method', b'POST') in fields and (b':path', b'/echo') in fields
        self.completed.append((stream, body))
        if self.answer_delay:
            asyncio.get_running_loop().call_later(self.answer_delay, self.send_answer, stream, valid, body)
            return
        if self.preferred is not None:
            valid = valid and (b':authority', self.authority) in fields
            self.delivered.append((stream, self.preferred.receiving))
            if not stream and self.preferred.delay:
                # Schedule later uploads after the path validation timer.
                asyncio.get_running_loop().call_later(self.preferred.delay, self.send_answer, stream, valid, body)
                return
        elif len(self.completed) == 1:
            self.change_connection_id()
            self.request_key_update()
        self.send_answer(stream, valid, body)

    def send_answer(self, stream, valid, body):
        self.http.send_headers(stream, [(b':status', b'200' if valid else b'400'), (b'x-peer', b'aioquic'), (b'content-length', str(len(body)).encode())])
        self.http.send_data(stream, body, end_stream=True)
        self.transmit()
        self.answered.set()

    async def exchange(self, port, path, data=b''):
        stream = self.quic_connection.get_next_available_stream_id()
        pending = self.pending[stream] = asyncio.get_running_loop().create_future()
        fields = [(b':method', b'POST' if data else b'GET'), (b':scheme', b'https'), (b':authority', f'127.0.0.1:{port}'.encode()),
                  (b':path', path), (b'content-length', str(len(data)).encode()), (b'user-agent', b'aioquic-peer')]
        self.http.send_headers(stream, fields, end_stream=not data)
        if data:
            self.http.send_data(stream, data, end_stream=True)
        self.transmit()
        fields, body = await asyncio.wait_for(pending, timeout=20)
        assert (b':status', b'200') in fields
        assert body == (data if data else b'done')

    def check_handshake(self, suite):
        assert self.handshake and self.handshake.alpn_protocol == 'h3'
        assert self.handshake.cipher_suite == suite
        assert self.http.received_settings is not None


class PreferredAddress(asyncio.DatagramProtocol):
    """Offer a second server endpoint and observe which socket receives each request."""

    def __init__(self, mode):
        self.unavailable = mode == 'timeout'
        self.lose_first = mode == 'retry'
        self.delay = 3.5 if self.unavailable else (1.5 if self.lose_first else 0)
        self.datagrams = []
        self.receiving = False

    def connection_made(self, transport):
        self.transport = transport

    def advertise(self, peer):
        # aioquic 1.10 has a preferred-address decoder and a packet writer,
        # but no server configuration option to advertise a second address.
        self.peer = peer
        quic = peer.quic_connection
        assert quic._host_cid_seq == 1
        self.cid = os.urandom(8)
        token = os.urandom(16)
        quic._host_cids.append(QuicConnectionId(self.cid, 1, token, was_issued=True, was_sent=True))
        quic._host_cid_seq += 1
        endpoint = self.transport.get_extra_info('sockname')
        self.ipv6 = len(endpoint) == 4
        if self.ipv6:
            preferred = QuicPreferredAddress(None, endpoint[:2], self.cid, token)
        else:
            preferred = QuicPreferredAddress(endpoint, None, self.cid, token)
        extra = BufferWriter()
        push_quic_transport_parameters(extra, QuicTransportParameters(preferred_address=preferred, disable_active_migration=True))
        original = quic._serialize_transport_parameters
        quic._serialize_transport_parameters = lambda: original() + bytes(extra)

    def sendto(self, data, addr):
        # aioquic may keep sending data to the old address while sending
        # PATH_RESPONSE to the other address family in the same flight.
        transport = self.transport if self.ipv6 == (len(addr) == 4) else self.primary
        transport.sendto(data, addr)

    def datagram_received(self, data, addr):
        self.datagrams.append((len(data), data[1:9]))
        if self.unavailable or (self.lose_first and len(self.datagrams) == 1):
            return
        self.receiving = True
        if self.peer._transport is not self:
            self.primary = self.peer._transport
            self.peer._transport = self
        try:
            self.peer.datagram_received(data, addr)
        finally:
            self.receiving = False

    def check(self):
        assert self.datagrams and self.datagrams[0] == (1200, self.cid), self.datagrams[:3]
        if self.unavailable:
            assert len(self.datagrams) == 3 and all(size == 1200 for size, _ in self.datagrams), self.datagrams
        if self.lose_first:
            assert self.datagrams[1] == (1200, self.cid)
        # The first exchange can complete while the path is being validated.
        # Further uploads must arrive on the selected port, without a redial.
        later = sorted(pair for pair in self.peer.delivered if pair[0])
        assert later == [(stream, not self.unavailable) for stream in (4, 8, 12)], later


def payload(tag):
    return bytes((n + tag) % 251 for n in range(100000))


def config(suite, client):
    return QuicConfiguration(is_client=client, alpn_protocols=['h3'], supported_versions=[QuicProtocolVersion.VERSION_1], cipher_suites=[suite], max_data=65536, max_stream_data=32768)


async def run_client(work, app, env, suite):
    settings = config(suite, True)
    settings.load_verify_locations(cafile=str(work / 'root.pem'))
    server = await asyncio.create_subprocess_exec(app, cwd=work, env=env, stdout=asyncio.subprocess.PIPE)
    try:
        port = int(await asyncio.wait_for(server.stdout.readline(), 15))
        async with connect('127.0.0.1', port, configuration=settings, create_protocol=Peer) as client:
            await client.exchange(port, b'/echo', payload(0))
            client.check_handshake(suite)
            client.change_connection_id()
            for start in (1, 5):
                client.request_key_update()
                await asyncio.wait_for(client.ping(), timeout=10)
                await asyncio.gather(*(client.exchange(port, b'/echo', payload(i)) for i in range(start, start + 4)))
            await client.exchange(port, b'/stop')
        assert await asyncio.wait_for(server.wait(), 15) == 0
    finally:
        if server.returncode is None:
            server.terminate()
            await server.wait()


async def run_server(work, app, env, suite, leaf, preferred=None):
    settings = config(suite, False)
    idle = env.get('JVAV_AIO_IDLE')
    if idle == 'slow':
        settings.idle_timeout = 0.4
    settings.load_cert_chain(leaf.pem, leaf.key)
    connections = []
    connected = asyncio.Event()

    def create(*args, **kwargs):
        peer = Peer(*args, serving=True, preferred=preferred, **kwargs)
        if idle == 'slow' and not connections:
            peer.answer_delay = 1.25
        if preferred is not None:
            peer.authority = f'{"[::1]" if host == "::1" else host}:{port}'.encode()
            server._protocols[preferred.cid] = peer
        connections.append(peer)
        connected.set()
        return peer

    host = '::1' if 'JVAV_AIO_IPV6' in env else '127.0.0.1'
    server = await serve(host, 0, configuration=settings, create_protocol=create, retry=True)
    try:
        # QuicServer exposes no public port accessor for a port-zero bind.
        port = server._transport.get_extra_info('sockname')[1]
        client = await asyncio.create_subprocess_exec(app, cwd=work, env=dict(env, JVAV_AIO_PORT=str(port)))
        try:
            if idle == 'goaway':
                await asyncio.wait_for(connected.wait(), 10)
                peer = connections[0]
                await asyncio.wait_for(peer.answered.wait(), 10)
                await asyncio.sleep(0.1)
                await asyncio.wait_for(peer.ping(), 0.5)
                peer.http.send_goaway()
                peer.transmit()
            code = await asyncio.wait_for(client.wait(), timeout=40)
            assert code == 0, (code, suite, len(connections))
        finally:
            if client.returncode is None:
                client.terminate()
                await client.wait()
        if idle:
            assert len(connections) == 2, len(connections)
            for tag, peer in enumerate(connections, 1):
                peer.check_handshake(suite)
                assert peer.completed == [(0, payload(tag))]
            return
        assert len(connections) == 1
        peer = connections[0]
        peer.check_handshake(suite)
        assert sorted(peer.completed) == [(4 * i, payload(i + 1)) for i in range(4)]
        if preferred is not None:
            preferred.check()
    finally:
        server.close()


async def check_aioquic(work, app, leaf):
    for name, suite in SUITES.items():
        env = dict(os.environ, JVAV_TEST_AIO=name, JVAV_TEST_RETRY='1')
        for key in ('JVAV_TEST_PEER', 'JVAV_AIO_PORT', 'JVAV_AIO_PREFERRED', 'JVAV_AIO_IDLE', 'JVAV_AIO_IPV6', 'JVAV_TEST_H3SPEC', 'JVAV_H3_MODES'):
            env.pop(key, None)
        await run_client(work, app, env, suite)
        await run_server(work, app, env, suite, leaf)
        print(f'aioquic {suite.name}, Retry, peer key updates in both roles, ID rotation, migration and concurrent responses passed', flush=True)

    await run_server(work, app, dict(env, JVAV_TEST_AIO='aes128', JVAV_AIO_IDLE='goaway'), SUITES['aes128'], leaf)
    print('aioquic idle PING acknowledged and GOAWAY followed by a new connection passed', flush=True)
    await run_server(work, app, dict(env, JVAV_TEST_AIO='aes128', JVAV_AIO_IDLE='slow'), SUITES['aes128'], leaf)
    print('aioquic slow response survived three idle intervals, then idle expiry and redial passed', flush=True)

    for source, target in (('127.0.0.1', '127.0.0.1'), ('127.0.0.1', '::1'), ('::1', '127.0.0.1'), ('::1', '::1')):
        for mode in ('migrate', 'retry', 'timeout'):
            transport, preferred = await asyncio.get_running_loop().create_datagram_endpoint(lambda: PreferredAddress(mode), local_addr=(target, 0))
            try:
                settings = dict(env, JVAV_TEST_AIO='aes128', JVAV_AIO_PREFERRED=mode)
                if source == '::1':
                    settings['JVAV_AIO_IPV6'] = '1'
                await run_server(work, app, settings, SUITES['aes128'], leaf, preferred)
                print(f'aioquic preferred address {source} to {target} {mode}, probe padding, connection ID and pooled requests passed', flush=True)
            finally:
                transport.close()
