"""Compare the hosted LLVM crypto dispatcher and the portable implementations."""

import ctypes as c
import hashlib
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile

from verify import HERE, I, N, P, build_library, check_aes, check_ed25519, check_hashes, check_mlkem
from verify_https import aead_function, check_aead, check_nist
from verify_sm import check_sm4, sm4_function
from x25519 import BASE, check_vectors


def compile_primitives(compiler, directory, portable):
    sources = [HERE / name for name in ("aes.jvav", "aes_modes.jvav", "aead.jvav", "sha.jvav", "nist.jvav",
                                        "ecdsa_digest.jvav", "x25519.jvav", "ed25519.jvav", "mlkem.jvav", "sm_primitives.jvav")]
    if portable:
        compiler = [*compiler, "--no-simd"]
    name = "portable" if portable else "dispatch"
    path = directory / (name + ".ll")
    subprocess.run([*compiler, "--emit-llvm", *sources, "-o", path], check=True)
    ir = path.read_text()
    assert '"jvav.constant_time"' in ir
    assert ('.hw"' in ir) == (not portable)
    if portable:
        assert "msr DIT" not in ir and "jvav.fixed_base" not in ir
        assert '"jvav.mlkem"' not in ir and '"jvav.sm4"' not in ir
    else:
        assert "load atomic" in ir and ".capability" in ir
        assert "nist.verify_accumulate" in ir
        assert "store volatile <16 x i8>" in ir
        kernels = [line for line in ir.splitlines() if line.startswith("define ") and '.hw"' in line]
        for operation in ("aes.expand", "aes_cbc.crypt_blocks", "aes_xts.crypt_blocks", "aes_gcm.crypt_groups", "aes_gcm.absorb_groups",
                          "aes_ccm.seal_blocks", "aes_ccm.open_blocks", "aes_ccm.crypt_groups", "sha2.blocks256", "nist.verify_product", "nist.verify_square"):
            assert any(operation in line for line in kernels), operation
        if 'target triple = "x86_64' in ir:
            assert "cpuid" in ir and "llvm.x86.aesni" in ir and "llvm.x86.sha256rnds2" in ir
            assert re.search(r"\bmul (?:nuw )?i128 ", ir)
            assert "msr DIT" not in ir
        else:
            assert any("legacy.compress_sha1" in line for line in kernels)
            assert "llvm.aarch64.crypto.sha1c" in ir and "llvm.aarch64.crypto.sha1su1" in ir
            assert "llvm.aarch64.crypto.aese" in ir and "sha256h2 " in ir
            assert "llvm.aarch64.crypto.sha512h" in ir and "bcax " in ir
            assert 'asm "mul ' in ir and "umulh " in ir
            for operation in ("aes_gcm.seal_groups", "sha2.blocks512", "sha3.permute_pair", "chacha20.xor_groups", "chacha20.xor_bulk"):
                assert any(operation in line for line in kernels), operation
            if re.search(r'target triple = "(?:arm64|aarch64).*(?:apple|linux)', ir):
                assert '"jvav.dit"' in ir and '"jvav.dit.dispatch"' in ir and "jvav.fixed_base" in ir
                # LLVM must keep promoted pointer loads out of the guarded call sequence.
                lines = ir.splitlines()
                calls = [i for i, line in enumerate(lines) if ' call ' in line and '.dispatch.hw"(' in line]
                assert calls
                for i in calls:
                    assert 'asm sideeffect "mrs ' in lines[i - 1] and 'msr DIT' in lines[i - 1], lines[i - 1:i + 2]
                    assert 'asm sideeffect "msr DIT' in lines[i + 1], lines[i - 1:i + 2]
                assert ir.count("msr DIT, #1") == ir.count("msr DIT, $0") > 0
                assert '"jvav.poly1305.batch"' in ir and "llvm.aarch64.neon.ld4" in ir
                assert "llvm.aarch64.neon.umull" in ir
                assert '"jvav.mlkem"' in ir and '"jvav.sm4"' in ir
                assert "llvm.aarch64.neon.tbl4" in ir
                assert "llvm.aarch64.crypto.eor3u" in ir
                for operation in ("expand", "encrypt_words", "decrypt_words", "encrypt_four", "ccm_open_blocks", "ccm_seal_blocks"):
                    variants = [line for line in kernels if "sm4." + operation + "$" in line]
                    assert len(variants) == 2 and sum(".sha3.dispatch.hw" in line for line in variants) == 1, (operation, variants)
                # All three public widths retain a checked software fallback.
                for operation in ("field_product_words", "order_product_words", "inverse_coordinate_words", "inverse_order_words", "scale_point", "comb_scale_words"):
                    selected = [line for line in kernels if "nist." + operation + "$" in line and ".dispatch.hw" in line]
                    assert len(selected) == 3, (operation, selected)
                for operation in ("x25519.ladder", "x25519.base_ladder", "ed25519.scale_base",
                                  "ed25519.scale_point", "ed25519.root_power", "poly1305.aead_blocks",
                                  "ed25519.reduce_scalar", "ed25519.multiply_add", "poly1305.full_blocks",
                                  "chacha20_poly1305.seal_groups", "mlkem.ntt", "mlkem.inverse_ntt", "mlkem.accumulate",
                                  "sm2.add_points", "sm2.scale_point", "sm2.comb_scale_words", "sm4.expand", "sm4.encrypt_words",
                                  "sm4.decrypt_words", "sm4.encrypt_four", "sm4.ccm_seal_blocks", "sm4.ccm_open_blocks"):
                    assert any(operation in line and ".dispatch.hw" in line for line in kernels), operation
    lib = build_library(compiler, sources, directory / (name + ".o"))
    check_aes(lib)
    check_hashes(lib, extra_capacity=4)
    check_legacy_sha1(lib.run_legacy_sha1)
    check_squeeze(lib.run_sha)
    check_aead(aead_function(lib))
    check_nist(lib)
    check_mlkem(lib)
    check_sm4(lib)
    check_ed25519(lib)
    lib.run_x25519.argtypes = [P, P, P, I]
    lib.run_x25519.restype = I
    check_vectors(lib.run_x25519, False)
    lib.run_clear.argtypes = [P, N]
    lib.run_clear.restype = None
    for n in (*range(66), 255, 256, 257, 4096):
        buf = c.create_string_buffer(b"!" * (n + 2), n + 2)
        lib.run_clear(c.byref(buf, 1), n)
        assert buf.raw == b"!" + bytes(n) + b"!"
    return lib


