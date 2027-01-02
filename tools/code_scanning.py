"""Collect Mamba SARIF or extract the same compilations into a CodeQL database."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def compilations(work):
    # Keep each project's imports, definitions and entry point separate.
    # Compiler fixtures outside these source trees include intentional errors.
    for pattern in ("src/*/build.jvav", "src/mamba-jvav/tests/build.jvav",
                    "test/*/build.jvav", "packages/*/build.jvav", "examples/*/build.jvav"):
        for script in sorted(Path(".").glob(pattern)):
            root = script.parent
            project = ["--project", str(root)]
            if root == Path("examples/mini-os"):
                for target in ("x86_64_uefi", "aarch64_uefi"):
                    yield [*project, "--target", target]
            elif root == Path("examples/virtualization-driver"):
                for product in ("vm_roundtrip", "vm_loader"):
                    yield [*project, "--product", product, "--target", "x86_64_windows"]
            elif root == Path("examples/vulkan-info"):
                # The example imports the in-tree package. Mamba expects a
                # resolved dependency plan with absolute package roots.
                plan = work / "vulkan.json"
                package = {"name": "vulkan", "root": str(Path("packages/vulkan").resolve()), "dependencies": []}
                plan.write_text(json.dumps({"version": 1, "packages": [package]}), encoding="utf-8")
                yield [*project, "--dependency-plan", str(plan)]
            else:
                yield project

    for source in sorted(Path("examples/devices").glob("*.jvav")):
        yield [str(source)]
    # Jvavify copies each adapter independently into translated projects.
    for adapter in sorted(Path("tools/jvavify").glob("*.jvav")):
        yield [str(adapter)]


def source_errors(compiler, arguments, output):
    # Exit 1 alone can also indicate an input or extractor failure.
    check = subprocess.run([compiler, "--locale", "en", "--sarif", "-o", output, *arguments])
    if check.returncode != 1 or not output.is_file():
        return False
    run, = json.loads(output.read_text(encoding="utf-8"))["runs"]
    return any(item["level"] == "error" for item in run["results"])


def extract_codeql(compiler, work):
    # CodeQL supplies the TRAP and source archive directories to this process.
    # Separate invocations keep each product's symbol identities local to its TRAP.
    extracted = 0
    rejected = []
    for index, arguments in enumerate(compilations(work)):
        name = " ".join(arguments)
        print(f"::group::Extract {name}", flush=True)
        try:
            process = subprocess.run([compiler, "--locale", "en", "--emit-codeql", *arguments])
            if process.returncode == 1 and source_errors(compiler, arguments, work / f"{index}.sarif"):
                rejected.append(name)
                continue
            process.check_returncode()
            extracted += 1
        finally:
            print("::endgroup::", flush=True)
    for name in rejected:
        print(f"::warning::No CodeQL facts for {name} due to source errors. See Mamba diagnostics.")
    if not extracted:
        raise SystemExit("No Jvav compilations could be extracted")
    print(f"CodeQL extracted {extracted} compilations, {len(rejected)} rejected by Mamba")


def scan(compiler, work):
    rules = {}
    results = {}
    failed = []
    report = None
    for index, arguments in enumerate(compilations(work)):
        name = " ".join(arguments)
        print(f"::group::Mamba {name}", flush=True)
        output = work / f"{index}.sarif"
        process = subprocess.run([compiler, "--locale", "en", "--sarif", "-o", output, *arguments])
        print("::endgroup::", flush=True)

        # Mamba returns 1 for source errors and still publishes their SARIF.
        # A crash or missing report must not close alerts for an unscanned project.
        if process.returncode not in (0, 1) or not output.is_file():
            failed.append(f"{name} (exit {process.returncode})")
            continue

        data = json.loads(output.read_text(encoding="utf-8"))
        run, = data["runs"]
        if process.returncode and not any(item["level"] == "error" for item in run["results"]):
            failed.append(name)
            continue
        if report is None:
            report = data
        for rule in run["tool"]["driver"]["rules"]:
            rules[rule["id"]] = rule
        for item in run["results"]:
            # Embedded modules use compiler-relative paths. Resolve both
            # primary and related locations against the checked-out sources.
            for location in item["locations"] + item.get("relatedLocations", []):
                artifact = location["physicalLocation"]["artifactLocation"]
                if artifact["uri"].startswith("stdlib/"):
                    artifact["uri"] = "src/" + artifact["uri"]
            # Shared library diagnostics can appear in several compilations.
            results[json.dumps(item, sort_keys=True)] = item

    if failed:
        raise SystemExit("Incomplete Mamba analysis for " + ", ".join(failed))
    if report is None:
        raise SystemExit("No Jvav compilation inputs found")
    run, = report["runs"]
    run["tool"]["driver"]["rules"] = list(rules.values())
    run["results"] = list(results.values())
    print(f"Collected {len(results)} distinct Mamba diagnostics")
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("output", type=Path, nargs="?", help="Combined Mamba SARIF output")
    mode.add_argument("--emit-codeql", action="store_true", help="Run inside codeql database create")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        if args.emit_codeql:
            extract_codeql(args.compiler, Path(directory))
        else:
            report = scan(args.compiler, Path(directory))
            args.output.write_text(json.dumps(report), encoding="utf-8")
