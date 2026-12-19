"""Exercise each managed instruction table row with a JDK and .NET 8 SDK."""

import argparse
import csv
from pathlib import Path
import re
import subprocess
import tempfile


TABLES = Path(__file__).resolve().parents[3] / "stdlib" / "intrinsic"
PRELUDE = """import std.intrinsic.{target}
var field_value = 1
fun pair(a: int, b: int): int {{ return a + b }}
"""

# A missing metadata model is a diagnostic, never a zero token or a no-op.
UNSUPPORTED = {
    "jvm": {
        "jsr": "jsr(done)", "jsr_w": "jsr_w(done)", "ret": "ret(0)", "ret_w": "ret_w(0)",
        "freturn": "fconst_1(); freturn()", "getfield": "getfield(field_value)", "putfield": "putfield(field_value)",
        "new": "new(string)", "invokevirtual": "invokevirtual(pair)", "invokespecial": "invokespecial(pair)",
        "invokeinterface": "invokeinterface(pair)", "invokedynamic": "invokedynamic(pair)",
    },
    "msil": {
        "callvirt": "callvirt(pair)", "newobj": "newobj(pair)", "ldvirtftn": "ldvirtftn(pair)",
        "ldfld": "ldfld(field_value)", "ldflda": "ldflda(field_value)", "stfld": "stfld(field_value)",
        "arglist": "arglist()", "localloc": "localloc()", "cpblk": "cpblk()", "initblk": "initblk()",
        "endfinally": "endfinally()", "endfilter": "endfilter()", "rethrow": "rethrow()",
        "constrained.": "constrained_(int); callvirt(pair)", "no.": "no_(1); ldfld(field_value)",
    },
}


def identifier(mnemonic):
    return mnemonic.replace(".", "_") + ("_" if mnemonic in ("break", "return", "throw") else "")


def jvm_sample(row):
    name, kind = row["mnemonic"], row["kind"]
    op = identifier(name)
    inputs, outputs = (row[key].split("|")[0] for key in ("pop", "push"))
    constants = {
        "int": "iconst_1()", "long": "lconst_1()", "float": "fconst_1()", "double": "dconst_1()", "ref": 'ldc("ok")',
        "A": "iconst_1()", "B": "iconst_1()", "X": "lconst_1()", "Y": "lconst_1()",
    }
    types = {"int": "int", "long": "int64", "double": "double", "ref": "string"}

    def push(signature):
        return [constants[t] for t in signature.split() if t != "-"]

    def drop(signature):
        return ["pop2()" if t in ("long", "double", "X", "Y") else "pop()" for t in reversed(signature.split()) if t != "-"]

    params = ""
    if name == "arraylength":
        body = ["iconst_1()", "newarray(int)", "arraylength()", "pop()"]
    elif kind == "MONITOR":
        body = ['ldc("lock")', "dup()", "monitorenter()", "monitorexit()"]
    elif kind in ("STACK", "CONVERT", "OPERATOR", "NOP"):
        body = push(inputs) + [f"{op}()"] + drop(outputs)
    elif kind == "CONSTANT":
        operand = "" if row["operands"] == "-" else "42"
        body = [f"{op}({operand})"] + drop(outputs)
    elif kind in ("LOAD", "STORE", "INCREMENT"):
        value = outputs if kind == "LOAD" else inputs if kind == "STORE" else "int"
        index = int(name[-1]) if name[-1].isdigit() else 0
        operand = "" if row["operands"] == "-" else "0, 1" if kind == "INCREMENT" else "0"
        body = []
        if value != "float":
            params = ", ".join([f"v{i}: int" for i in range(index)] + ["n: " + types[value]])
        elif kind == "LOAD":
            body = ["fconst_1()", f"fstore({index})"]
        if kind == "STORE":
            body += push(value)
        body.append(f"{op}({operand})")
        if kind == "LOAD":
            body += drop(value)
    elif kind in ("ARRAY_LOAD", "ARRAY_STORE"):
        element = {"i": "int", "l": "int64", "f": "6", "d": "double", "a": "string", "b": "int8", "c": "uint16", "s": "int16"}[name[0]]
        body = ["iconst_1()", "anewarray(string)" if element == "string" else f"newarray({element})", "iconst_0()"]
        if kind == "ARRAY_STORE":
            body += push(inputs.split()[-1])
        body += [f"{op}()"] + drop(outputs)
    elif kind == "BRANCH":
        body = push(inputs) + [f"{op}(done)", "label(done)"]
    elif kind in ("TABLE_SWITCH", "LOOKUP_SWITCH"):
        body = [f"iconst_1(); {op}(done, 0, done); label(done)"]
    elif kind == "RETURN":
        result = ": " + types[inputs] if inputs != "-" else ""
        return params, result, push(inputs) + [f"{op}()"]
    elif name == "athrow":
        return params, "", ["aconst_null()", "athrow()"]
    elif kind == "TYPE_CHECK":
        body = [f'ldc("ok"); {op}(string); pop()']
    else:
        body = [{
            "getstatic": "getstatic(field_value); pop()", "putstatic": "iconst_1(); putstatic(field_value)",
            "invokestatic": "iconst_1(); iconst_2(); invokestatic(pair); pop()",
            "newarray": "iconst_1(); newarray(int); pop()", "anewarray": "iconst_1(); anewarray(string); pop()",
            "multianewarray": "iconst_1(); iconst_1(); multianewarray(int[][], 2); pop()",
            "wide": "iconst_1(); wide(istore, 300)",
        }[name]]
    return params, "", body + ["return_()"]