def check_legacy_sha1(run):
    run.argtypes = [P, P, N]
    run.restype = None
    for length in (0, 1, 3, 55, 56, 57, 63, 64, 65, 119, 120, 127, 128, 129, 4096):
        data = bytes(i % 251 for i in range(length))
        source = c.create_string_buffer(b"!" + data)
        output = c.create_string_buffer(b"!" * 22, 22)
        run(c.byref(output, 1), c.byref(source, 1), length)
        assert output.raw == b"!" + hashlib.sha1(data).digest() + b"!", length
    print("Legacy SHA-1 padding boundaries and unaligned buffers passed")


def check_squeeze(run):
    # Exercise partial lanes and full output-rate boundaries on both paths.
    for op, rate, shake in ((10, 168, hashlib.shake_128), (11, 136, hashlib.shake_256)):
        msg = bytes(range(rate)) * 2 + b"tail"
        for size in (0, 1, 7, 8, 9, rate - 1, rate, rate + 1, rate * 2, rate * 2 + 7):
            out = c.create_string_buffer(b"!" * (size + 2), size + 2)
            run(c.byref(out, 1), size, msg, len(msg), op)
            assert out.raw == b"!" + shake(msg).digest(size) + b"!", (op, size)
    print("SHAKE partial lanes, exact rates and output boundaries passed")


