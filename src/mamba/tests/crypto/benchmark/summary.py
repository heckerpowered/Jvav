"""Rebuild a matched CPU report from the run-N.csv files in one directory."""

from collections import Counter
import csv
import json
from pathlib import Path
from statistics import median
import sys


HEADER = "suite,operation,message_bytes,pair,first,jvav_calls,jvav_ns,openssl_calls,openssl_ns".split(",")
SUMMARY = "suite,operation,message_bytes,jvav_us,openssl_us,paired_ratio,min_run_ratio,max_run_ratio".split(",")
CORE_COUNTS = {"single": 14, "reuse": 16, "rotating": 3, "digests": 24, "records": 42}
TITLES = {
    "single": "One-shot calls",
    "incremental": "Incremental hashing and message authentication",
    "reuse": "OpenSSL key or context reuse",
    "rotating": "Rotating keys",
    "digests": "Digest sizes with OpenSSL context reuse",
    "records": "One-shot authenticated encryption and decryption",
}


def load(path):
    rows = {}
    with path.open(newline="") as source:
        reader = csv.reader(source)
        if next(reader, None) != HEADER:
            raise ValueError(f"unexpected CSV header in {path}")
        for suite, name, size, pair, first, j_calls, j_ns, o_calls, o_ns in reader:
            key = suite, name, int(size)
            samples = rows.setdefault(key, [])
            if int(pair) != len(samples) or first != ("jvav" if len(samples) % 2 == 0 else "openssl"):
                raise ValueError(f"invalid order in {path} for {key}, pair {pair}")
            j_calls, j_ns, o_calls, o_ns = map(int, (j_calls, j_ns, o_calls, o_ns))
            if min(j_calls, j_ns, o_calls, o_ns) <= 0 or key[2] < 0:
                raise ValueError(f"invalid measurement in {path} for {key}, pair {pair}")
            jvav = j_ns / j_calls / 1000
            openssl = o_ns / o_calls / 1000
            samples.append((jvav, openssl, jvav / openssl))
    if not rows:
        raise ValueError(f"empty timing data in {path}")
    return rows


def summarize(folder):
    info_path = folder / "environment.json"
    info = json.loads(info_path.read_text()) if info_path.is_file() else {}
    count = info.get("runs", len(list(folder.glob("run-*.csv"))))
    paths = [folder / f"run-{i}.csv" for i in range(1, count + 1)]
    if not paths or set(paths) != set(folder.glob("run-*.csv")):
        raise ValueError(f"missing or unexpected run files in {folder}")
    runs = [load(path) for path in paths]
    keys = runs[0].keys()
    pairs = info.get("pairs", len(next(iter(runs[0].values()))))
    if pairs < 2 or pairs % 2 or any(run.keys() != keys or any(len(v) != pairs for v in run.values()) for run in runs):
        raise ValueError("inconsistent workload sets or incomplete timing pairs")
    if info.get("core") and Counter(suite for suite, _, _ in keys) != CORE_COUNTS:
        raise ValueError("incomplete core workload set")

    report = ["# Jvav and OpenSSL CPU time", ""]
    if info:
        report += [f"{info['cpu']} · {info['platform']} · {info['openssl']} · [Build details](environment.json)", ""]
    if count == 1 and pairs == 2:
        report += ["**Smoke run.** Two pairs check the harness and outputs. Rerun with more samples before comparing performance.", ""]
    processes = "1 process" if count == 1 else f"{count} processes"
    report += [
        f"{len(keys)} workloads · {processes} · {pairs} alternating pairs per process",
        "",
        "Times are median process CPU microseconds per operation. The ratio is the median of the paired Jvav / OpenSSL times. "
        "A ratio below 1 favors Jvav. The range spans the individual process medians.",
        "",
        " · ".join(f"[Run {i}]({path.name})" for i, path in enumerate(paths, 1)) + " · [Summary CSV](summary.csv)",
        "",
    ]
    if info.get("core"):
        report += [
            "The Jvav side always calls the native one-shot fixtures. EVP reuses keys or contexts where indicated. "
            "X25519-reuse-keys still creates a fresh derivation context on each call. "
            "One-shot ECDSA hashes the message on both sides. The other ECDSA rows use precomputed digests. "
            "Bytes count message or digest input, excluding keys, nonces, additional authenticated data and tags.",
            "",
        ]
    rows = []
    with (folder / "summary.csv").open("w", newline="") as target:
        writer = csv.writer(target)
        writer.writerow(SUMMARY)
        for section in dict.fromkeys(key[0] for key in keys):
            report += [
                f"## {TITLES.get(section, section)}", "",
                "| Operation | Bytes | Jvav (µs) | OpenSSL (µs) | Ratio | Run range |",
                "| --- | ---: | ---: | ---: | ---: | ---: |",
            ]
            for key in keys:
                suite, name, size = key
                if suite != section:
                    continue
                samples = [row for run in runs for row in run[key]]
                jvav, openssl, ratio = map(median, zip(*samples))
                per_run = [median(row[2] for row in run[key]) for run in runs]
                low, high = min(per_run), max(per_run)
                rows.append((suite, name, size, jvav, openssl, ratio, low, high))
                writer.writerow(rows[-1])
                report.append(f"| {name} | {size} | {jvav:.4f} | {openssl:.4f} | {ratio:.3f} | {low:.3f}–{high:.3f} |")
            report.append("")
    (folder / "results.md").write_text("\n".join(report))
    return rows


