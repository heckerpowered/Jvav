"""Exercise std.cryptography natively with the same vectors as the span-based API."""

from verify import check_ed25519, check_hashes, check_mlkem, run_checks
from verify_https import check_nist, check_rsa


def check_group(lib, name):
    result = lib["run_" + name]()
    assert result == 0, (name, result)
    print(f"std.cryptography {name} passed")


def check_examples(lib):
    for name in ("bytes", "hash_inputs", "incremental", "mac", "packets", "keys", "ml_kem", "hybrid_encryption"):
        check_group(lib, name)


def check_vectors(lib):
    heap = "std.memory.resource."
    live = lib[heap + "remaining"]()
    for name in ("borrowed_input", "lifetime", "entropy_failure", "hybrid_vector", "interop"):
        check_group(lib, name)
        assert lib[heap + "remaining"]() == live, name
        assert lib[heap + "dirty_bytes"]() == 0, name

    for check in (check_hashes, check_ed25519, check_nist, check_rsa, check_mlkem):
        check(lib)
        assert lib[heap + "remaining"]() == live, check.__name__
        assert lib[heap + "dirty_bytes"]() == 0, check.__name__
    print("std.cryptography released all allocations and wiped secret payloads")


if __name__ == "__main__":
    run_checks([
        ("cryptography", check_examples),
        (("cryptography_vectors", "cryptography_random", "cryptography_heap"), check_vectors),
    ])
