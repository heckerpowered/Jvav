"""ZIP64, file metadata, safe extraction, concurrency and stream interoperability."""
import argparse
import os
from pathlib import Path
import random
import shutil
import stat
import subprocess
import tempfile
import zipfile


def write_one(path, name, data):
    with zipfile.ZipFile(path, 'w') as archive:
        archive.writestr(name, data)


def verify(exe, work, tools):
    tree = work / 'tree'
    tree.mkdir()
    (tree / 'empty').mkdir()
    sample = random.Random(7253).randbytes(225183) + b'compressible' * 30000
    for path in (tree / '你好.txt', work / 'first', work / 'second'):
        path.write_bytes(sample)
        path.chmod(0o751)
        os.utime(path, (1694277295, 1694277295))
    (work / 'zero').touch()
    with (work / 'cancel-input').open('wb') as source:
        source.truncate(64 * 1024 * 1024)
    (tree / 'empty').chmod(0o750)
    os.utime(tree / 'empty', (1694277295, 1694277295))

    with zipfile.ZipFile(work / 'external.zip', 'w', compression=zipfile.ZIP_DEFLATED) as archive:
        with archive.open('external.txt', 'w', force_zip64=True) as output:
            output.write(sample)
    broken = bytearray((work / 'external.zip').read_bytes())
    field = broken.index(bytes.fromhex('01001000'), 30)
    broken[field + 4] ^= 1
    (work / 'broken64.zip').write_bytes(broken)
    write_one(work / 'traversal.zip', '../escape', b'bad')
    link = zipfile.ZipInfo('outside')
    link.create_system = 3
    link.external_attr = (stat.S_IFLNK | 0o777) << 16
    write_one(work / 'symlink.zip', link, b'../escape')
    write_one(work / 'link.zip', 'folder/escape', b'bad')
    (work / 'protected').mkdir()
    (work / 'protected/folder').symlink_to(work, target_is_directory=True)
    write_one(work / 'corrupt.zip', 'damaged', b'unique payload')
    bad = work / 'corrupt.zip'
    bad.write_bytes(bad.read_bytes().replace(b'unique payload', b'broken payload'))

    subprocess.run([exe], cwd=work, check=True, timeout=120)
    for relative in ['plain/tree/你好.txt', 'secure/你好.txt', 'plain/renamed', 'plain/another']:
        path = work / relative
        assert path.read_bytes() == sample
        assert stat.S_IMODE(path.stat().st_mode) == 0o751 and path.stat().st_mtime == 1694277295
    for relative in ['secure/empty', 'plain/tree/empty']:
        folder = work / relative
        assert folder.is_dir() and folder.stat().st_mtime == 1694277295
        assert stat.S_IMODE(folder.stat().st_mode) == 0o750
    assert (work / 'external/external.txt').read_bytes() == sample
    assert (work / 'plain/empty').read_bytes() == b''
    assert not list(work.rglob('.jvav-*'))
    for relative in ['escape', 'wrong/你好.txt', 'corrupt/damaged', 'cancel.zip', 'never.zip']:
        assert not (work / relative).exists()
    with zipfile.ZipFile(work / 'files.zip') as archive:
        assert archive.testzip() is None and archive.comment.decode() == 'Archive 文档'
        info = archive.getinfo('renamed')
        assert info.comment == b'file note' and stat.S_IMODE(info.external_attr >> 16) == 0o751
        assert archive.namelist()[-3:] == ['renamed', 'another', 'empty']
    if shutil.which('unzip'):
        subprocess.run(['unzip', '-tq', 'files.zip'], cwd=work, check=True)
    for tar in tools:
        data = subprocess.check_output([tar, '--passphrase', 'test', '-xOf', 'encrypted.zip', '你好.txt'], cwd=work, timeout=120)
        assert data == sample
        repacked = subprocess.check_output([tar, '--passphrase', 'test', '-xOf', 'repacked.zip', 'renamed'], cwd=work, timeout=120)
        assert repacked == sample
    print('ZIP file integration passed', exe.name, flush=True)


def verify_large(exe, work):
    size = 2**32 + 17
    with (work / 'offset.zip').open('wb') as target:
        target.seek(size)
        with zipfile.ZipFile(target, 'w') as archive:
            archive.writestr('last', b'last')
    with zipfile.ZipFile(work / 'many.zip', 'w') as archive:
        for index in range(65536):
            archive.writestr(str(index), b'')
    with (work / 'large').open('wb') as source:
        source.truncate(size)
    subprocess.run([exe], cwd=work, check=True, timeout=600)
    with zipfile.ZipFile(work / 'copy.zip') as archive:
        assert len(archive.infolist()) == 65536 and archive.read('65535') == b''
    with zipfile.ZipFile(work / 'large.zip') as archive:
        info = archive.getinfo('large')
        assert info.file_size == size and info.extract_version == 45
        assert archive.testzip() is None
    print('ZIP64 large file passed', size)


if __name__ == '__main__':
    args = argparse.ArgumentParser()
    args.add_argument('compiler', type=Path)
    args.add_argument('bsdtar', nargs='*')
    args.add_argument('--large', action='store_true')
    options = args.parse_args()
    fixture = Path(__file__).parent / 'fixtures' / 'zip_files.jvav'
    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)
        for level in ['-O0', '-O2']:
            exe = base / ('zip' + level)
            subprocess.run([options.compiler, level, fixture, '-o', exe], check=True)
            with tempfile.TemporaryDirectory(dir=base) as directory:
                verify(exe, Path(directory), options.bsdtar or ['bsdtar'])
        if options.large:
            verify_large(exe, base)