def summarize_all(folder):
    groups = json.loads((folder / "groups.json").read_text())
    if not groups or len(set(groups)) != len(groups) or not all(name.isidentifier() for name in groups):
        raise ValueError("expected distinct benchmark group names")
    environment = {}
    combined = []
    overview = []
    for name in groups:
        group = folder / name
        info = json.loads((group / "environment.json").read_text())
        for key in ("cpu", "platform", "openssl", "cc", "compiler_sha256", "runs", "pairs"):
            if environment.setdefault(key, info[key]) != info[key]:
                raise ValueError(f"{key} changed in {name}")
        rows = summarize(group)
        ratios = [row[5] for row in rows]
        combined.extend((name, *row) for row in rows)
        overview.append(f"| [{name}]({name}/results.md) | {len(rows)} | {sum(r <= 1 for r in ratios)} | {min(ratios):.3f} | {median(ratios):.3f} | {max(ratios):.3f} |")
    with (folder / "summary.csv").open("w", newline="") as target:
        writer = csv.writer(target)
        writer.writerow(["group", *SUMMARY])
        writer.writerows(combined)

    runs, pairs = environment["runs"], environment["pairs"]
    report = [
        "# Jvav and OpenSSL CPU time", "",
        f"{environment['cpu']} · {environment['platform']} · {environment['openssl']}", "",
        f"{len(combined)} workloads · {runs} independent process runs per group · {pairs} alternating pairs per run",
        "", f"Compiler SHA-256 `{environment['compiler_sha256']}`", "",
        "[Combined CSV](summary.csv) · Open each group for timings, input details, build commands and raw pairs.", "",
        "Each row gives the median paired Jvav / OpenSSL CPU time. Values below 1 favor Jvav. "
        "The group statistics give each workload equal weight. Input sizes and the use of cached OpenSSL keys vary by row.", "",
    ]
    if runs == 1 and pairs == 2:
        report += ["**Smoke run.** Use more samples for performance comparisons.", ""]
    report += [
        "| Group | Rows | Ratio ≤ 1 | Minimum | Median | Maximum |",
        "| --- | ---: | ---: | ---: | ---: | ---: |", *overview, "",
        "## Workloads with higher Jvav CPU time", "",
        "Run ranges span the process-level median ratios. Small differences can change sign between runs.", "",
        "| Group | Mode | Operation | Bytes | Jvav (µs) | OpenSSL (µs) | Ratio | Run range |",
        "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for group, mode, op, size, jvav, openssl, ratio, low, high in sorted(combined, key=lambda row: -row[6]):
        if ratio > 1:
            report.append(f"| {group} | {mode} | {op} | {size} | {jvav:.4f} | {openssl:.4f} | {ratio:.3f} | {low:.3f}–{high:.3f} |")
    (folder / "results.md").write_text("\n".join(report) + "\n")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} output-directory")
    path = Path(sys.argv[1])
    if (path / "groups.json").is_file():
        summarize_all(path)
    else:
        summarize(path)
