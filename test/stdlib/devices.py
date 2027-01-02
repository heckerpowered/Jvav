"""Exercise device protocols offline. Only the codec and invalid-input fixture runs."""

from pathlib import Path
import subprocess
import sys
import tempfile


def verify(compiler):
    fixture = Path(__file__).parent / "fixtures" / "devices.jvav"
    examples = fixture.parents[3] / "examples" / "devices"
    with tempfile.TemporaryDirectory() as directory:
        program = Path(directory) / ("devices.exe" if sys.platform == "win32" else "devices")
        subprocess.run([compiler, fixture, "-o", program], check=True)
        subprocess.run([program], check=True, timeout=10)
        for source in sorted(examples.glob("*.jvav")):
            subprocess.run([compiler, "-c", source, "-o", program.with_suffix(".o")], check=True)


if __name__ == "__main__":
    verify(Path(sys.argv[1]).resolve())
