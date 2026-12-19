"""Extract searchable assembly forms from the LLVM 23.1.1 TableGen records."""
import argparse
import csv
import re
import subprocess
from pathlib import Path

OUTPUT = Path(__file__).resolve().parents[2] / "src/stdlib/intrinsic"
SYSTEM_ALIASES = {"AT": "at", "DC": "dc", "IC": "ic", "TLBIEntry": "tlbi", "TLBIPEntry": "tlbip"}
CLASSES = {"AArch64Inst", "X86Inst", "InstAlias", "MnemonicAlias", *SYSTEM_ALIASES}
FIELDS = set("""AsmString OutOperandList InOperandList Uses Defs Constraints Predicates ResultInst
                FromMnemonic ToMnemonic isPseudo isAsmParserOnly isCodeGenOnly Name NeedsReg
                Requires RequiresStr RegUse""".split())
COLUMNS = "mnemonic record kind assembly inputs outputs uses defs constraints predicates alias note".split()
VMX = set("vmcall vmclear vmfunc vmlaunch vmptrld vmptrst vmread vmresume vmwrite vmxoff vmxon invept invvpid".split())
SVM = set("vmrun vmmcall vmload vmsave stgi clgi invlpga".split())


def read_records(lines):
    records = {}
    current = None
    for line in lines:
        if line.startswith("def "):
            current = None
            classes = CLASSES.intersection(line.partition("//")[2].split())
            if classes:
                name = line.split()[1]
                current = records[name] = {"class": classes.pop()}
        elif current is not None and line.startswith("  "):
            field, _, value = line.strip().partition(" = ")
            key = field.split()[-1] if field else ""
            if key in FIELDS:
                current[key] = " ".join(value.removesuffix(";").strip('"').split())
    return records


def mnemonic(assembly, x86):
    # LLVM prints dialect alternatives in braces. Only the mnemonic needs
    # normalization. Preserve the complete operand template, including masks.
    assembly = assembly.replace("${cond}", "cc").replace("$cond", "cond")
    if assembly.startswith("{rep;"):
        return "rep"
    word = assembly.split()[0]
    if not x86:
        return word.lstrip("{").partition("{")[0].lower()
    return re.sub(r"\{([^{}]*)\}", lambda m: m[1].partition("|")[2], word).lower()


def annotation(name, predicates):
    if name in VMX:
        return "Intel VMX. " + {"vmlaunch": "VM entry (launch).", "vmresume": "VM entry (resume)."}.get(name, "Requires VMX support and appropriate execution state.")
    if name in SVM:
        return "AMD SVM. " + ("VM entry. VMCB address in RAX." if name == "vmrun" else "Requires SVM support and appropriate execution state.")
    special = {"hvc": "Hypervisor call. Depends on EL2 and trap configuration.",
               "smc": "Secure monitor call. Depends on exception level and trap configuration.",
               "eret": "Exception return. Privileged execution.",
               "skinit": "AMD SKINIT. Privileged execution."}
    if name in special:
        return special[name]
    features = [value[3:] for value in predicates if value.startswith("Has")]
    return "LLVM features: " + ", ".join(features) if features else "-"


def forms(records, x86):
    for record, data in records.items():
        kind = data["class"]
        alias = data.get("ResultInst", data.get("ToMnemonic", ""))
        target = {}
        if kind == "InstAlias":
            target_name = alias.strip("()").partition(" ")[0]
            target = records.get(target_name, {})
        predicates = []
        for source in (data, target):
            predicates.extend(source.get("Predicates", "[]")[1:-1].split(", "))
        predicates = list(dict.fromkeys(filter(None, predicates)))
        if x86 and {"Not64BitMode", "In32BitMode", "In16BitMode"}.intersection(predicates):
            continue
        if data.get("isPseudo") == "1":
            continue

        assembly = data.get("AsmString", data.get("FromMnemonic", ""))
        if kind in SYSTEM_ALIASES:
            name = SYSTEM_ALIASES[kind]
            register = data.get("RegUse", "register" if data.get("NeedsReg") != "0" else "none")
            assembly = name + " " + data["Name"]
            yield [name, record, "system-alias", assembly, register, "-", "-", "-", "-", data.get("RequiresStr", data.get("Requires", "-")), "sysp" if name == "tlbip" else "sys", "System operation. Access depends on exception level and traps."]
            continue
        if not assembly or assembly.startswith(("#", ".")):
            continue
        name = mnemonic(assembly, x86)
        if not name:
            continue
        if data.get("isAsmParserOnly") == "1":
            kind = "parser"
        elif data.get("isCodeGenOnly") == "1":
            kind = "codegen"
        elif kind.endswith("Inst"):
            kind = "instruction"

        def value(key):
            return data.get(key, target.get(key)) or "-"

        yield [name, record, kind, assembly, value("InOperandList"), value("OutOperandList"),
               value("Uses"), value("Defs"), value("Constraints"), ", ".join(predicates) or "-",
               alias or "-", annotation(name, predicates)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("llvm", type=Path, help="llvm-project/llvm source directory")
    parser.add_argument("--tblgen", default="llvm-tblgen")
    args = parser.parse_args()
    for target, folder in [("AArch64", "aarch64"), ("X86", "x86_64")]:
        directory = args.llvm / "lib/Target" / target
        include = args.llvm / "include"
        if not include.exists():
            include = Path(subprocess.check_output(["llvm-config", "--includedir"], text=True).strip())
        command = [args.tblgen, "-I", include, "-I", directory, directory / (target + ".td"), "--print-records"]
        with subprocess.Popen(command, stdout=subprocess.PIPE, text=True) as process:
            records = read_records(process.stdout)
            if process.wait():
                raise SystemExit(f"TableGen failed for {target}")
        rows = sorted(forms(records, target == "X86"))
        path = OUTPUT / folder / "instructions.tsv"
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("w", encoding="utf-8", newline="") as stream:
            writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
            writer.writerow(COLUMNS)
            writer.writerows(rows)
        print(folder, len(rows), "forms,", len({row[0] for row in rows}), "mnemonics")


if __name__ == "__main__":
    main()