def memory_sample(name):
    suffix = name.split(".")[-1] if "." in name else "i4"
    element = {
        "i1": "int8", "u1": "uint8", "i2": "int16", "u2": "uint16", "i4": "int", "u4": "uint32", "i8": "int64",
        "r8": "double", "ref": "string", "i": "System.IntPtr", "r4": "System.Single",
    }[suffix]
    body = ["ldc_i4_1()", f"newarr({element})", "ldc_i4_0()"]
    if "ind." in name:
        body.append(f"ldelema({element})")
    if name.startswith("st"):
        body.append({
            "r8": "ldc_r8(1.5)", "i8": "ldc_i8(1)", "ref": 'ldstr("x")',
            "i": "ldc_i4_1(); conv_i()", "r4": "ldc_r4(1.0)",
        }.get(suffix, "ldc_i4_1()"))
    operand = element if "." not in name else ""
    body.append(f"{identifier(name)}({operand})")
    if name.startswith("ld"):
        body.append("pop()")
    return body


def cil_sample(row):
    name, flow = row["mnemonic"], row["flow"]
    op = identifier(name)
    params = ""
    if name.startswith(("ldarg", "starg", "ldloc", "stloc")):
        count = int(name[-1]) + 1 if name[-1].isdigit() else 1
        body = []
        if "arg" in name:
            params = ", ".join(f"v{i}: int" for i in range(count))
        else:
            body = [f"var v{i} = 1" for i in range(count)]
        if name.startswith("st"):
            body.append("ldc_i4_1()")
        operand = "" if row["operands"] == "-" else "0"
        body.append(f"{op}({operand})")
        if name.startswith("ld"):
            body.append("pop()")
    elif name.startswith("ldc.") or name == "ldnull":
        operand = "" if row["operands"] == "-" else "1"
        body = [f"{op}({operand})", "pop()"]
    elif name == "ret":
        return params, "", ["ret()"]
    elif name == "jmp":
        return "x: int, y: int", ": int", ["jmp(pair)"]
    elif name == "tail.":
        return "", ": int", ["ldc_i4_1(); ldc_i4_2(); tail_(); call(pair); ret()"]
    elif name == "throw":
        return "", "", ["ldnull(); throw_()"]
    elif name == "switch":
        body = ["ldc_i4_0(); switch(done); label(done)"]
    elif flow in ("Branch", "Cond_Branch"):
        count = 0 if flow == "Branch" else 1 if name.startswith(("brfalse", "brtrue")) else 2
        body = ["ldc_i4_1()"] * count + [f"{op}(done)", "label(done)"]
    elif name.startswith(("ldind.", "stind.", "ldelem", "stelem")):
        body = memory_sample(name)
    elif name in ("neg", "not") or name.startswith("conv."):
        body = ["ldc_i4_1()", f"{op}()", "pop()"]
    elif name.split(".")[0] in ("add", "sub", "mul", "div", "rem", "and", "or", "xor", "shl", "shr", "ceq", "cgt", "clt"):
        body = ["ldc_i4_1()", "ldc_i4_1()", f"{op}()", "pop()"]
    elif name in ("ldobj", "stobj", "cpobj", "initobj", "volatile.", "unaligned.", "mkrefany", "refanyval", "refanytype"):
        params = "n: int"
        body = ["ldarga(0)", {
            "stobj": "ldc_i4_1(); stobj(int)", "cpobj": "ldarga(0); cpobj(int)", "ldobj": "ldobj(int); pop()",
            "initobj": "initobj(int)", "unaligned.": "unaligned_(1); ldind_i4(); pop()", "volatile.": "volatile_(); ldind_i4(); pop()",
            "mkrefany": "mkrefany(int); pop()", "refanyval": "mkrefany(int); refanyval(int); pop()",
            "refanytype": "mkrefany(int); refanytype(); pop()",
        }[name]]
    else:
        body = [{
            "nop": "nop()", "break": "break_()", "dup": "ldc_i4_1(); dup(); pop(); pop()", "pop": "ldc_i4_1(); pop()",
            "call": "ldc_i4_1(); ldc_i4_2(); call(pair); pop()", "ldftn": "ldftn(pair); pop()",
            "calli": "ldc_i4_1(); ldc_i4_2(); ldftn(pair); calli(pair); pop()", "ckfinite": "ldc_r8(1.0); ckfinite(); pop()",
            "box": "ldc_i4_1(); box(int); pop()", "unbox": "ldc_i4_1(); box(int); unbox(int); pop()",
            "unbox.any": "ldc_i4_1(); box(int); unbox_any(int); pop()", "ldstr": 'ldstr("ok"); pop()',
            "castclass": 'ldstr("ok"); castclass(string); pop()', "isinst": 'ldstr("ok"); isinst(string); pop()',
            "ldsfld": "ldsfld(field_value); pop()", "ldsflda": "ldsflda(field_value); pop()", "stsfld": "ldc_i4_1(); stsfld(field_value)",
            "newarr": "ldc_i4_1(); newarr(int); pop()", "ldlen": "ldc_i4_1(); newarr(int); ldlen(); pop()",
            "ldtoken": "ldtoken(int); pop()", "sizeof": "sizeof(int); pop()",
            "readonly.": "ldc_i4_1(); newarr(int); ldc_i4_0(); readonly_(); ldelema(int); ldind_i4(); pop()",
        }[name]]
    return params, "", body + ["ret()"]


