"""Prove selected functional contracts over the actual optimized integer IR.

Requires a hosted LLVM build and the Z3 command-line tool. This checks
return values, stores to the two swap operands and no-wrap conditions.
Timing, lifetime and cryptographic security are outside these proofs.
"""

from collections import Counter
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def bodies(ir, name):
    header = r'^define [^\n]*?(i\d+|void) @"std\.cryptography\.primitives\.' + re.escape(name)
    for bits, suffix, arguments, body in re.findall(header + r'(\$[^"]*)"\(([^)]*)\)[^\n]*\{\n(.*?)^\}', ir, re.M | re.S):
        # Ignore only the unconditional entry and exit jumps around the body.
        lines = [line.split(";", 1)[0].strip() for line in body.splitlines()]
        lines = [line for line in lines if line]
        if lines[:3] == ["entry:", "br label %block.0", "block.0:"]:
            del lines[:3]
        elif lines[0] == "entry:":
            del lines[:1]
        if lines[-3:] == ["br label %block.1", "block.1:", "ret void"]:
            del lines[-3:-1]
        yield int(bits[1:]) if bits != 'void' else None, suffix, arguments, lines


def prove(label, logic, statements, conclusion):
    query = [f"(set-logic {logic})", "(set-option :timeout 30000)", *statements,
             f"(assert (not {conclusion}))", "(check-sat)"]
    result = subprocess.run(["z3", "-in", "-smt2"], input="\n".join(query), capture_output=True, text=True)
    if result.returncode or result.stdout.strip() != "unsat" or result.stderr:
        raise AssertionError((label, result.returncode, result.stdout, result.stderr))
    print(label, "proved")


def variable(value):
    if not re.fullmatch(r"%[a-zA-Z0-9_]+", value):
        raise ValueError(value)
    return "v_" + value[1:]


def word_operations(bits, names, lines, pointers, stores, label):
    # The swap contract requires two separate objects. Track each location
    # through every load and store, including reads after an earlier write.
    bv = lambda n: f"(_ BitVec {n})"
    statements = ["(declare-const v_condition (_ BitVec 1))"]
    memory = {name: "v_" + name for name in names}
    statements.extend(f"(declare-const {value} {bv(bits)})" for value in memory.values())
    written = Counter()
    for line in lines:
        store = re.fullmatch(rf"store i{bits} (%\w+), ptr %(\w+), align \d+", line)
        if store:
            assert stores and store[2] in memory
            written[store[2]] += 1
            memory[store[2]] = variable(store[1])
            continue
        dst, op = line.split(" = ")
        cast = re.fullmatch(r"(zext|trunc) i(\d+) (%\w+) to i(\d+)", op)
        load = re.fullmatch(rf"load i{bits}, ptr %(\w+), align \d+", op)
        barrier = re.fullmatch(r'call i(\d+) asm sideeffect "", "=r,0"\(i\1 (%\w+)\)', op)
        binary = re.fullmatch(r"(sub|and|xor) (nsw )?i(\d+) (0|%\w+), (%\w+)", op)
        if cast:
            size = int(cast[4])
            change = f"zero_extend {size - int(cast[2])}" if cast[1] == "zext" else f"extract {size - 1} 0"
            expr = f"((_ {change}) {variable(cast[3])})"
        elif load:
            assert pointers and load[1] in memory
            size, expr = bits, memory[load[1]]
        elif barrier:
            # Empty asm, one output tied to the same input register.
            size, expr = int(barrier[1]), variable(barrier[2])
        elif binary:
            size = int(binary[3])
            left = f"(_ bv0 {size})" if binary[4] == "0" else variable(binary[4])
            right = variable(binary[5])
            expr = f"(bv{binary[1]} {left} {right})"
            if binary[2]:
                assert binary[1] == "sub" and binary[4] == "0"
                prove(f"{label} signed negation", "QF_BV", statements, f"(distinct {right} (_ bv{1 << (size - 1)} {size}))")
        else:
            raise ValueError(op)
        statements.append(f"(define-fun {variable(dst)} () {bv(size)} {expr})")
    if stores:
        assert written == Counter(names), written
    return statements, memory


def check_select(ir, all_widths=True):
    widths = Counter()
    for bits, suffix, arguments, lines in bodies(ir, "constant_time_select"):
        widths[bits] += 1
        args = re.fullmatch(rf"i1 (?:zeroext )?%condition, (ptr|i{bits}) (?:zeroext |signext )?%when_true, \1 (?:zeroext |signext )?%when_false", arguments)
        assert args, arguments
        label = f"constant_time_select{suffix} i{bits}"
        statements, _ = word_operations(bits, ("when_true", "when_false"), lines[:-1], args[1] == "ptr", False, label)
        ret = re.fullmatch(rf"ret i{bits} (%\w+)", lines[-1])
        assert ret
        prove(label, "QF_BV", statements, f"(= {variable(ret[1])} (ite (= v_condition #b1) v_when_true v_when_false))")
    if all_widths:
        assert widths == {8: 2, 16: 2, 32: 2, 64: 2}, widths
    else:
        assert widths


