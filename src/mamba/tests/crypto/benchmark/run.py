"""Compile Jvav fixtures independently, then measure them against OpenSSL EVP."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shlex
import subprocess
import sys

from summary import summarize, summarize_all


HERE = Path(__file__).resolve().parent
CRYPTO = HERE.parent
CORE = HERE / "compare.c"
# Keep the fixture set and its order consistent with the earlier native comparison.
SOURCES = [CRYPTO / f"{name}.jvav" for name in ("aes", "sha", "aead", "nist", "x25519", "ed25519", "kdf", "mlkem", "rsa")]
SOURCES.append(CRYPTO.parent / "tls" / "mldsa.jvav")

# All paths are relative to the crypto tests. Each group is a separate
# executable, so fixtures can use their own test allocator or random source.
GROUPS = {
    "core": (CORE, SOURCES),
    "auth": (HERE / "auth.c", [HERE / "auth.jvav", CRYPTO / "aead.jvav"]),
    "pbkdf2": (HERE / "pbkdf2.c", [CRYPTO / "password_kdf.jvav"]),
    "aes_modes": (HERE / "aes_modes.c", [CRYPTO / "aes_modes.jvav"]),
    "argon2": (HERE / "argon2.c", [CRYPTO / "argon2_vectors.jvav"]),
    "scrypt": (HERE / "scrypt.c", [CRYPTO / "scrypt_derivation.jvav"]),
    "blake": (CRYPTO / "benchmark_blake.c", [CRYPTO / "blake.jvav"]),
    "ecdsa": (CRYPTO / "benchmark_ecdsa.c", [CRYPTO / "ecdsa_digest.jvav"]),
    "rsa": (CRYPTO / "rsa_benchmark/compare.c", [CRYPTO / "rsa_benchmark/rsa_calls.jvav"]),
    "pq": (HERE / "pq/compare.c", [CRYPTO / "mlkem.jvav", CRYPTO.parent / "tls/mldsa.jvav"]),
    "slhdsa": (CRYPTO / "benchmark_slhdsa.c", [CRYPTO / "slh_signatures.jvav"]),
    "sm": (CRYPTO / "benchmark_sm.c", [CRYPTO / "sm_primitives.jvav"]),
}


def integer(value):
    raw = bytes.fromhex(value).lstrip(b"\0") or b"\0"
    if raw[0] >= 128:
        raw = b"\0" + raw
    return bytes([2, len(raw)]) + raw


def ecdsa_vectors():
    """Encode the three RFC 6979 sample signatures used by verify_https.py."""
    data = bytearray()
    for vector in json.loads((CRYPTO / "nist.json").read_text()):
        body = integer(vector["r"]) + integer(vector["s"])
        prefix = b"\x30\x81" if len(body) >= 128 else b"\x30"
        signature = prefix + bytes([len(body)]) + body
        public_key = bytes.fromhex(vector["signer"])
        data.extend([len(signature), len(public_key)])
        data.extend(signature)
        data.extend(public_key)
    return bytes(data)


def openssl_prefix():
    if "OPENSSL_PREFIX" in os.environ:
        return Path(os.environ["OPENSSL_PREFIX"])
    if sys.platform == "darwin":
        for directory in (Path("/opt/homebrew/opt/openssl"), Path("/usr/local/opt/openssl")):
            if directory.is_dir():
                return directory


def options():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path, help="Mamba compiler with LLVM support")
    parser.add_argument("output", type=Path, help="new output directory")
    parser.add_argument("--openssl-prefix", type=Path, default=openssl_prefix(), help="OpenSSL 3+ installation prefix")
    parser.add_argument("--cpu", default=platform.processor() or platform.machine(), help="CPU model for the report")
    parser.add_argument("--all", action="store_true", help="run every built-in group serially and write a combined report")
    parser.add_argument("--driver", type=Path, default=CORE, help="C driver using timing.h")
    parser.add_argument("--source", type=Path, action="append", help="Jvav fixture for a custom driver, repeat as needed")
    parser.add_argument("--input", type=Path, help="standard input for a custom driver")
    parser.add_argument("--runs", type=int, default=3, help="independent processes")
    parser.add_argument("--pairs", type=int, default=12, help="alternating pairs per workload and process")
    parser.add_argument("--quick", action="store_true", help="smoke run with one process and two pairs")
    args = parser.parse_args()
    args.driver = args.driver.resolve()
    args.output = args.output.resolve()
    args.compiler = args.compiler.resolve()
    if args.output.exists():
        parser.error(f"choose a new output directory, {args.output} already exists")
    if args.all and (args.driver != CORE or args.source or args.input):
        parser.error("--all uses the built-in drivers and fixtures")
    if args.driver == CORE and (args.source or args.input):
        parser.error("the core driver uses its own fixtures")
    if args.driver != CORE and not args.source:
        parser.error("a custom driver requires at least one --source")
    if args.quick:
        args.runs, args.pairs = 1, 2
    if args.runs < 1 or args.pairs < 2 or args.pairs % 2:
        parser.error("use at least one run and an even number of pairs, at least two")
    return args


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def build(args):
    output = args.output
    sources = [path.resolve() for path in args.source or SOURCES]
    cc = shlex.split(os.environ.get("CC", "cc"))
    obj = output / "fixtures.o"
    driver = output / "compare"
    if sys.platform == "darwin":
        library = output / "fixtures.dylib"
        shared = ["-dynamiclib", "-install_name", "@loader_path/" + library.name]
        link = []
    else:
        library = output / "fixtures.so"
        shared = ["-shared", "-Wl,-soname," + library.name]
        link = ["-Wl,-rpath,$ORIGIN"]
    if args.openssl_prefix:
        prefix = args.openssl_prefix.resolve()
        link.extend([f"-I{prefix}/include", f"-L{prefix}/lib", f"-Wl,-rpath,{prefix}/lib"])
    commands = [
        [args.compiler, "-O2", "-c", *sources, "-o", obj],
        [*cc, *shared, obj, "-o", library],
        [*cc, "-O3", "-std=c11", "-Wall", "-Wextra", f"-DPAIRS={args.pairs}", "-I", HERE, args.driver, library, *link, "-lcrypto", "-o", driver],
    ]
    inputs = [args.compiler, args.driver, HERE / "timing.h", *sources]
    hashes = {str(path): sha256(path) for path in inputs}
    for command in commands:
        subprocess.run(command, check=True)
    hashes[library.name] = sha256(library)
    hashes[driver.name] = sha256(driver)
    metadata = {
        "platform": platform.platform(), "cpu": args.cpu, "compiler_sha256": hashes[str(args.compiler)],
        "cc": subprocess.check_output([*cc, "--version"], text=True).splitlines()[0],
        "commands": [shlex.join(map(str, command)) for command in commands],
        "sha256": hashes, "runs": args.runs, "pairs": args.pairs,
        "core": args.driver == CORE,
    }
    if sys.platform == "darwin":
        metadata["dependencies"] = subprocess.check_output(["otool", "-L", library, driver], text=True)
    return metadata


def measure(args):
    folder = args.output
    data = ecdsa_vectors() if args.driver == CORE else args.input.read_bytes() if args.input else b""
    folder.mkdir(parents=True)
    print(f"Building {args.driver.name} in {folder}", flush=True)
    metadata = build(args)
    if data:
        (folder / "input.bin").write_bytes(data)
        metadata["sha256"]["input.bin"] = hashlib.sha256(data).hexdigest()
    for n in range(1, args.runs + 1):
        print(f"CPU comparison {n}/{args.runs}, {args.pairs} pairs per workload", flush=True)
        with (folder / f"run-{n}.csv").open("xb") as raw:
            result = subprocess.run([folder / "compare"], input=data, stdout=raw, stderr=subprocess.PIPE)
        log = result.stderr.decode(errors="replace")
        (folder / f"run-{n}.log").write_text(log)
        if result.returncode:
            sys.stderr.write(log)
            result.check_returncode()
        version = next((line for line in log.splitlines() if line.startswith("OpenSSL ")), None)
        if not version or metadata.setdefault("openssl", version) != version:
            raise ValueError("missing or inconsistent OpenSSL runtime version")
        if n == 1:
            (folder / "environment.json").write_text(json.dumps(metadata, indent=2) + "\n")
    summarize(folder)
    print(folder / "results.md")


def main():
    args = options()
    if not args.all:
        measure(args)
        return
    args.output.mkdir(parents=True)
    (args.output / "groups.json").write_text(json.dumps(list(GROUPS), indent=2) + "\n")
    for name, (driver, sources) in GROUPS.items():
        job = argparse.Namespace(**vars(args))
        job.output = args.output / name
        job.driver, job.source = driver, sources
        measure(job)
    summarize_all(args.output)
    print(args.output / "results.md")


if __name__ == "__main__":
    main()
