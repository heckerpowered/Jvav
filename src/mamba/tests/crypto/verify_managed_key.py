"""Managed key policy, rotation, revocation, native page locking and wipe checks."""

from verify import run_checks


def check_release(lib, name):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    status = lib[name]()
    assert lib[heap + "remaining"]() == live, name
    assert lib[heap + "dirty_bytes"]() == 0, name
    if name == "run_managed_native_lock" and status == 77:
        print("Native locked-page test skipped because the host denied the request")
        return
    assert status == 0, (name, status)
    print(f"{name} passed")


def check_lifecycle(lib):
    for group in ("import", "rotate", "vectors", "native_lock"):
        check_release(lib, "run_managed_" + group)


def check_lock_policy(lib):
    check_release(lib, "std.cryptography.key_memory.run_lock_policy")


if __name__ == "__main__":
    support = ("cryptography_random", "cryptography_heap")
    run_checks([
        (("managed_key_lifecycle", *support), check_lifecycle),
        (("managed_key_memory", *support), check_lock_policy),
    ])