def check_select_and_swap(ir):
    check_select(ir)
    widths = Counter()
    for result, suffix, arguments, lines in bodies(ir, "constant_time_swap"):
        assert result is None and lines[-1] == "ret void"
        assert re.fullmatch(r"i1 (?:zeroext )?%condition, ptr %left, ptr %right", arguments), arguments
        sizes = {int(n) for line in lines for n in re.findall(r"(?:load|store) i(\d+)", line)}
        bits, = sizes
        widths[bits] += 1
        label = f"constant_time_swap{suffix} i{bits}"
        statements, memory = word_operations(bits, ("left", "right"), lines[:-1], True, True, label)
        left = f"(= {memory['left']} (ite (= v_condition #b1) v_right v_left))"
        right = f"(= {memory['right']} (ite (= v_condition #b1) v_left v_right))"
        prove(label, "QF_BV", statements, f"(and {left} {right})")
    assert widths == {8: 2, 16: 2, 32: 2, 64: 2}, widths


def signed(term, modulus):
    return f"(ite (< {term} {modulus // 2}) {term} (- {term} {modulus}))"


def check_modulus(ir, name, limit, specification):
    (bits, _, arguments, lines), = bodies(ir, "mlkem." + name)
    assert bits == 32 and arguments == "i32 %value"
    statements = ["(declare-const v_value Int)", f"(assert (and (<= 0 v_value) (< v_value {limit})))"]
    checks = []
    for line in lines[:-1]:
        dest, op = line.split(" = ")
        cast = re.fullmatch(r"(zext|trunc) i(\d+) (%\w+) to i(\d+)", op)
        binary = re.fullmatch(r"(add|sub|shl|lshr|and) ((?:(?:nuw|nsw) )*)i(\d+) ([%\w]+), ([%\w]+)", op)
        if cast:
            width = int(cast[4])
            expr = variable(cast[3])
        elif binary:
            operation, flags, width, a, b = binary.groups()
            width = int(width)
            modulus = 1 << width
            left, right = [x if x.isdigit() else variable(x) for x in (a, b)]
            if operation == "and":
                # Only a full-word mask AND a literal occurs in reduce_q.
                assert not flags and b.isdigit()
                checks.append(f"(or (= {left} 0) (= {left} {modulus - 1}))")
                expr = f"(ite (= {left} 0) 0 {right})"
            else:
                if operation in ("shl", "lshr"):
                    assert b.isdigit() and int(b) < width
                    right = str(1 << int(b))
                symbol = {"shl": "*", "lshr": "div", "add": "+", "sub": "-"}[operation]
                expr = f"({symbol} {left} {right})"
                if "nuw" in flags:
                    checks.append(f"(and (<= 0 {expr}) (< {expr} {modulus}))")
                if "nsw" in flags:
                    s_right = right if operation == "shl" else signed(right, modulus)
                    calc = f"({symbol} {signed(left, modulus)} {s_right})"
                    checks.append(f"(and (<= (- {modulus // 2}) {calc}) (< {calc} {modulus // 2}))")
        else:
            raise ValueError(op)
        statements.append(f"(define-fun {variable(dest)} () Int (mod {expr} {1 << width}))")
    ret = re.fullmatch(r"ret i32 (%\w+)", lines[-1])
    assert ret
    checks.append(f"(= {variable(ret[1])} ({specification} v_value 3329))")
    prove(f"mlkem.{name} for 0 <= x < {limit}", "QF_LIA", statements, "(and " + " ".join(checks) + ")")


def check_mlkem(ir):
    check_modulus(ir, "reduce_once", 2 * 3329, "mod")
    check_modulus(ir, "reduce_q", 1 << 25, "mod")
    check_modulus(ir, "divide_q", 1 << 25, "div")


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) < 2 or not shutil.which("z3"):
        raise SystemExit(f"usage: {sys.argv[0]} COMPILER -O2 with assertions enabled and z3 on PATH")
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "arithmetic.ll"
        for source, check in [("select_widths", check_select_and_swap), ("mlkem", check_mlkem)]:
            subprocess.run([*sys.argv[1:], "--emit-llvm", HERE / (source + ".jvav"), "-o", path], check=True)
            check(path.read_text())
