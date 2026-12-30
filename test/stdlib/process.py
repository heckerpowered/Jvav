"""Exercise real POSIX child processes, including async main and descriptor cleanup."""

import os
from pathlib import Path
import resource
import subprocess
import sys
import tempfile


def limit_descriptors():
    _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (48, hard))


def verify(compiler, root):
    source = Path(__file__).resolve().parent / "fixtures" / "process.jvav"
    (root / "work here").mkdir()
    (root / "work here" / "test-runner").symlink_to(sys.executable)
    script = root / "no-interpreter"
    script.write_text("exit 57\n", encoding="utf-8")
    script.chmod(0o700)
    (root / "probe.py").write_text(r"""
import os
from pathlib import Path
import sys
import time

if sys.argv[1] in ("close-out", "close-err"):
    early, late = (1, 2) if sys.argv[1] == "close-out" else (2, 1)
    os.write(early, b"end")
    os.close(early)
    time.sleep(0.003)
    for _ in range(9):
        os.write(late, b"q" * 8192)
    os.write(late, b"!")
    os._exit(23)
if sys.argv[1] == "bulk":
    for i in range(64):
        sys.stderr.buffer.write(b"b" * 65536)
        sys.stdout.buffer.write(b"a" * 65536)
    sys.exit(29)
if sys.argv[1] == "env":
    assert sys.argv[2:] == ["", "a b", 'q"uote', "hello\\", "猫", "$HOME;*"]
    assert os.environ["JVAV_TEST"] == "override"
    assert Path.cwd().name == "work here"
    sys.stdout.write("ok")
if sys.argv[1] == "binary":
    sys.stdout.buffer.write(b"\xff\x00")
if sys.argv[1] == "drop":
    time.sleep(0.075)
    Path("finished").touch()
""", encoding="utf-8")
    for level in ("-O0", "-O2"):
        marker = root / "finished"
        marker.unlink(missing_ok=True)
        subprocess.run([compiler, "--locale", "en", "-c", level, source, "-o", "main.o"], cwd=root, check=True)
        subprocess.run(["/usr/bin/cc", "main.o", "-o", "main"], cwd=root, check=True)
        subprocess.run([root / "main", sys.executable], cwd=root, env=dict(os.environ, JVAV_TEST="parent"), preexec_fn=limit_descriptors, timeout=30, check=True)
        assert marker.exists(), "dropping the handle killed the child"


if __name__ == "__main__":
    if len(sys.argv) != 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba, with assertions enabled")
    with tempfile.TemporaryDirectory() as directory:
        verify(Path(sys.argv[1]).resolve(), Path(directory))
