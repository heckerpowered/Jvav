"""Signed single- and multi-recipient application messages on hosted native targets."""

import ctypes as c
import hashlib
import shutil
import subprocess

from verify import HERE, I, N, P, run_checks


def check_wire(lib):
    run = lib.run_message_wire
    run.argtypes = [P, N, I]
    run.restype = I
    size = 32 + 61 + sum(32 + 2 + 63 + kem for kem in (768, 1088, 1568)) + 28 + 6 + 64
    output = c.create_string_buffer(size)
    assert run(output, size, 0) == 0
    stream, packet = output.raw[:32], output.raw[32:]
    public = bytes.fromhex("3b6a27bcceb6a42d62a3a8d02a6f0d73653215771de243a63ac048a18b59da29")
    context = hashlib.sha256(b"Jvav message context" + public + stream + b"app\0context").digest()
    assert packet[:61] == b"Jvav signed message\x01" + context + (1).to_bytes(8, "big") + b"\x03"
    assert run(output, size, 1) == 0
    if not shutil.which("node"):
        print("Node unavailable, skipped optional messages interoperability check")
        return
    oracle = subprocess.run(["node", HERE / "messages_oracle.cjs"], input=output.raw, stdout=subprocess.PIPE, check=True)
    if not oracle.stdout:
        print("Node ML-KEM unavailable, skipped optional messages interoperability check")
        return
    assert len(oracle.stdout) == size
    assert run(oracle.stdout, size, 1) == 0
    print("Jvav and Node/OpenSSL exchanged and opened three-recipient signed packets both ways")


def check_messages(lib):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    for case in ("identities", "recipients", "window", "authentication"):
        result = lib["run_message_" + case]()
        assert result == 0, (case, result)
        assert lib[heap + "remaining"]() == live, case
        assert lib[heap + "dirty_bytes"]() == 0, case
        print(f"std.cryptography.messages {case} passed")
    check_wire(lib)
    assert lib[heap + "remaining"]() == live
    assert lib[heap + "dirty_bytes"]() == 0


if __name__ == "__main__":
    run_checks([(("messages", "cryptography_heap"), check_messages)])