def check_poly1305(native, scalar):
    # RFC 8439 §2.5 evaluated as integers independently of either limb layout.
    rng = random.Random(8439)
    for n in (15, 16, 17, 511, 512, 513, 639, 640, 641, 1023, 1024, 1025, 4097):
        for key, msg in ((b"\xff" * 32, b"\xff" * n), (rng.randbytes(32), rng.randbytes(n))):
            r = int.from_bytes(key[:16], "little") & 0x0ffffffc0ffffffc0ffffffc0fffffff
            h = 0
            for offset in range(0, n, 16):
                block = int.from_bytes(msg[offset:offset + 16] + b"\x01", "little")
                h = (h + block) * r % (2**130 - 5)
            tag = ((h + int.from_bytes(key[16:], "little")) % 2**128).to_bytes(16, "little")
            assert native(5, 16, key, src=msg) == scalar(5, 16, key, src=msg) == tag
    print("Poly1305 batch boundaries and carries passed")


def check_keccak_pair(dispatch, portable):
    def permute(lib, words, paired):
        run = lib.run_keccak_pair
        run.argtypes = [P, c.c_bool]
        run.restype = None
        state = (c.c_uint64 * 52)(123, *words, 456)
        run(c.byref(state, 8), paired)
        assert (state[0], state[51]) == (123, 456)
        return state[1:51]

    rng = random.Random(202)
    cases = [[0] * 50, list(range(25)) + [0] * 25, [0] * 25 + list(range(25))]
    cases.extend([rng.getrandbits(64) for _ in range(50)] for _ in range(48))
    for words in cases:
        expected = permute(portable, words, False)
        assert permute(portable, words, True) == expected
        assert permute(dispatch, words, False) == expected
        assert permute(dispatch, words, True) == expected
    print("Paired Keccak states matched independent portable permutations")


