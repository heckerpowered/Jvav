"""Offline system-store tests. Only objects with fake providers are executed."""

import ctypes
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
FIXTURES = HERE / "system_store"
STORE = HERE.parents[2] / "stdlib" / "cryptography" / "system_store"
IDENTIFIER = "org.jvav.system_store.v1." + hashlib.sha256("org.example\0Key-🌏".encode()).hexdigest()
PROVIDERS = {
    "apple": ("desktop", "keychain"),
    "windows": ("desktop", "windows"),
    "linux": ("desktop", "linux"),
    "android": ("android", "android_jni", "android_keystore"),
}
WINDOWS_MOCKS = """
constexpr val RRF_RT_REG_BINARY: uint32 = 8
extern "C" {
    fun LocalFree(address: void*): void*
    fun RegGetValueW(root: uintptr, path: view char16*, name: view char16*, flags: uint32, kind: uint32*, data: void*, size: uint32*): int
    fun RegSetKeyValueW(root: uintptr, path: view char16*, name: view char16*, kind: uint32, data: view void*, size: uint32): int
    fun RegDeleteKeyValueW(root: uintptr, path: view char16*, name: view char16*): int
}
"""
NATIVE = re.compile(r"\b(?:SecItem\w+|k?CF[A-Z]\w+|kSec\w+|NCrypt\w+|Reg\w+W|LocalFree|g_\w+|secret_(?:service|collection|item|schema|attributes|value)_\w+)\b")


def exercise(provider, namespace):
    code = (FIXTURES / "exercise.jvav").read_text().replace("fixture.system_store", namespace)
    if provider == "android":
        code = re.sub(r"system_store\.(save|load|remove)\(", r"system_store.\1(env, context, ", code)
        return code.replace("run_store_fixture", "Java_StoreFixture_exercise")
    return code.replace("run_store_fixture", "run_store_" + provider)


def mock_source(name, namespace):
    lines = (STORE / (name + ".jvav")).read_text().splitlines()
    assert lines[0].startswith("#if target.") and lines[-1] == "#endif"
    code = "\n".join(lines[1:-1]) + "\n"
    code = code.replace("std.cryptography.system_store", namespace).replace("__store_entry_id", "fixture_entry_id")
    code = re.sub(r'^link ".*"$|^import std\.system\.windows\..*$', "", code, flags=re.M)
    code = re.sub(r'extern "(?:C|system)" import "[^"]+"', 'extern "C"', code)
    if name == "windows":
        code += WINDOWS_MOCKS
    # Prefix every external native symbol, including link-address constants.
    # The fixture neither links nor dynamically resolves an actual store API.
    code = NATIVE.sub(lambda match: "fixture_" + match[0], code)
    if name == "android_keystore":
        for path, stub in (("java/security/KeyStore", "Store"), ("javax/crypto/KeyGenerator", "Generator"),
                           ("javax/crypto/Cipher", "Cipher"), ("android/security/keystore/KeyGenParameterSpec", "Spec"),
                           ("android/content/SharedPreferences", "Preferences")):
            code = code.replace(path, "StoreFixture$" + stub)
        code = code.replace("StoreFixture$Store$LoadStoreParameter", "java/security/KeyStore$LoadStoreParameter")
        # All provider and context types must point at the isolated fixture.
        assert all(path.startswith("StoreFixture$") for path in re.findall(r'get_instance\(c"([^"]+)"', code))
        assert "Landroid/" not in code and 'c"android/' not in code
    assert 'link "' not in code and ' import "' not in code and "std.system." not in code
    return code


def build_mocks(compiler, tmp):
    sources = []
    for provider, modules in PROVIDERS.items():
        namespace = "fixture." + provider
        for name in ("store", *modules, "exercise"):
            path = tmp / (provider + "_" + name + ".jvav")
            path.write_text(exercise(provider, namespace) if name == "exercise" else mock_source(name, namespace))
            sources.append(path)
    obj = tmp / "store.o"
    subprocess.run([*compiler, "-c", *sources, "-o", obj], check=True)
    # An unmocked import must fail before linking or executing the test.
    undefined = subprocess.check_output(["nm", "-u", obj], text=True)
    for line in undefined.splitlines():
        symbol = line.split()[-1].lstrip("_").split("@")[0]
        assert not NATIVE.fullmatch(symbol), symbol
    mac = sys.platform == "darwin"
    out = tmp / ("fixtures.dylib" if mac else "fixtures.so")
    subprocess.run(["cc", "-std=c11", "-dynamiclib" if mac else "-shared", "-fPIC", obj,
                    FIXTURES / "providers.c", "-o", out], check=True)
    return out


