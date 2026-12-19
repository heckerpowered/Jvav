"""Compare native record access with a C caller, cross-target IR, and the Jvav machine backend."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


INTRINSIC = Path(__file__).resolve().parents[3] / "stdlib" / "intrinsic"
SOURCE = """\
pack(1) struct message {
    var tag: uint8
    var count: uint32
    var item: pair
    var items: pair[2]
    var words: uint16[3]
    var value: alias
}

struct pair {
    var code: uint8
    var index: uint32
}

union alias {
    var whole: uint64
    var parts: uint32[2]
    var record: pair
}

alignas(16) struct aligned {
    var tag: uint8
    var code: uint32
}

pack(2) struct container {
    var small: uint8
    var child: pair
    var word: uint32
}

fun message_size(): usize { return sizeof(message) }
fun message_alignment(): usize { return alignof(message) }
fun item_offset(): usize { return offsetof(message, item.index) }
fun items_offset(): usize { return offsetof(message, items) }
fun value_offset(): usize { return offsetof(message, value) }
fun alias_offset(): usize { return offsetof(alias, parts) }
fun aligned_size(): usize { return sizeof(aligned) }
fun aligned_alignment(): usize { return alignof(aligned) }
fun container_size(): usize { return sizeof(container) }
fun container_alignment(): usize { return alignof(container) }
fun container_offset(): usize { return offsetof(container, child.index) }
fun array_stride(): usize { return sizeof(aligned[3]) }
fun indexed(p: message*): uint32 {
    unsafe {
        p.count = 17
        p.item.index = 23
        p.items[1].index = 41
        p.words[2] = 71
        p.value.whole = 0
        p.value.parts[0] = 97
        return p.item.index + p.items[1].index + p.count + p.value.record.index
    }
}
fun load(p: message*): uint64 {
    unsafe { return p.value.whole }
}
fun next(p: container*): uint32 {
    unsafe { return p.child.index }
}

struct sequence {
    var tag: uint8
    var elements: aligned[2]
}
fun element_next(p: sequence*): uint32 {
    unsafe { return p.elements[1].code }
}
fun sequence_size(): usize { return sizeof(sequence) }
fun sequence_alignment(): usize { return alignof(sequence) }
fun sequence_offset(): usize { return offsetof(sequence, elements) }
fun make(v: uint32): uint32 {
    var entry = aligned(1, v)
    val part = container(2, pair(1, entry.code), 3)
    return part.child.index
}
fun method(): uint32 { return container(2, pair(3, 42), 5).child.index }

fun literal(v: uint32): uint32 {
    val entry = sequence(1, { aligned(2, v), aligned(3, 42) })
    return entry.elements[0].code + entry.elements[1].code
}
fun copy_value(dst: alias*, src: alias*) { unsafe { *dst = *src } }
fun volatile_word(p: volatile message*): uint32 {
    unsafe {
        p.items[0].index = 27
        return p.items[0].index
    }
}

struct cell<T> { var value: T }
struct node { var next: node* var user: cell<uint16> }
pack(2) struct capped { var flag: uint8 var inner: aligned }
alignas(16) pack(1) struct combined { var flag: uint8 var amount: uint32 }

fun node_size(): usize { return sizeof(node) }
fun capped_offset(): usize { return offsetof(capped, inner.code) }
fun combined_size(): usize { return sizeof(combined) }
fun combined_offset(): usize { return offsetof(combined, amount) }