JAVA_PROBE = """
class Probe {
    public static void main(String[] args) throws Exception {
        for (var method : Class.forName("Coverage").getDeclaredMethods()) {
            if (!method.getName().startsWith("sample_")) continue;
            var types = method.getParameterTypes();
            Object[] values = new Object[types.length];
            for (int i = 0; i < types.length; ++i) {
                if (types[i] == int.class) values[i] = 1;
                if (types[i] == long.class) values[i] = 1L;
                if (types[i] == double.class) values[i] = 1.0;
                if (types[i] == String.class) values[i] = "ok";
            }
            boolean raises = method.getName().equals("sample_athrow");
            try {
                method.invoke(null, values);
                if (raises) throw new AssertionError("athrow returned");
            } catch (java.lang.reflect.InvocationTargetException e) {
                if (!raises || !(e.getCause() instanceof NullPointerException)) throw e;
            }
            System.out.println(method.getName());
        }
    }
}
"""

CIL_PROBE = """
using System;
using System.IO;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.CompilerServices;
using System.Linq;
using System.Collections.Generic;

var type = Assembly.LoadFile(Path.GetFullPath("Coverage.dll")).GetType("Coverage");
var names = typeof(OpCodes).GetFields(BindingFlags.Public | BindingFlags.Static)
                           .Select(f => (OpCode)f.GetValue(null)).ToDictionary(op => op.Value);
foreach (var method in type.GetMethods(BindingFlags.Public | BindingFlags.Static | BindingFlags.DeclaredOnly)) {
    if (!method.Name.StartsWith("sample_")) continue;
    RuntimeHelpers.PrepareMethod(method.MethodHandle);
    var bytes = method.GetMethodBody().GetILAsByteArray();
    var operations = new List<string>();
    for (int i = 0; i < bytes.Length;) {
        int code = bytes[i++];
        if (code == 0xfe) code = code * 256 + bytes[i++];
        var op = names[unchecked((short)code)];
        operations.Add(op.Name);
        i += op.OperandType switch {
            OperandType.InlineNone => 0,
            OperandType.ShortInlineI or OperandType.ShortInlineBrTarget or OperandType.ShortInlineVar => 1,
            OperandType.InlineVar => 2,
            OperandType.InlineI8 or OperandType.InlineR => 8,
            OperandType.InlineSwitch => 4 + 4 * BitConverter.ToInt32(bytes, i),
            _ => 4
        };
    }
    // Never trigger a debugger during the test.
    if (!operations.Contains("break")) {
        var argsForCall = method.GetParameters()
            .Select(p => p.ParameterType == typeof(string) ? "ok" : Activator.CreateInstance(p.ParameterType)).ToArray();
        bool raises = operations.Contains("throw");
        try {
            method.Invoke(null, argsForCall);
            if (raises) throw new Exception("throw returned");
        } catch (TargetInvocationException e) when (raises && e.InnerException is NullReferenceException) {}
    }
    Console.WriteLine(method.Name + " " + String.Join(" ", operations));
}
"""


