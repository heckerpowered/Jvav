"""Noise KK transcript and ordered transport using synthetic test identities."""

import ctypes as c
import shutil
import subprocess

from verify import HERE, I, N, P, run_checks


# Pinned from session_oracle.cjs so the transcript also runs without Node.
TRANSCRIPT = bytes.fromhex(
    "79a631eede1bf9c98f12032cdeadd0e7a079398fc786b88cc846ec89af85a51ad3c79fc7f1ee6698f6085b8b94910bd0"
    "675dd574ed7789310b3d2e7681f3790b466c773b1521fecf36577958371ea52f74d6c3afc833ae00f3b26c94ee894085"
    "cf4af9985a8dff730024b1ffb1506763c76d1e618724be85f3275200be2a9e3a"
    "e7ca2943429608dc6f07218969ffd45519da8579a58b5e97cbc8f8da5b0d0e09"
)


def check_session(lib):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    run = lib.run_session_wire
    run.argtypes = [P, N]
    run.restype = I
    wire = c.create_string_buffer(len(TRANSCRIPT))
    assert run(wire, len(wire)) == 0
    assert wire.raw == TRANSCRIPT
    if node := shutil.which("node"):
        assert subprocess.check_output([node, HERE / "session_oracle.cjs"]) == wire.raw
        print("Node/OpenSSL independently reproduced both messages, the handshake hash and transport digest")
    assert lib[heap + "remaining"]() == live
    assert lib[heap + "dirty_bytes"]() == 0
    for name in ("handshake", "transport"):
        result = lib["run_session_" + name]()
        assert result == 0, (name, result)
        assert lib[heap + "remaining"]() == live, name
        assert lib[heap + "dirty_bytes"]() == 0, name
        print(f"Noise KK {name} lifecycle and rejection checks passed")


if __name__ == "__main__":
    run_checks([(("session", "cryptography_random", "cryptography_heap"), check_session)])
