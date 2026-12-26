"""Only send signals to our own child after its listener reports readiness."""
from pathlib import Path
import resource
import select
import signal
import subprocess
import sys
import tempfile


def limit_descriptors():
    _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (48, hard))


def verify(exe):
    with subprocess.Popen([exe], stdout=subprocess.PIPE, start_new_session=True, preexec_fn=limit_descriptors) as child:
        try:
            for stage, number in [(b'ready\n', signal.SIGINT), (b'next\n', signal.SIGTERM)]:
                assert select.select([child.stdout], [], [], 10)[0], stage
                line = child.stdout.readline()
                assert line == stage, (line, child.poll())
                child.send_signal(number)
            assert child.wait(timeout=10) == 0, child.returncode
        finally:
            if child.poll() is None:
                child.kill()


if __name__ == '__main__':
    src = Path(__file__).parent / 'fixtures' / 'signals.jvav'
    with tempfile.TemporaryDirectory() as temp:
        exe = Path(temp) / 'signals'
        for level in ['-O0', '-O2']:
            subprocess.run([sys.argv[1], level, src, '-o', exe], check=True)
            verify(exe)
            print(level, 'SIGINT, SIGTERM, cancellation and listener cleanup passed')
