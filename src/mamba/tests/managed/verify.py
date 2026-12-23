"""Run with Python 3, a built Mamba CLI, a JDK and the .NET 8 SDK."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
DECIMAL = HERE.parents[2] / "stdlib" / "text" / "decimal.jvav"


def boundary_cases():
    # Exercise wide local slots, branches over 32 KiB and both UTF encodings.
    variables = "".join(f"var v{i} = a + {i}\n" for i in range(275))
    increments = "a += 1\n" * 2500
    return (
        "fun wide(a: int): int {\n" + variables + "return v274\n}\n"
        "fun far(a: int): int { var a = a\nif a > 0 {\n" + increments + "}\nreturn a }\n"
        'fun chars(): string { return "Hello\0世界𐐀" }\n'
    )


def verify(directory, compiler, ilverify, references):
    def run(*args):
        subprocess.run(args, cwd=directory, check=True)

    # The front end rejects an unchecked read before either VM can execute it.
    unchecked = directory / "Unchecked.jvav"
    unchecked.write_text("fun read(index: int): int { return { 1, 2 }[index] }")
    for option in ("--emit-jvm", "--emit-msil"):
        result = subprocess.run([compiler, "--locale", "en", option, unchecked], cwd=directory, capture_output=True, text=True, timeout=10)
        assert result.returncode == 1 and "cannot prove that the index" in result.stderr, result

    for name in ("Check.java", "Program.cs", "Check.csproj"):
        shutil.copy(HERE / name, directory)
    (directory / "NuGet.Config").write_text("<configuration><packageSources><clear /></packageSources></configuration>")
    (directory / "Boundary.jvav").write_bytes(boundary_cases().encode())
    sources = [HERE / "Calc.jvav", HERE / "Extra.jvav", HERE / "Closures.jvav", DECIMAL, "Boundary.jvav"]
    run(compiler, "--emit-jvm", *sources)
    run("javac", "-encoding", "UTF-8", "Check.java")
    run("java", "-Xverify:all", "Check")

    run(compiler, "--emit-msil", *sources)
    if ilverify:
        run(ilverify, "--sanity-checks", "--statistics", "-r", str(references / "*.dll"), "Calc.dll")
    run("dotnet", "run", "--project", "Check.csproj", "-p:UseSharedCompilation=false")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--ilverify", type=Path, help="Path to the optional ILVerify executable")
    parser.add_argument("--references", type=Path, help="Microsoft.NETCore.App runtime directory for ILVerify")
    args = parser.parse_args()
    if bool(args.ilverify) != bool(args.references):
        parser.error("--ilverify and --references must be provided together")
    with tempfile.TemporaryDirectory() as directory:
        verify(Path(directory), args.compiler.resolve(), args.ilverify and args.ilverify.resolve(), args.references and args.references.resolve())
