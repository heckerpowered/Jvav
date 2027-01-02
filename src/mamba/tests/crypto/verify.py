"""Native crypto regression vectors. Run with the path to the Mamba compiler."""

import ctypes as c
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
P = c.c_void_p
N = c.c_size_t
I = c.c_int


def check_hashes(lib, *, extra_capacity=0):
    run = lib.run_sha
    run.argtypes = [P, N, P, N, I]
    run.restype = None
    names = ("sha224", "sha256", "sha384", "sha512", "sha512_224", "sha512_256",
             "sha3_224", "sha3_256", "sha3_384", "sha3_512", "shake_128", "shake_256")
    # NIST worked examples, first 32 output bytes for SHAKE128.
    for name, data, digest in (
        ("sha256", b"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
        ("sha3_256", b"", "a7ffc6f8bf1ed76651c14756a061d662f580ff4de43b49fa82d80a4b80f8434a"),
        ("shake_128", b"", "7f9c2ba4e88f827d616045507605853ed73b8093f6efbc88eb1a6eacfa66ef26"),
    ):
        out = c.create_string_buffer(32)
        run(out, len(out), data, len(data), names.index(name))
        assert out.raw.hex() == digest, name
    for op, name in enumerate(names):
        for data in (b"", b"abc", *(bytes(range(n)) for n in
                                  (55, 56, 63, 64, 111, 112, 127, 128, 135, 136, 167, 168)), bytes(range(256)) * 4):
            h = hashlib.new(name, data)
            expected = h.digest(400) if name.startswith("shake") else h.digest()
            out = c.create_string_buffer(len(expected))
            run(out, len(expected), data, len(data), op)
            assert out.raw == expected, (name, len(data), out.raw.hex(), expected.hex())
    # The application wrapper requires an exact output size. The primitive
    # additionally accepts spare capacity. Protect both sides in either case.
    for op, name in enumerate(names[:6]):
        for length in range(130):
            data = bytes((i * 157 + 177) % 256 for i in range(length))
            expected = hashlib.new(name, data).digest()
            source = c.create_string_buffer(b"?" + data)
            out = c.create_string_buffer(b"!" * (len(expected) + 5), len(expected) + 5)
            run(c.byref(out, 1), len(expected) + extra_capacity, c.byref(source, 1), length, op)
            assert out.raw == b"!" + expected + b"!!!!", (name, length)
    print("SHA-2, SHA-3 and SHAKE passed")


def check_aes(lib):
    # FIPS 197, Appendix C of the original edition.
    run = lib.run_aes
    run.argtypes = [P, P, P, N, I]
    run.restype = I
    plain = bytes.fromhex("00112233445566778899aabbccddeeff")
    out = c.create_string_buffer(16)
    for size, encrypted in ((16, "69c4e0d86a7b0430d8cdb78070b4c55a"),
                            (24, "dda97ca4864cdfe06eaf70a0ec0d7191"),
                            (32, "8ea2b7ca516745bfeafc49904b496089")):
        key = bytes(range(size))
        assert run(out, plain, key, size, 0) and out.raw.hex() == encrypted, out.raw.hex()
        assert run(out, bytes.fromhex(encrypted), key, size, 1) and out.raw == plain
    assert not run(out, plain, bytes(15), 15, 0) and out.raw == plain
    print("AES-128, AES-192 and AES-256 passed")


def check_ed25519(lib):
    # RFC 8032 section 7.1, tests 1, 2, 3, 1024 and SHA(abc).
    run = lib.run_ed
    run.argtypes = [P, P, P, N, I]
    run.restype = I
    for vector in (
        ("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
         "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
         "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
         "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"),
        ("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
         "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
         "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
         "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"),
        ("c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
         "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
         "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
         "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"),
        ("f5e5767cf153319517630f226876b86c8160cc583bc013744c6bf255f5cc0ee5",
         "278117fc144c72340f67d0f2316e8386ceffbf2b2428c9c51fef7c597f1d426e",
         "08b8b2b733424243760fe426a4b54908632110a66c2f6591eabd3345e3e4eb98"
         "fa6e264bf09efe12ee50f8f54e9f77b1e355f6c50544e23fb1433ddf73be84d8"
         "79de7c0046dc4996d9e773f4bc9efe5738829adb26c81b37c93a1b270b20329d"
         "658675fc6ea534e0810a4432826bf58c941efb65d57a338bbd2e26640f89ffbc"
         "1a858efcb8550ee3a5e1998bd177e93a7363c344fe6b199ee5d02e82d522c4fe"
         "ba15452f80288a821a579116ec6dad2b3b310da903401aa62100ab5d1a36553e"
         "06203b33890cc9b832f79ef80560ccb9a39ce767967ed628c6ad573cb116dbef"
         "efd75499da96bd68a8a97b928a8bbc103b6621fcde2beca1231d206be6cd9ec7"
         "aff6f6c94fcd7204ed3455c68c83f4a41da4af2b74ef5c53f1d8ac70bdcb7ed1"
         "85ce81bd84359d44254d95629e9855a94a7c1958d1f8ada5d0532ed8a5aa3fb2"
         "d17ba70eb6248e594e1a2297acbbb39d502f1a8c6eb6f1ce22b3de1a1f40cc24"
         "554119a831a9aad6079cad88425de6bde1a9187ebb6092cf67bf2b13fd65f270"
         "88d78b7e883c8759d2c4f5c65adb7553878ad575f9fad878e80a0c9ba63bcbcc"
         "2732e69485bbc9c90bfbd62481d9089beccf80cfe2df16a2cf65bd92dd597b07"
         "07e0917af48bbb75fed413d238f5555a7a569d80c3414a8d0859dc65a46128ba"
         "b27af87a71314f318c782b23ebfe808b82b0ce26401d2e22f04d83d1255dc51a"
         "ddd3b75a2b1ae0784504df543af8969be3ea7082ff7fc9888c144da2af58429e"
         "c96031dbcad3dad9af0dcbaaaf268cb8fcffead94f3c7ca495e056a9b47acdb7"
         "51fb73e666c6c655ade8297297d07ad1ba5e43f1bca32301651339e22904cc8c"
         "42f58c30c04aafdb038dda0847dd988dcda6f3bfd15c4b4c4525004aa06eeff8"
         "ca61783aacec57fb3d1f92b0fe2fd1a85f6724517b65e614ad6808d6f6ee34df"
         "f7310fdc82aebfd904b01e1dc54b2927094b2db68d6f903b68401adebf5a7e08"
         "d78ff4ef5d63653a65040cf9bfd4aca7984a74d37145986780fc0b16ac451649"
         "de6188a7dbdf191f64b5fc5e2ab47b57f7f7276cd419c17a3ca8e1b939ae49e4"
         "88acba6b965610b5480109c8b17b80e1b7b750dfc7598d5d5011fd2dcc5600a3"
         "2ef5b52a1ecc820e308aa342721aac0943bf6686b64b2579376504ccc493d97e"
         "6aed3fb0f9cd71a43dd497f01f17c0e2cb3797aa2a2f256656168e6c496afc5f"
         "b93246f6b1116398a346f1a641f3b041e989f7914f90cc2c7fff357876e506b5"
         "0d334ba77c225bc307ba537152f3f1610e4eafe595f6d9d90d11faa933a15ef1"
         "369546868a7f3a45a96768d40fd9d03412c091c6315cf4fde7cb68606937380d"
         "b2eaaa707b4c4185c32eddcdd306705e4dc1ffc872eeee475a64dfac86aba41c"
         "0618983f8741c5ef68d3a101e8a3b8cac60c905c15fc910840b94c00a0b9d0",
         "0aab4c900501b3e24d7cdf4663326a3a87df5e4843b2cbdb67cbf6e460fec350"
         "aa5371b1508f9f4528ecea23c436d94b5e8fcd4f681e30a6ac00a9704a188a03"),
        ("833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42",
         "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
         "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
         "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b589"
         "09351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704"),
    ):
        seed, public, msg, signature = map(bytes.fromhex, vector)
        pk = c.create_string_buffer(32)
        sig = c.create_string_buffer(64)
        assert run(pk, seed, msg, len(msg), 0) and pk.raw == public, pk.raw.hex()
        assert run(sig, seed, msg, len(msg), 1) and sig.raw == signature, sig.raw.hex()
        assert run(sig, public, msg, len(msg), 2)
        assert not run(sig, public, msg + b"x", len(msg) + 1, 2)
        assert not run(sig, bytes([1]) + bytes(31), msg, len(msg), 2)
        order = 2**252 + 27742317777372353535851937790883648493
        assert not run(signature[:32] + order.to_bytes(32, "little"), public, msg, len(msg), 2)
    print("Ed25519 passed")


# NIST ACVP-Server gen-val/json-files/ML-KEM-{keyGen,encapDecap}-FIPS203
# internalProjection.json, first AFT case per parameter set. Store SHA-256
# digests of long outputs and extract the matching ek from the supplied dk.
KEM_SIZES = {"ML-KEM-512": (800, 1632, 768), "ML-KEM-768": (1184, 2400, 1088),
             "ML-KEM-1024": (1568, 3168, 1568)}


def kem_function(lib):
    run = lib.run_kem
    run.argtypes = [P, N, P, N, P, N, P, N, I]
    run.restype = I
    return run


def check_mlkem(lib):
    run = kem_function(lib)
    for case in json.loads((HERE / "mlkem.json").read_text()):
        name = case["parameterSet"]
        ne, nd, nc = KEM_SIZES[name]
        ek = c.create_string_buffer(ne)
        dk = c.create_string_buffer(nd)
        ct = c.create_string_buffer(nc)
        secret = c.create_string_buffer(32)
        seed = bytes.fromhex(case["seed"])
        coins = bytes.fromhex(case["m"])
        assert not run(ek, ne, dk, nd, seed, 63, None, 0, 0)
        assert run(ek, ne, dk, nd, seed, 64, None, 0, 0)
        assert hashlib.sha256(ek.raw).hexdigest() == case["ek_sha256"], (name, "ek")
        assert hashlib.sha256(dk.raw).hexdigest() == case["dk_sha256"], (name, "dk")

        key = bytes.fromhex(case["encapsulation_dk"])
        public = key[ne - 32:-64]
        assert not run(ct, nc, secret, 32, b"\xff\xff" + public[2:], ne, coins, 32, 1)
        assert run(ct, nc, secret, 32, public, ne, coins, 32, 1)
        assert secret.raw == bytes.fromhex(case["k"]), (name, "secret")
        assert hashlib.sha256(ct.raw).hexdigest() == case["c_sha256"], (name, "ct")
        recovered = c.create_string_buffer(32)
        assert run(recovered, 32, None, 0, key, nd, ct, nc, 2)
        assert recovered.raw == secret.raw, (name, "decapsulation")
        assert not run(recovered, 32, None, 0, key, nd, ct, nc - 1, 2)
        bad_key = key[:-64] + bytes([key[-64] ^ 1]) + key[-63:]
        assert not run(recovered, 32, None, 0, bad_key, nd, ct, nc, 2)
        bad_ct = bytes([ct.raw[0] ^ 1]) + ct.raw[1:]
        assert run(recovered, 32, None, 0, key, nd, bad_ct, nc, 2)
        assert recovered.raw == hashlib.shake_256(key[-32:] + bad_ct).digest(32), name
    print("ML-KEM-512, ML-KEM-768 and ML-KEM-1024 passed")


def build_library(compiler, sources, obj):
    dylib = sys.platform == "darwin"
    lib = obj.with_suffix(".dylib" if dylib else ".so")
    subprocess.run([*compiler, "-c", *sources, "-o", obj], check=True)
    subprocess.run(["cc", "-dynamiclib" if dylib else "-shared", obj, "-o", lib], check=True)
    return c.CDLL(str(lib))


def run_checks(modules):
    if not __debug__:
        raise SystemExit("Run Python with assertions enabled")
    if len(sys.argv) < 2:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba [compiler flags]")
    with tempfile.TemporaryDirectory() as tmp:
        for names, check in modules:
            if isinstance(names, str):
                names = (names,)
            sources = [HERE / (name + ".jvav") for name in names]
            obj = Path(tmp) / ("_".join(names) + ".o")
            check(build_library(sys.argv[1:], sources, obj))


if __name__ == "__main__":
    run_checks((("sha", check_hashes), ("aes", check_aes),
                ("ed25519", check_ed25519), ("mlkem", check_mlkem)))
