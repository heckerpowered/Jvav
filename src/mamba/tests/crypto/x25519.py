"""Run RFC 7748 X25519 vectors on the host. Add --iterate for the 1000-step test."""

import argparse
import ctypes
from pathlib import Path
import subprocess
import sys
import tempfile


RAW, PUBLIC_KEY, SHARED_SECRET = range(3)
BASE = bytes.fromhex("0900000000000000000000000000000000000000000000000000000000000000")


def check_vectors(run, iterate):
    def evaluate(scalar, u=BASE, operation=RAW, success=True):
        dst = ctypes.create_string_buffer(b"\xa5" * 33, 33)
        result = run(dst, scalar, u, operation)
        assert result == success, (operation, result)
        assert dst[32] == b"\xa5", "write beyond the 32-byte result"
        return dst.raw[:32]

    # RFC 7748 §5.2
    for scalar, u, expected in (
        ("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4",
         "e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c",
         "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"),
        ("4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0ea01d42ca4169e7918ba0d",
         "e5210f12786811d3f4b7959d0538ae2c31dbe7106fc03c3efc4cd549c715a493",
         "95cbde9476e8907d7aade45cb4b873f88b595a68799fa152e6f8f7647aac7957"),
    ):
        actual = evaluate(bytes.fromhex(scalar), bytes.fromhex(u))
        assert actual.hex() == expected, actual.hex()

    k = evaluate(BASE)
    assert k.hex() == "422c8e7a6227d7bca1350b3e2bb7279f7897b87bb6854b783c60e80311ae3079", k.hex()
    if iterate:
        u = BASE
        for _ in range(999):
            k, u = evaluate(k, u), k
        assert k.hex() == "684cf59ba83309552800ef566f2f4d3c1c3887c49360e3875f2eb94d99532c51", k.hex()

    # RFC 7748 §6.1
    alice = bytes.fromhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")
    alice_public = bytes.fromhex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a")
    bob = bytes.fromhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb")
    bob_public = bytes.fromhex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f")
    secret = bytes.fromhex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742")
    assert evaluate(alice, operation=PUBLIC_KEY) == alice_public
    assert evaluate(bob, operation=PUBLIC_KEY) == bob_public
    assert evaluate(alice, bob_public, SHARED_SECRET) == secret
    assert evaluate(bob, alice_public, SHARED_SECRET) == secret

    # Toggling clamped scalar bits or changing the encoding of u = 9
    # must leave the result unchanged.
    toggled = bytes([alice[0] ^ 7]) + alice[1:31] + bytes([alice[31] ^ 0xc0])
    assert evaluate(toggled) == alice_public
    for u in (2**255 + 9, 2**255 - 19 + 9):
        assert evaluate(alice, u.to_bytes(32, "little")) == alice_public
    for u in (bytes(32), (1).to_bytes(32, "little")):
        assert evaluate(alice, u) == bytes(32)
        assert evaluate(alice, u, SHARED_SECRET, success=False) == bytes(32)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("-O", choices="0123sz", default="2")
    parser.add_argument("--machine", help="native machine target, e.g. aarch64_darwin")
    parser.add_argument("--iterate", action="store_true")
    args = parser.parse_args()
    flags = ["-c", "-O" + args.O]
    if args.machine:
        flags = ["--emit-machine-object", args.machine, "--entry", "run_x25519"]
    with tempfile.TemporaryDirectory() as directory:
        obj = Path(directory, "x25519.o")
        library = Path(directory, "x25519.so")
        source = Path(__file__).with_suffix(".jvav")
        subprocess.run([args.compiler.resolve(), *flags, source, "-o", obj], check=True)
        shared = "-dynamiclib" if sys.platform == "darwin" else "-shared"
        subprocess.run(["cc", shared, obj, "-o", library], check=True)
        run = ctypes.CDLL(str(library)).run_x25519
        run.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
        run.restype = ctypes.c_int
        check_vectors(run, args.iterate)


if __name__ == "__main__":
    main()
