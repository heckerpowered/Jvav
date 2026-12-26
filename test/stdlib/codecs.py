"""Check both directions against the host's zlib, zipfile and Unicode tables."""
import io
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unicodedata
import zipfile
import zlib


class Sequential(io.BytesIO):
    def seek(self, *args):
        raise io.UnsupportedOperation()


def verify(exe, work):
    sample = random.Random(716).randbytes(49001) + b'abcdef' * 20000
    (work / 'sample').write_bytes(sample)
    formats = {'zlib': 15, 'gzip': 31, 'raw': -15}
    for name, bits in formats.items():
        encoder = zlib.compressobj(wbits=bits)
        (work / (name + '.reference')).write_bytes(encoder.compress(sample) + encoder.flush())
    sequential = Sequential()
    with zipfile.ZipFile(sequential, 'w') as archive:
        archive.writestr('目录/file.bin', sample, compress_type=zipfile.ZIP_DEFLATED)
        archive.writestr('stored', b'test')
        archive.comment = b'archive comment'
    (work / 'reference.zip').write_bytes(sequential.getvalue())
    forms = ('NFC', 'NFD', 'NFKC', 'NFKD')
    # Normalization mappings for assigned characters are stable across versions.
    chars = [chr(i) for i in range(0x110000) if unicodedata.decomposition(chr(i)) or 0xac00 <= i <= 0xd7a3]
    text = '|'.join(chars) + '|é|a\u0315\u0300|\u0301\u0327|한|Ａﬃ|👨‍👩‍👧'
    text += '|' + unicodedata.normalize('NFD', text)
    (work / 'input.txt').write_bytes(text.encode())
    subprocess.run([exe], cwd=work, check=True, timeout=90)
    for name, bits in formats.items():
        for suffix in ('.encoded', '.async'):
            assert zlib.decompress((work / (name + suffix)).read_bytes(), bits) == sample
        for suffix in ('.decoded', '.sync'):
            assert (work / (name + suffix)).read_bytes() == sample
    assert (work / 'unpacked').read_bytes() == sample
    with zipfile.ZipFile(work / 'created.zip') as archive:
        assert archive.testzip() is None
        assert archive.read('目录/out.bin') == sample
        assert archive.read('empty') == b''
    for form in forms:
        actual = (work / form).read_bytes().decode()
        expected = unicodedata.normalize(form, text)
        assert actual == expected, (form, next((i for i, pair in enumerate(zip(actual, expected)) if pair[0] != pair[1]), 'length'))
    print('Compression streams, ZIP interoperability and four normalization forms passed for', len(chars), 'mapped characters')


if __name__ == '__main__':
    source = Path(__file__).parent / 'fixtures' / 'codecs.jvav'
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        exe = work / 'codecs'
        for opt in ['-O0', '-O2']:
            subprocess.run([sys.argv[1], opt, source, '-o', exe], check=True)
            verify(exe, work)
