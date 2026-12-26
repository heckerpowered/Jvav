"""Run the two compiled renderers from a POSIX terminal. See README.md for build commands."""
import hashlib
import json
import os
from pathlib import Path
from statistics import median
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
work = root / ".lakers" / "bench"
ramp = work / "ramp"


def command(language, mode):
    args = [str(work / language), mode]
    if language == "cpp":
        args.append(str(ramp))
    return args


def check_frames():
    table = subprocess.check_output(command("jvav", "ramp"))
    if len(table) != 256:
        raise RuntimeError("Expected 256 brightness levels")
    ramp.write_bytes(table)
    data = subprocess.check_output(command("jvav", "dump"))
    if len(data) != 600 * 161 * 48 or data != subprocess.check_output(command("cpp", "dump")):
        raise RuntimeError("Mismatched 160 x 48 frames")
    return hashlib.sha256(data).hexdigest()


def measure(language, mode):
    completed = subprocess.run(command(language, mode), check=True, stderr=subprocess.PIPE)
    frames, elapsed_ns, checksum = map(int, completed.stderr.split())
    if frames != 6000 or elapsed_ns <= 0:
        raise RuntimeError(completed.stderr)
    return dict(language=language, mode=mode, frames=frames, elapsed_ns=elapsed_ns,
                checksum=checksum, fps=frames * 1e9 / elapsed_ns)


def main():
    size = os.get_terminal_size()
    if size.columns < 161 or size.lines < 49:
        sys.exit("Use a terminal at least 161 columns by 49 rows.")
    digest = check_frames()
    samples = []
    with (work / "results.jsonl").open("w") as log:
        print(json.dumps(dict(terminal=os.environ.get("TERM_PROGRAM"), size=list(size),
                              frames_sha256=digest)), file=log, flush=True)
        for mode in ("pure", "terminal"):
            for trial in range(5):
                order = ("jvav", "cpp") if trial % 2 == 0 else ("cpp", "jvav")
                for language in order:
                    if os.get_terminal_size() != size:
                        sys.exit("Terminal resized during the benchmark")
                    print(f"{mode} {trial+1}/5 {language}", flush=True)
                    sample = measure(language, mode)
                    if samples and sample["checksum"] != samples[0]["checksum"]:
                        raise RuntimeError("Timed runs disagree")
                    samples.append(sample)
                    print(json.dumps(sample), file=log, flush=True)
    for mode in ("pure", "terminal"):
        for language in ("jvav", "cpp"):
            rates = [s["fps"] for s in samples if s["language"] == language and s["mode"] == mode]
            print(f"{mode:10} {language:4} {median(rates):8.1f} FPS (median of five)")


if __name__ == "__main__":
    main()