def check_desktop(path):
    lib = ctypes.CDLL(str(path))
    lib.fixture_reset.argtypes = [ctypes.c_char_p]
    lib.fixture_reset.restype = None
    lib.fixture_fault.argtypes = [ctypes.c_int]
    lib.fixture_fault.restype = None
    lib.fixture_balanced.restype = ctypes.c_int
    # Operation and exception codes are shared with exercise.jvav. Each
    # provider interprets the middle value as its own injected native fault.
    invalid_inputs, lifecycle, read, write, remove, largest = range(6)
    unavailable, locked, invalid_data, read_failed, write_failed, remove_failed = range(-1, -7, -1)
    common = [(write, 2, write_failed), (remove, 3, remove_failed), (read, 4, invalid_data), (write, 5, unavailable)]
    for name, failures in {
        "apple": [(read, 1, locked)],
        "windows": [(read, 1, read_failed), (read, 6, invalid_data), (write, 7, write_failed), (read, 8, read_failed)],
        "linux": [(read, 1, locked), (read, 6, locked), (write, 6, locked), (read, 7, read_failed),
                  (read, 8, read_failed), (read, 9, invalid_data), (write, 9, invalid_data)],
    }.items():
        run = lib["run_store_" + name]
        run.argtypes = [ctypes.c_void_p] * 3 + [ctypes.c_int]
        run.restype = ctypes.c_int
        lib.fixture_reset(IDENTIFIER.encode())
        for operation, fault, expected in [(invalid_inputs, -1, 0), (lifecycle, 0, 0), *common, *failures,
                                           (read, 0, 0), (largest, 0, 0), (remove, 0, 0)]:
            lib.fixture_fault(fault)
            actual = run(None, None, None, operation)
            assert actual == expected, (name, operation, fault, expected, actual)
            assert lib.fixture_balanced(), (name, operation, fault, "leaked native resources")
        print(name, "mock lifecycle, failures and ownership passed", flush=True)


def check_android(path, tmp):
    home = os.environ.get("JAVA_HOME")
    java = str(Path(home) / "bin" / "java") if home else shutil.which("java")
    javac = str(Path(home) / "bin" / "javac") if home else shutil.which("javac")
    if not (java and javac):
        raise SystemExit("Android JNI fixtures require a JDK (set JAVA_HOME).")
    subprocess.run([javac, "-d", tmp, FIXTURES / "StoreFixture.java"], check=True)
    subprocess.run([java, "-XX:-UsePerfData", "-Xcheck:jni", "-ea", "-cp", tmp,
                    "StoreFixture", str(path), IDENTIFIER], check=True)


def compile_objects(compiler, tmp, sources):
    # No linker, JVM, native store or test executable in a target check.
    for target in ("aarch64_darwin", "x86_64_darwin", "aarch64_ios", "x86_64_windows", "aarch64_windows",
                   "x86_64_linux", "aarch64_linux", "aarch64_android", "x86_64_android"):
        entry = tmp / (target + ".jvav")
        provider = "android" if target.endswith("_android") else "desktop"
        entry.write_text(exercise(provider, "std.cryptography.system_store"))
        subprocess.run([*compiler, "--target", target, "-c", entry, *sources, "-o", entry.with_suffix(".o")], check=True)
        print(target, "object passed", flush=True)


if __name__ == "__main__":
    if len(sys.argv) < 2 or not __debug__:
        raise SystemExit("usage: python3 verify_system_store.py compiler [--cross] [--sources] [compiler flags]")
    args = [arg for arg in sys.argv[1:] if arg not in ("--cross", "--sources")]
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        if "--cross" in sys.argv:
            compile_objects(args, tmp, sorted(STORE.glob("*.jvav")) if "--sources" in sys.argv else [])
        else:
            path = build_mocks(args, tmp)
            check_desktop(path)
            check_android(path, tmp)
