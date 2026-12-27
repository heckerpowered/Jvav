"""Exercise live QPACK contexts with ls-qpack in both directions."""

from pathlib import PurePosixPath
import subprocess
import tarfile

import pylsqpack


def number(n):
    return n.to_bytes(4, 'big')


def block(data):
    return number(len(data)) + data


def read(pipe, size):
    data = pipe.read(size)
    if len(data) != size:
        raise RuntimeError('Jvav QPACK peer closed before completing a section')
    return data


def read_block(pipe):
    size = int.from_bytes(read(pipe, 4), 'big')
    if size > 131072:
        raise ValueError('unexpected QPACK message size')
    return read(pipe, size)


def corpus(archive):
    # The .qif files are uncompressed fields. Do not interpret the
    # old draft wire images included in the same archive as RFC 9204.
    with tarfile.open(archive, 'r|gz') as stories:
        for member in stories:
            name = PurePosixPath(member.name)
            if not member.isfile() or name.parent.name != 'qifs' or name.suffix != '.qif':
                continue
            headers = []
            with stories.extractfile(member) as source:
                for raw in source:
                    line = raw.rstrip(b'\r\n')
                    if line.startswith(b'#'):
                        continue
                    if line:
                        key, value = line.split(b'\t', 1)
                        headers.append((key, value))
                    elif headers:
                        yield headers
                        headers = []
            if headers:
                yield headers


def sections():
    # Repeated values let both peers index, then force table eviction,
    # wraparound and multi-byte acknowledgments of high stream IDs.
    for i in range(384):
        variant = str(i // 3).encode()
        yield [(b':status', b'200'), (b'server', b'jvav-' + variant),
               (b'content-type', b'application/x-test-' + variant), (b'cache-control', b'private'),
               (b'x-repeat', b'a'), (b'x-repeat', b'b'), (b'x-empty', b'')]


def decode(decoder, stream, instructions, section):
    try:
        feedback, fields = decoder.feed_header(stream, section)
    except pylsqpack.StreamBlocked:
        assert decoder.feed_encoder(instructions) == [stream]
        feedback, fields = decoder.resume_header(stream)
        return feedback, fields, 1
    if instructions:
        assert decoder.feed_encoder(instructions) == []
    return feedback, fields, 0


def exchange(app, values, capacity, blocked):
    encoder = pylsqpack.Encoder()
    decoder = pylsqpack.Decoder(capacity, blocked)
    setup = encoder.apply_settings(capacity, blocked)
    replies = b''
    local = remote = count = 0
    with subprocess.Popen([app], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as peer:
        try:
            peer.stdin.write(number(capacity) + number(blocked))
            for i, fields in enumerate(values):
                stream = i * 4
                instructions, section = encoder.encode(stream, fields)
                peer.stdin.write(number(stream) + block(replies) + block(setup + instructions) + block(section))
                peer.stdin.flush()
                setup = b''
                local += read(peer.stdout, 1)[0]
                feedback = read_block(peer.stdout)
                if feedback:
                    encoder.feed_decoder(feedback)
                replies, actual, waiting = decode(decoder, stream, read_block(peer.stdout), read_block(peer.stdout))
                remote += waiting
                assert actual == fields, (capacity, blocked, i, actual[:2], fields[:2])
                count += 1
            peer.stdin.write(number(0xffffffff) + block(replies))
            peer.stdin.close()
            if peer.wait(timeout=10):
                raise RuntimeError(f'Jvav QPACK peer exited with {peer.returncode}')
        finally:
            if peer.poll() is None:
                peer.terminate()
    if blocked:
        assert min(local, remote) > 0, (capacity, blocked, local, remote)
    else:
        assert local == remote == 0
    print(f'ls-qpack capacity {capacity}, blocked limit {blocked}: {count} sections, Jvav resumed {local}, ls-qpack resumed {remote}', flush=True)
    return count


def check_dynamic(app, archive):
    for capacity, blocked in ((0, 0), (256, 0), (256, 1), (4096, 8), (8192, 16)):
        exchange(app, sections(), capacity, blocked)
    if archive and not exchange(app, corpus(archive), 4096, 8):
        raise RuntimeError('empty QPACK corpus')
