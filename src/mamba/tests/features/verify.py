"""Run native language cases with an LLVM-enabled Mamba and host linker."""

import argparse
import importlib
from pathlib import Path
import subprocess
import sys
import tempfile


def verify(compiler, directory, suite, optimization):
    count = 0
    failures = 0

    def check(source, status, output, message, stdin=None):
        nonlocal count, failures
        count += 1
        files = []
        for index, text in enumerate([source] if isinstance(source, str) else source):
            path = directory / f"case{index}.jvav"
            path.write_text(text + "\n", encoding="utf-8")
            files.append(path)
        obj = directory / "case.o"
        modes = ["-c", optimization, "-o", obj] if message is None else []
        command = [compiler, "--locale", "en", *files, *modes]
        result = subprocess.run(command, capture_output=True, text=True, timeout=90)
        if message is not None:
            if result.returncode == 1 and message in result.stderr:
                return
            expected = f"diagnostic containing {message!r}"
        else:
            expected = f"exit {status}, stdout {output!r}, empty stderr"
            if result.returncode == 0:
                exe = directory / "program"
                libraries = ["-ldl"] if sys.platform == "linux" else []
                subprocess.run(["cc", obj, *libraries, "-o", exe], check=True, timeout=30)
                result = subprocess.run([exe], input=stdin, capture_output=True, text=True, timeout=15)
                if result.returncode == status and result.stdout == output and not result.stderr:
                    return
        failures += 1
        print(f"{suite} #{count} expected {expected}, got {result.returncode}\n"
              f"{result.stdout}{result.stderr}\n{source}", flush=True)

    def run(source, status=0, output="", *, stdin=None):
        check(source, status, output, None, stdin)

    def reject(source, message=""):
        check(source, None, None, message)

    importlib.import_module(suite).verify(run, reject)
    print(f"{suite} passed {count - failures}/{count}", flush=True)
    return failures


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("suites", nargs="*")
    parser.add_argument("-O", default="0", choices=("0", "1", "2", "3"))
    args = parser.parse_args()
    suites = args.suites or sorted(p.stem for p in Path(__file__).parent.glob("*.py") if p.stem != "verify")
    with tempfile.TemporaryDirectory() as tmp:
        failures = sum(verify(args.compiler.resolve(), Path(tmp), name, "-O" + args.O) for name in suites)
    sys.exit(int(failures != 0))