def verify(directory, compiler, target):
    def run(*command):
        return subprocess.check_output(command, cwd=directory, text=True, timeout=90)

    def emit(lines):
        source = directory / "Coverage.jvav"
        source.write_text(PRELUDE.format(target=target) + "\n".join(lines) + "\n")
        run(compiler, "--locale", "en", "--emit-" + target, source)

    with (TABLES / target / "instructions.tsv").open(encoding="utf-8", newline="") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    unsupported = UNSUPPORTED[target]
    samples = {}
    expected = {}
    for row in rows:
        name = row["mnemonic"]
        if name in unsupported:
            continue
        args, result, statements = (jvm_sample if target == "jvm" else cil_sample)(row)
        method = "sample_" + identifier(name)
        samples[method] = f"fun {method}({args}){result} {{ " + "; ".join(statements) + " }"
        expected[method] = "istore_w" if name == "wide" else name
    assert len(samples) + len(unsupported) == len(rows)

    if target == "jvm":
        (directory / "Probe.java").write_text(JAVA_PROBE)
        run("javac", "Probe.java")
        # Keep the pool small enough to demand a genuine one-byte ldc index.
        methods = list(samples)
        for start in range(0, len(methods), 48):
            batch = methods[start:start + 48]
            emit([samples[method] for method in batch])
            invoked = run("java", "-Xverify:all", "Probe").splitlines()
            assert set(invoked) == set(batch)
            listing = run("javap", "-c", "Coverage.class")
            for section in listing.split("\n\n"):
                match = re.search(r"\b(sample_\w+)\(", section)
                if match and match[1] in batch:
                    ops = re.findall(r"^\s*\d+: (\w+)", section, re.MULTILINE)
                    mnemonic = expected.pop(match[1])
                    assert mnemonic in ops, (match[1], ops)
    else:
        emit(samples.values())
        (directory / "Probe.csproj").write_text('<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType><TargetFramework>net8.0</TargetFramework></PropertyGroup></Project>')
        (directory / "NuGet.Config").write_text("<configuration><packageSources><clear /></packageSources></configuration>")
        (directory / "Program.cs").write_text(CIL_PROBE)
        listing = run("dotnet", "run", "--project", "Probe.csproj", "-p:UseSharedCompilation=false")
        for line in listing.splitlines():
            if line.startswith("sample_"):
                method, *ops = line.split()
                mnemonic = expected.pop(method)
                assert mnemonic in ops, (method, ops)
    assert not expected, expected

    for name, operation in unsupported.items():
        source = directory / "Rejected.jvav"
        finish = "return_()" if target == "jvm" else "ret()"
        source.write_text(PRELUDE.format(target=target) + f"fun bad(n: int) {{ {operation}; label(done); {finish} }}\n")
        result = subprocess.run([compiler, "--locale", "en", "--emit-" + target, source], cwd=directory, capture_output=True, text=True, timeout=10)
        assert result.returncode == 1 and f"cannot emit instruction '{name}'" in result.stderr, (name, result)
    print(f"{target} verified {len(samples)}/{len(rows)} table entries and {len(unsupported)} rejection diagnostics")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--target", choices=("jvm", "msil"))
    options = parser.parse_args()
    for target in [options.target] if options.target else ["jvm", "msil"]:
        with tempfile.TemporaryDirectory() as directory:
            verify(Path(directory), options.compiler.resolve(), target)