union two_views { var low: uint8 var entire: uint32 }
fun snapshot(p: two_views*): uint8 {
    unsafe {
        var local = *p
        return local.low
    }
}
fun address_local(): uint32 {
    unsafe {
        var local = aligned(2, 4)
        val p = &local
        return p.code
    }
}
"""

CALLER = """\
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct pair {
    uint8_t code;
    uint32_t index;
};
union alias {
    uint64_t whole;
    uint32_t parts[2];
    struct pair record;
};
#pragma pack(push,1)
struct message {
    uint8_t tag;
    uint32_t count;
    struct pair item;
    struct pair items[2];
    uint16_t words[3];
    union alias value;
};
#pragma pack(pop)
struct __attribute__((aligned(16))) aligned {
    uint8_t tag;
    uint32_t code;
};
#pragma pack(push,2)
struct container {
    uint8_t small;
    struct pair child;
    uint32_t word;
};
#pragma pack(pop)
struct sequence {
    uint8_t tag;
    struct aligned elements[2];
};
extern size_t message_size(void), message_alignment(void), item_offset(void), items_offset(void), value_offset(void), alias_offset(void);
extern size_t aligned_size(void), aligned_alignment(void), container_size(void), container_alignment(void), container_offset(void), array_stride(void);
extern size_t sequence_size(void), sequence_alignment(void), sequence_offset(void);
extern uint32_t indexed(struct message *), next(struct container *), element_next(struct sequence *), make(uint32_t), method(void);
extern uint32_t literal(uint32_t), volatile_word(volatile struct message *);
extern void copy_value(union alias *, union alias *);
extern uint64_t load(struct message *);
int main(void) {
    assert(message_size() == sizeof(struct message));
    assert(message_alignment() == _Alignof(struct message));
    assert(item_offset() == offsetof(struct message, item.index));
    assert(items_offset() == offsetof(struct message, items));
    assert(value_offset() == offsetof(struct message, value));
    assert(alias_offset() == offsetof(union alias, parts));
    assert(aligned_size() == sizeof(struct aligned));
    assert(aligned_alignment() == _Alignof(struct aligned));
    assert(container_size() == sizeof(struct container));
    assert(container_alignment() == _Alignof(struct container));
    assert(container_offset() == offsetof(struct container, child.index));
    assert(array_stride() == sizeof(struct aligned[3]));
    assert(sequence_size() == sizeof(struct sequence));
    assert(sequence_alignment() == _Alignof(struct sequence));
    assert(sequence_offset() == offsetof(struct sequence, elements));
    struct message messages[2];
    memset(messages, 0xab, sizeof(messages));
    assert(indexed(&messages[1]) == 81);
    assert(messages[1].tag == 0xab && messages[1].count == 17 && messages[1].item.index == 23);
    assert(messages[1].items[1].index == 41 && messages[1].words[2] == 71);
    assert(messages[1].items[0].index == 0xabababab);
    assert(messages[1].value.whole == 97 && load(&messages[1]) == 97);
    struct container c = { .child.index = 314159 };
    assert(next(&c) == 314159);
    struct sequence seq = { .elements[1].code = 738 };
    assert(element_next(&seq) == 738);
    assert(make(8) == 8 && method() == 42);
    assert(literal(6) == 48);
    assert(volatile_word(&messages[1]) == 27);
    union alias backup = {0};
    copy_value(&backup, &messages[1].value);
    assert(backup.whole == 97);
    return 0;
}
"""


def compile_source(source, output, *flags, reason=None):
    if reason:
        output.write_bytes(b"previous")
    result = subprocess.run([compiler, "--locale", "en", *flags, source, "-o", output], capture_output=True, text=True, timeout=30)
    if reason:
        assert result.returncode == 1 and reason in result.stderr, result
        assert output.read_bytes() == b"previous"
    else:
        assert result.returncode == 0 and output.stat().st_size > 0, result


def check_layout(source, directory):
    # The pack cap applies even to a nested type with an explicit alignment.
    expected = {
        "message_size": 43, "message_alignment": 1, "item_offset": 9, "items_offset": 13,
        "value_offset": 35, "alias_offset": 0, "aligned_size": 16, "aligned_alignment": 16,
        "container_size": 14, "container_alignment": 2, "container_offset": 6, "array_stride": 48,
        "sequence_size": 48, "sequence_alignment": 16, "sequence_offset": 16, "node_size": 16,
        "capped_offset": 6, "combined_size": 16, "combined_offset": 1,
    }
    for target in ("x86_64_windows", "aarch64_windows", "x86_64_linux", "aarch64_linux"):
        ir = directory / (target + ".ll")
        compile_source(source, directory / (target + ".o"), "-c", "--target", target)
        compile_source(source, ir, "--emit-llvm", "--target", target)
        text = ir.read_text()
        for name, value in expected.items():
            body = text.split("@" + name + "()", 1)[1].split("}", 1)[0]
            assert f"ret i64 {value}\n" in body, (target, name, body)
        for access in ("store", "load"):
            assert re.search(access + r" volatile i32[ ,][^\n]*align 1\b", text), (target, access)
        assert re.search(r"alloca .*, align 16\b", text), target


def check_c(source, directory):
    cc = shutil.which("cc") or shutil.which("clang")
    if not cc:
        print("Skipped C caller (no C compiler)")
        return
    obj = directory / "host.o"
    caller = directory / "caller.c"
    program = directory / "host.exe"
    caller.write_text(CALLER)
    compile_source(source, obj, "-c")
    subprocess.run([cc, "-std=c11", "-O2", caller, obj, "-o", program], check=True, timeout=30)
    subprocess.run([program], check=True, timeout=10)


def check_diagnostics(directory):
    sources = [
        ("struct link { var next: link }", "recursive field"),
        ("struct a { var b: b[2] }\nunion b { var a: a }", "recursive field"),
        ("struct ring<T> { var next: ring<T>[2] }\nfun f(): usize { return sizeof(ring<uint8>) }", "supported layout"),
        ("alignas(3) struct x { var a: uint32 }", "power of two"),
        ("alignas(4) struct x { var a: uint64 }", "weakens"),
        ("pack(3) struct x { var a: uint64 }", "pack requires"),
        ("pack(1) pack(2) struct x { var a: uint64 }", "pack requires"),
        ("struct x { var a: uint8[0] }", "fixed layout"),
        ("struct box { var a: uint32[2] }\nfun f(): uint32* { var b = box({1, 2}); return &b.a[1] }", "outlive"),
        ("struct root { var body: box<root> }\nstruct box<T> { var value: T }", "recursive field"),
        ("union x { val a: uint32 }", "requires var fields"),
        ("union x { var a: uint32 }\nfun f(p: x*): uint32 { return p.a }", "unsafe context"),
        ("union x { var a: uint32 }\nfun f(): x { return x(1) }", "field-wise constructor"),
        ("struct x { var a: uint32 }\nfun f(): usize { return offsetof(x, b) }", "no member 'b'"),
        ("struct x { var a: x* }\nfun f(): usize { return offsetof(x, a.a) }", "in offsetof"),
    ]
    source = directory / "invalid.jvav"
    for program, reason in sources:
        source.write_text(program + "\n")
        compile_source(source, directory / "invalid.o", "-c", reason=reason)


def check_machine(source, directory):
    support = [INTRINSIC / "architecture.jvav", *sorted((INTRINSIC / "aarch64").glob("*.jvav"))]
    for entry, reason in (("indexed", None), ("snapshot", "independent scalar fields"), ("address_local", "stack slots")):
        flags = ["--emit-machine-object", "aarch64_windows", "--entry", entry]
        compile_source(source, directory / "machine.obj", *flags, *support, reason=reason)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
parser.add_argument("--machine-only", action="store_true")
options = parser.parse_args()
compiler = options.compiler.resolve()
with tempfile.TemporaryDirectory() as temporary_directory:
    root = Path(temporary_directory)
    fixture = root / "layout.jvav"
    fixture.write_text(SOURCE)
    check_machine(fixture, root)
    if not options.machine_only:
        check_layout(fixture, root)
        check_c(fixture, root)
        check_diagnostics(root)
