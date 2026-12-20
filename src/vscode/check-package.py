"""Check the actual release archive on the runner that built its native tools."""

import filecmp
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import xml.etree.ElementTree as ET
from zipfile import ZipFile


def check_identity(archive, target, version):
    source = json.loads(Path(__file__).with_name("package.json").read_text(encoding="utf-8"))
    metadata = ET.fromstring(archive.read("extension.vsixmanifest"))
    identity = metadata.find(".//{*}Identity")
    manifest = json.loads(archive.read("extension/package.json"))
    expected = {"Id": source["name"], "Publisher": source["publisher"], "Version": version, "TargetPlatform": target}
    for key, value in expected.items():
        if identity.get(key) != value:
            raise ValueError(f"Expected {key} {value}, got {identity.get(key)}")
    if (manifest["publisher"], manifest["name"], manifest["version"]) != (source["publisher"], source["name"], version):
        raise ValueError("The extension manifest and VSIX identity disagree")
    return f'{manifest["publisher"]}.{manifest["name"]}'


def extract_tool(archive, toolchain, directory, name):
    if sys.platform == "win32":
        name += ".exe"
    entry = archive.getinfo(f"extension/dist/{name}")
    tool = Path(archive.extract(entry, directory))
    if not filecmp.cmp(toolchain / "bin" / name, tool, shallow=False):
        raise ValueError(f"Packaged {name} differs from the release toolchain")
    if sys.platform != "win32":
        # ZipFile.extract does not restore the mode recorded in a VSIX.
        tool.chmod((entry.external_attr >> 16) & 0o777)
    if sys.platform == "darwin":
        libraries = subprocess.check_output(["otool", "-L", tool], text=True).splitlines()[1:]
        for library in libraries:
            if not library.strip().startswith(("/usr/lib/", "/System/Library/")):
                raise ValueError(f"{name} requires a non-system library: {library}")
    return tool


def check_server(server):
    messages = [
        {"method": "initialize", "id": 1, "params": {"capabilities": {}}},
        {"method": "initialized", "params": {}},
        {"method": "shutdown", "id": 2},
        {"method": "exit"},
    ]
    request = bytearray()
    for message in messages:
        body = json.dumps({"jsonrpc": "2.0", **message}).encode()
        request.extend(f"Content-Length: {len(body)}\r\n\r\n".encode())
        request.extend(body)
    result = subprocess.run([server], input=request, stdout=subprocess.PIPE, check=True, timeout=30)
    if b'"capabilities"' not in result.stdout:
        raise ValueError("Packaged language server did not initialize")


def check_package(path, toolchain, target, version):
    with ZipFile(path) as archive, TemporaryDirectory() as directory:
        extension = check_identity(archive, target, version)
        compiler = extract_tool(archive, toolchain, directory, "mamba")
        server = extract_tool(archive, toolchain, directory, "lsp")
        check_server(server)
        source = Path(__file__).resolve().parents[1] / "mamba/tests/machine/hello.jvav"
        output = Path(directory) / "hello.o"
        subprocess.run([compiler, "-g", "-O0", "-c", source, "-o", output], cwd=directory, check=True, timeout=60)
        if not output.stat().st_size:
            raise ValueError("Packaged Mamba produced an empty object file")
        print(f"Verified {extension} {version} for {target}")


if __name__ == "__main__":
    package, toolchain, target, version = sys.argv[1:]
    check_package(Path(package), Path(toolchain), target, version)