def compare(dispatch, portable):
    check_keccak_pair(dispatch, portable)
    # Exercise transitions between the four-block counter path and tails.
    fast_sm4, slow_sm4 = sm4_function(dispatch), sm4_function(portable)
    rng = random.Random(8998)
    for size in (63, 64, 65, 127, 128, 129, 4097):
        message, key, nonce, aad = rng.randbytes(size), rng.randbytes(16), rng.randbytes(12), rng.randbytes(19)
        for mode in (0, 2):
            packet = slow_sm4(mode, message, size + 16, key, nonce, aad)
            assert fast_sm4(mode, message, size + 16, key, nonce, aad) == packet
            assert fast_sm4(mode + 1, packet, size, key, nonce, aad) == message
    print("SM4 counter groups and tails matched the portable implementation")
    for size in (16, 24, 32):
        key = bytes(range(size))
        for i in range(16):
            plain = bytes(range(16 * i, 16 * i + 16))
            expected = c.create_string_buffer(16)
            assert portable.run_aes(expected, plain, key, size, 0)
            # Unaligned, in-place input and output with guard bytes on both sides.
            block = c.create_string_buffer(b"!" + plain + b"!", 18)
            ptr = c.byref(block, 1)
            assert dispatch.run_aes(ptr, ptr, key, size, 0)
            assert block.raw == b"!" + expected.raw + b"!"
            assert dispatch.run_aes(ptr, ptr, key, size, 1)
            assert block.raw == b"!" + plain + b"!"

    native, scalar = aead_function(dispatch), aead_function(portable)
    check_poly1305(native, scalar)
    for op, key_size, tag in ((0, 16, 16), (0, 32, 16), (2, 32, 16), (7, 16, 16), (9, 16, 8)):
        key = bytes(range(key_size))
        lengths = (0, 1, 15, 16, 17, 63, 64, 65, 127, 128, 129, 255, 256, 257, 16384)
        if op == 2:
            lengths += (511, 512, 513, 1023, 1024, 1025, 1450, 1535, 1536, 1537,
                        2559, 2560, 2561, 3071, 3072, 3073, 5119, 5120, 5121)
        if op in (0, 7, 9):
            # Exercise the low-byte carry at counter 256 and the partial block after it.
            lengths += (4095, 4096, 4097)
        for n in lengths:
            iv = n.to_bytes(12, "big")
            msg = (bytes(range(256)) * 64)[:n]
            aad = bytes(range(n if op in (0, 7, 9) and 63 <= n <= 129 else n % 33))
            if op == 2 and n == 1537:
                aad = bytes(range(129))
            sealed = native(op, n + tag, key, iv, aad, msg)
            assert sealed == scalar(op, n + tag, key, iv, aad, msg), (op, key_size, n)
            assert native(op + 1, n, key, iv, aad, sealed) == msg
            check_ranges = (op in (0, 7, 9) and n == 129) or (op == 2 and n == 1537)
            if check_ranges:
                for call in (native, scalar):
                    for pos in (0, 63, 64, 127, 128):
                        bad_aad = aad[:pos] + bytes([aad[pos] ^ 1]) + aad[pos + 1:]
                        call(op + 1, n, key, iv, bad_aad, sealed, ok=False)
                        bad = sealed[:pos] + bytes([sealed[pos] ^ 1]) + sealed[pos + 1:]
                        call(op + 1, n, key, iv, aad, bad, ok=False)
            if n == 17 or check_ranges:
                for i in range(n, n + tag):
                    bad = sealed[:i] + bytes([sealed[i] ^ 1]) + sealed[i + 1:]
                    for call in (native, scalar):
                        call(op + 1, n, key, iv, aad, bad, ok=False)
    key, iv = bytes(range(32)), bytes(range(12))
    for op, limit in ((11, 512), (12, 576), (13, 2560), (14, 3136)):
        for n in (limit - 1, limit, limit + 1):
            args = (op, n, key, iv, b"", bytes(n))
            assert native(*args, ok=n <= limit) == scalar(*args, ok=n <= limit)
    print("AES in place, record and counter boundaries, invalid tags and secure clearing passed")

    rng = random.Random(8032)
    for key in (bytes(32), b"\xff" * 32, *(rng.randbytes(32) for _ in range(12))):
        peer = rng.randbytes(32)
        for op in (0, 1, 2):
            u = BASE if op == 1 else peer
            a, b = c.create_string_buffer(32), c.create_string_buffer(32)
            assert dispatch.run_x25519(a, key, u, op) == portable.run_x25519(b, key, u, op) == 1
            assert a.raw == b.raw
            if op == 1:
                assert dispatch.run_x25519(b, key, BASE, 0) == 1 and a.raw == b.raw
        msg = rng.randbytes(rng.randrange(1024))
        outputs = []
        for op, size in ((0, 32), (1, 64)):
            a, b = c.create_string_buffer(size), c.create_string_buffer(size)
            assert dispatch.run_ed(a, key, msg, len(msg), op) == portable.run_ed(b, key, msg, len(msg), op) == 1
            assert a.raw == b.raw
            outputs.append(a.raw)
        public, signature = outputs
        changed = bytes([signature[0] ^ 1]) + signature[1:]
        for lib in (dispatch, portable):
            assert lib.run_ed(signature, public, msg, len(msg), 2) == 1
            assert not lib.run_ed(changed, public, msg, len(msg), 2)
    # Identity, noncanonical y coordinates and zero x with a sign bit.
    p = 2**255 - 19
    for value in (0, 1, p - 1, p, p + 1, 2**255 + 1, 2**255 + p - 1, 2**256 - 1):
        pk = value.to_bytes(32, "little")
        for lib in (dispatch, portable):
            assert not lib.run_ed(bytes(64), pk, b"", 0, 2)
    print("Fixed and variable base X25519, Ed25519 keys and signatures match the portable implementation")


def check_field25519(compiler, directory):
    lib = build_library(compiler, [HERE / "field25519.jvav"], directory / "field.o")
    words = c.c_uint64 * 5
    run = lib.run_field25519
    run.argtypes = [words, words, words, c.c_bool]
    run.restype = None
    rng = random.Random(7748)
    mask = (1 << 51) - 1
    modulus = (1 << 255) - 19
    limits = [0, 1, mask, (1 << 64) - 1]
    for bit in (13, 26, 39, 51):
        limits.extend(((1 << bit) - 1, 1 << bit))
    cases = [[v] * 5 for v in limits] + [[mask - 18] + [mask] * 4]
    cases.extend([rng.getrandbits(64) for _ in range(5)] for _ in range(4096))
    for a, b in zip(cases, reversed(cases)):
        x, y = (sum(v << (51 * i) for i, v in enumerate(limbs)) for limbs in (a, b))
        for squared, expected in ((False, x * y % modulus), (True, x * x % modulus)):
            out = words()
            run(out, words(*a), words(*b), squared)
            # Check canonical limbs directly. Serializing first would reduce again.
            assert list(out) == [(expected >> (51 * i)) & mask for i in range(5)]
    print(len(cases), "field products and squares passed")


