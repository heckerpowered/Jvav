"""Exchange locally generated ZIP files with an AES-capable bsdtar."""
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import zipfile


def run(command, work):
    return subprocess.run(command, cwd=work, stdout=subprocess.PIPE, check=True, timeout=120).stdout


def check_directions(compiler, fixture, work):
    result = subprocess.run([compiler, '--locale', 'en', '-O0', fixture, '-o', work / 'invalid'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
    assert result.returncode > 0, result.stdout
    for stream, missing in [('decompression_input_stream', 'write_some'), ('compression_output_stream', 'read_some'), ('zip_entry_input_stream', 'write_some'), ('zip_entry_output_stream', 'read_some')]:
        assert any(stream in line and f"has no member '{missing}'" in line for line in result.stdout.splitlines()), result.stdout


def verify(exe, work, tar):
    samples = {'large': random.Random(825).randbytes(65537) + b'abcd' * 10000, 'small': b'hi', '你好.txt': b'text', 'empty': b''}
    for name, data in samples.items():
        (work / name).write_bytes(data)
    inputs = [('aes128', 'store', 'interop'), ('aes256', 'deflate', '互操作-012345678901234567890123456789012345678901234567890123456789')]
    for cipher, method, password in inputs:
        run([tar, '--format', 'zip', '--options', f'zip:encryption={cipher},zip:compression={method}', '--passphrase', password, '-cf', cipher + '.zip', *samples], work)
    output = run([exe], work)
    assert output == b'', output
    assert run([tar, '--passphrase', 'interop', '-xOf', 'stream.zip', 'hello.txt'], work) == b'hello 42\n'
    assert run([tar, '--passphrase', 'interop', '-xOf', 'stream.zip', 'payload'], work) == samples['large']
    for cipher, method, password in inputs:
        assert (work / (cipher + '.zip.decoded')).read_bytes() == samples['large']
        assert run([tar, '--passphrase', password, '-xOf', cipher + '.zip.saved', 'large'], work) == samples['large']
    with zipfile.ZipFile(work / 'encrypted.zip') as archive:
        for item in archive.infolist():
            assert item.compress_type == 99 and item.flag_bits & 1 and item.CRC == 0
            assert item.extra[:9] == bytes.fromhex('019907000200414503')
    for name, data in samples.items():
        assert run([tar, '--passphrase', 'interop', '-xOf', 'encrypted.zip', name], work) == data
    for name, data in [('first', b'one'), ('second', b'two')]:
        assert run([tar, '--passphrase', name + '-key', '-xOf', 'mixed.zip', name], work) == data
    with zipfile.ZipFile(work / 'ordinary.zip') as archive:
        assert {name: archive.read(name) for name in archive.namelist()} == samples
    if shutil.which('unzip'):
        run(['unzip', '-t', 'ordinary.zip'], work)
    bsdunzip = Path(tar).with_name('bsdunzip')
    if bsdunzip.exists():
        assert run([bsdunzip, '-P', 'interop', '-p', 'encrypted.zip', 'large'], work) == samples['large']
    print('ZIP AES and plain ZIP interoperability passed with', tar)


if __name__ == '__main__':
    fixture = Path(__file__).parent / 'fixtures' / 'zip.jvav'
    with tempfile.TemporaryDirectory() as folder:
        work = Path(folder)
        check_directions(sys.argv[1], fixture.with_name('stream_direction.jvav'), work)
        exe = work / 'zip_exchange'
        for level in ['-O0', '-O2']:
            subprocess.run([sys.argv[1], level, fixture, '-o', exe], check=True)
            for tar in sys.argv[2:] or [shutil.which('bsdtar')]:
                with tempfile.TemporaryDirectory(dir=work) as exchange:
                    verify(exe, Path(exchange), tar)
