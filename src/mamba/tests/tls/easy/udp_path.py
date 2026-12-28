"""Reproducible datagram loss and reordering between two local test endpoints."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import heapq
import select
import socket
import sys
from threading import Event
from time import monotonic


ECN_PATHS = ('preserve', 'ce', 'all_ce', 'strip', 'drop', 'remark', 'late_strip', 'late_drop', 'late_remark')
RETRY_PATHS = ('server-retry', 'client-token')
FLIGHT_PATHS = RETRY_PATHS + tuple(f'{side}-{kind}' for side in ('client', 'server') for kind in ('initial', 'handshake', 'short', 'burst', 'repeat', 'reorder'))


def packet_types(data):
    # Multiple encryption levels can share a UDP datagram. Only parse
    # public headers. The first short header consumes the remaining bytes.
    from aioquic.buffer import Buffer
    from aioquic.quic.packet import pull_quic_header
    offset = 0
    while offset < len(data):
        if not data[offset] & 128:
            yield 'short'
            return
        header = pull_quic_header(Buffer(data=data[offset:]))
        assert header.version == 1 and header.packet_length > 0
        kind = header.packet_type.name.lower()
        yield 'token' if kind == 'initial' and header.token else kind
        offset += header.packet_length


class Flight:
    """Select a specific flight by its on-wire direction and packet type."""

    def __init__(self, mode):
        side, self.kind = mode.split('-')
        self.direction = int(side == 'server')
        self.large = 0
        self.held = None
        self.events = []

    def forward(self, sock, target, seq, data):
        if self.kind in ('burst', 'reorder'):
            if not data[0] & 128 and len(data) >= 1000:
                self.large += 1
                if self.kind == 'burst' and 6 <= self.large <= 8:
                    self.events.append(seq)
                    return
                if self.kind == 'reorder' and self.large == 5:
                    self.held = data
                    self.events.append(seq)
                    return
                if self.held is not None:
                    sock.sendto(data, target)
                    data, self.held = self.held, None
        elif not self.events:
            wanted = 'initial' if self.kind == 'repeat' else self.kind
            if wanted in packet_types(data):
                self.events.append(seq)
                if self.kind != 'repeat':
                    return
                sock.sendto(data, target)
        sock.sendto(data, target)

    def check(self, role, mode, retries):
        assert len(self.events) == (3 if self.kind == 'burst' else 1) and self.held is None, (role, mode, self.events)
        if mode in RETRY_PATHS:
            assert retries >= (2 if self.kind == 'retry' else 1), (role, mode, retries)
        else:
            assert retries == 0, (role, mode, retries)
        print(f'QUIC {role} flight {mode} passed, affected datagrams {self.events}, Retry {retries}', flush=True)


def _forward(sock, rebound, server, done, constrained, flight):
    outgoing = sock
    migrated = 0
    client = None
    retries = 0
    probe = 0
    resumed = 0
    delayed = []
    counts = [0, 0]
    dropped = [0, 0]
    duplicated = [0, 0]
    reordered = [0, 0]
    while not done.is_set():
        while delayed and delayed[0][0] <= monotonic():
            _, direction, seq, data, target = heapq.heappop(delayed)
            (outgoing if direction == 0 else sock).sendto(data, target)
            if counts[direction] > seq:
                reordered[direction] += 1
        timeout = min(0.02, max(0, delayed[0][0] - monotonic())) if delayed else 0.02
        readable = select.select([sock, rebound], [], [], timeout)[0]
        if not readable:
            continue
        source = readable[0]
        data, address = source.recvfrom(65535)
        if address == server:
            if client is None:
                continue
            if source != outgoing:
                continue
            if source == rebound:
                migrated += 1
            target, direction = client, 1
            if len(data) >= 5 and data[0] >= 0xf0 and data[1:5] == b'\0\0\0\1':
                retries += 1
        else:
            if client is None:
                client = address
            if address != client:
                continue
            target, direction = server, 0
        counts[direction] += 1
        seq = counts[direction]
        if flight is not None:
            if direction == flight.direction:
                flight.forward(sock, target, seq, data)
            else:
                sock.sendto(data, target)
            continue
        if constrained is not None:
            # Admit the first large padded probe. Then reduce the path
            # to the QUIC base MTU in the Jvav sender's direction only.
            if direction == constrained:
                if len(data) > 1200:
                    if not probe:
                        probe = len(data)
                    else:
                        dropped[direction] += 1
                        continue
                elif dropped[direction] and len(data) >= 1000:
                    resumed += 1
            sock.sendto(data, target)
            continue
        if direction == 0 and seq == 45:
            # Simulate NAT rebinding after the handshake. The client still sees
            # the same server address and the server sees a new client port.
            outgoing = rebound
        # Discard the first client Initial. Perturb both directions of the
        # transfer without depending on either peer's packet numbering.
        if (direction == 0 and seq == 1) or seq in (18, 51, 79):
            dropped[direction] += 1
            continue
        if seq in (13, 33, 60):
            heapq.heappush(delayed, (monotonic() + 0.012, direction, seq, data, target))
            continue
        sender = outgoing if direction == 0 else sock
        sender.sendto(data, target)
        if seq in (9, 25, 55):
            sender.sendto(data, target)
            duplicated[direction] += 1
    return dropped, duplicated, reordered, retries, migrated, probe, resumed


def _ecn(sock, server, done, sender, mode):
    # Read the IP header from the kernel. The socket has no default
    # marking, so only explicitly forwarded packets can arrive as ECT.
    receive_tos = getattr(socket, 'IP_RECVTOS', 27 if sys.platform == 'darwin' else 13)
    sock.setsockopt(socket.IPPROTO_IP, receive_tos, 1)
    client = None
    marked = 0
    plain = 0
    while not done.is_set():
        if not select.select([sock], [], [], 0.02)[0]:
            continue
        data, controls, flags, address = sock.recvmsg(65535, 256)
        assert not flags & socket.MSG_CTRUNC
        if address == server:
            target, direction = client, 1
        else:
            if client is None:
                client = address
            if address != client:
                continue
            target, direction = server, 0
        tag = 0
        if direction == sender:
            code = next(value[0] & 3 for level, kind, value in controls if level == socket.IPPROTO_IP and kind in (receive_tos, socket.IP_TOS))
            if code == 2:
                marked += 1
                plain = 0
                action = mode.removeprefix('late_')
                if mode.startswith('late_') and marked <= 12:
                    action = 'preserve'
                if action == 'drop':
                    continue
                if action == 'preserve' or action == 'ce':
                    tag = 3 if action == 'ce' and marked == 12 else 2
                elif action == 'all_ce':
                    tag = 3
                elif action == 'remark':
                    tag = 1
            elif marked and len(data) >= 1000:
                plain += 1
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, tag)
        sock.sendto(data, target)
    return marked, plain


@contextmanager
def udp_path(port, mode, sender):
    if mode is None:
        yield port
        return
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as rebound, ThreadPoolExecutor(max_workers=1) as executor:
        sock.bind(('127.0.0.1', 0))
        rebound.bind(('127.0.0.1', 0))
        done = Event()
        server = ('127.0.0.1', port)
        role = 'server' if sender else 'client'
        if mode in ECN_PATHS:
            worker = executor.submit(_ecn, sock, server, done, sender, mode)
            try:
                yield sock.getsockname()[1]
            finally:
                done.set()
                marked, plain = worker.result(timeout=5)
            if mode in ('preserve', 'ce'):
                if marked <= 12:
                    raise AssertionError(f'ECN validation failed for {role} {mode} {marked=} {plain=}')
            elif mode.startswith('late_'):
                if marked <= 12 or plain < 10:
                    raise AssertionError(f'Missing ECN fallback after validation for {role} {mode} {marked=} {plain=}')
            elif not 0 < marked <= 10 or plain < 10:
                raise AssertionError(f'ECN fallback failed for {role} {mode} {marked=} {plain=}')
            print(f'QUIC {role} ECN {mode} passed, {marked} marked datagrams, {plain} subsequent unmarked data packets', flush=True)
            return
        flight = Flight(mode) if mode in FLIGHT_PATHS else None
        if flight is None and mode not in ('mtu', 'impaired'):
            raise ValueError(f'Unknown UDP path {mode}')
        constrained = sender if mode == 'mtu' else None
        worker = executor.submit(_forward, sock, rebound, server, done, constrained, flight)
        try:
            yield sock.getsockname()[1]
        finally:
            done.set()
            dropped, duplicated, reordered, retries, migrated, probe, resumed = worker.result(timeout=5)
        if flight is not None:
            flight.check(role, mode, retries)
            return
        if constrained is not None:
            if not 1200 < probe <= 1472 or not dropped[constrained] or not resumed:
                raise AssertionError(f'Missing path MTU transition {probe=} {dropped=} {resumed=}')
            print(f'QUIC {role} MTU probe {probe}, dropped {dropped[constrained]} oversized packets, received {resumed} after reduction to 1200', flush=True)
            return
        print(f'UDP drops {dropped}, duplicates {duplicated}, reordered {reordered}, Retry {retries}, received after rebinding {migrated}', flush=True)
        if migrated < 2:
            raise AssertionError("No sustained transfer after port change")
        if not retries:
            raise AssertionError("Expected a QUIC Retry on this path")
        if min(*dropped, *duplicated, *reordered) < 1:
            raise AssertionError('The impaired path did not exercise all events in both directions')