def check_arithmetic(compiler, directory):
    source = HERE / "checked_arithmetic.jvav"
    path = directory / "checked.ll"
    subprocess.run([*compiler, "--emit-llvm", source, "-o", path], check=True)
    ir = path.read_text()
    assert '"jvav.constant_time"' in ir and "optnone" in ir
    assert " mul " not in ir and " select " not in ir
    assert ir.count('asm sideeffect "", "=r,0"') == 26
    if "-O2" in compiler or "-O3" in compiler:
        fold = ir.split("define i64 @fold_words(", 1)[1].split("\n}", 1)[0]
        assert "mix_word" not in fold and "br i1" not in fold and "alloca" not in fold
    lib = build_library(compiler, [source], directory / "checked.o")
    for fn in (lib.fold_words, lib.masked_product):
        fn.argtypes = [c.c_uint64, c.c_uint64]
        fn.restype = c.c_uint64
    mask = (1 << 64) - 1
    for seed in (0, 1, 0x123456789abcdef0, mask):
        for value in (0, 1, (1 << 26) - 1, 1 << 26, 1 << 63, mask):
            assert lib.masked_product(seed, value) == (seed * (value & 0x3ffffff)) & mask
            # Both loop-carried accumulators must reach the exit and the next loop.
            x, y = seed, value
            for _ in range(17):
                x = ((x << 3) ^ y) & mask
                y = (y + (x >> 7)) & mask
            for j in range(7, -1, -1):
                x ^= y << j
            assert lib.fold_words(seed, value) == (x + y) & mask
    print("Checked multiplication, scalar calls and loop exit values passed")


def check_rejections(compiler, directory):
    path = directory / "reject.jvav"
    for body, reason in (("if (x > 2) return x + 1; return 0", "constant_time permits"),
                         ("return x << x", "shift count"),
                         ("return a[x] as usize", "index is public")):
        for element in ("byte", "uint8"):
            path.write_text(f"import std.memory\nconstant_time fun f(x: usize, a: span<view {element}>): usize {{ {body} }}\n")
            result = subprocess.run([*compiler, "--locale", "en", "-c", path, "-o", directory / "bad.o"], capture_output=True, text=True)
            assert result.returncode == 1 and reason in result.stderr, result
    print("Constant-time branch, shift and indexing restrictions passed")


def check_scalar_clock(compiler, directory):
    # TOTP brings in the wall clock. Its unused floating-point conversions
    # must not prevent integer clients from building without SIMD.
    source = directory / "clock.jvav"
    command = [*compiler, "--no-simd", "--locale", "en", "-c", source, "-o", directory / "clock.o"]
    source.write_text("import std.time\nfun whole_seconds(n: int64): int64 = nanoseconds(n).seconds\n")
    subprocess.run(command, check=True)
    source.write_text("import std.time\nfun fractional_seconds(n: int64): double = nanoseconds(n).seconds_f64\n")
    result = subprocess.run(command, capture_output=True, text=True)
    assert result.returncode == 1 and "SIMD disabled" in result.stderr, result
    print("Scalar clock accepted integer conversions and rejected floating-point use")


if __name__ == "__main__":
    if len(sys.argv) < 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba [-O2] with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        check_rejections(sys.argv[1:], directory)
        check_scalar_clock(sys.argv[1:], directory)
        # UEFI uses ARM64 SEH frame directives too. Run the machine verifier
        # on a real non-leaf, register-heavy constant_time implementation.
        subprocess.run([sys.argv[1], "-O3", "-c", "--target", "aarch64_uefi", HERE / "nist.jvav", "-o", directory / "nist-uefi.obj"], check=True)
        check_arithmetic(sys.argv[1:], directory)
        check_field25519(sys.argv[1:], directory)
        compare(compile_primitives(sys.argv[1:], directory, False),
                compile_primitives(sys.argv[1:], directory, True))
