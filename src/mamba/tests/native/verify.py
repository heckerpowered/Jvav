"""Run with an LLVM-enabled Mamba and a host C linker on macOS or Linux."""

from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent


def verify(compiler, directory, flags):
    def source(name, text):
        path = directory / (name + ".jvav")
        path.write_text(text + "\n", encoding="utf-8")
        return path

    def emit(files, *mode, locale="en", output="case.o"):
        path = directory / output
        subprocess.run([compiler, "--locale", locale, *flags, *mode, *files, "-o", path], check=True)
        return path

    def run(files, status=0, error="", output="", locale="en"):
        obj = emit(files, "-c", locale=locale)
        exe = directory / "program"
        libraries = ["-ldl"] if sys.platform == "linux" else []
        subprocess.run(["cc", obj, *libraries, "-o", exe], check=True)
        result = subprocess.run([exe], capture_output=True, text=True, encoding="utf-8")
        assert result.returncode == status, (files, result)
        assert result.stderr == error, (files, result)
        assert re.fullmatch(output, result.stdout), (files, result)

    # Each target must see exactly one page provider, including when a
    # desktop-only import precedes the shared imports.
    conditional = source("conditional", """#if target.desktop
import std.network
#endif
import std.memory.pages
#if target.desktop != (target.linux || target.darwin || target.windows)
#error "wrong desktop selection"
#endif
#if target.mobile != (target.android || target.ios) || target.hosted != (target.mobile || target.desktop)
#error "wrong mobile or hosted selection"
#endif
#if target.desktop
fun inspect(adapter: network_interface) {}
#endif
fun page_size(): usize = page_bytes
""")
    for target in ("aarch64_darwin", "x86_64_linux", "x86_64_windows", "aarch64_ios", "x86_64_android", "aarch64_freestanding", "x86_64_uefi"):
        subprocess.run([compiler, "--locale", "en", "--target", target, conditional], check=True)
    print("Conditional standard library providers passed")

    # The packaged AArch64 selector exhausted the compiler stack on this carry chain.
    wide = HERE / "wide_integers.jvav"
    if platform.machine().lower() not in ("arm64", "aarch64"):
        emit([wide], "-c", "--target", "aarch64_linux")
    run([wide, source("wide_main", "fun main(): int = check_wide_integers()")])
    if "-O2" in flags or "-O3" in flags:
        ir = emit([wide], "--emit-llvm", output="wide.ll").read_text()
        products = [("wide_times_word", 320), ("word_times_wide", 320), ("low_square", 1024), ("full_square", 1024)]
        if platform.machine().lower() in ("arm64", "aarch64"):
            products.extend([("low_multiply_add", 1024), ("full_multiply_add", 1088)])
        for name, width in products:
            body = ir.split("@" + name + "(", 1)[1].split("\n}", 1)[0]
            assert not re.search(rf"\bmul (?:\w+ )*i{width}\b", body), body
            assert re.search(r"\bmul (?:\w+ )*i128\b", body), body
        if platform.machine().lower() in ("arm64", "aarch64"):
            body = ir.split("@add_rows(", 1)[1].split("\n}", 1)[0]
            assert not re.search(r"\badd (?:\w+ )*i2048\b", body), body
            assert re.search(r"\badd i832\b", body), body
            body = ir.split("@add_aligned(", 1)[1].split("\n}", 1)[0]
            assert re.search(r"\badd i1024\b", body), body
            run([source("full_products", """
fun product(x: ubitint(3072), y: ubitint(3072), z: ubitint(6144)): ubitint(6144) = (x as ubitint(6144)) * (y as ubitint(6144)) + z
fun square(x: ubitint(3072)): ubitint(6144) = (x as ubitint(6144)) * (x as ubitint(6144))
fun main(): int {
    val ones = -(1 as ubitint(3072))
    val one = 1 as ubitint(6144)
    if (square(ones) != one - (one << 3073)) return 1
    if (product(ones, ones - 1, (3 * one << 3072) - 2) != 0) return 2
    return 0
}
""")])
    print("Wide integer call, carry and wraparound passed")

    squares = HERE / "square_runs.jvav"
    run([squares, source("square_main", "fun main(): int = check_square_runs()")])
    if ("-O2" in flags or "-O3" in flags) and "-g" not in flags:
        ir = emit([squares], "--emit-llvm", output="square_runs.ll").read_text()
        assert re.search(r"call void @square_by_width\.repeat\(.*i32 3\)", ir)
        assert ir.count("switch i64") >= 1 and "check.width" in ir
    print("Repeated wide squares, aliasing and width changes passed")

    selects = HERE / "bit_selects.jvav"
    run([selects, source("select_main", "fun main(): int = check_bit_selects()")])
    if platform.machine().lower() in ("arm64", "aarch64") and ("-O2" in flags or "-O3" in flags) and "-g" not in flags and "--no-simd" not in flags:
        ir = emit([selects], "--emit-llvm", output="bit_selects.ll").read_text()
        body = ir.split("@blend_rows(", 1)[1].split("\n}", 1)[0]
        assert body.count("store <2 x i64>") >= 2, body
    print("Masked word selection and scalar tails passed")

    ordinary = source("plain", "fun main(): int = 7")
    run([ordinary], 7)
    ir = emit([ordinary], "--emit-llvm", output="plain.ll").read_text()
    assert "report_uncaught_exception" not in ir

    # Inspect the frontend's decision before LLVM can simplify the loop.
    if "-O0" in flags:
        counters = """import std.memory
unsafe fun select_one(p: int*, n: usize, mask: usize): int unsafe requires __readable(p, n) {
    val values = span<view int>(p, n)
    var total = 0
    var used: usize = 0
    for (var i: usize = 0; i < n; i += 1) {
        if ((i & mask) == 0) {
            total += values[used]
            used += 1
        }
    }
    return total
}
"""
        for step in (1, 2):
            case = source("step", counters.replace("used += 1", f"used += {step}"))
            ir = emit([case], "--emit-llvm", output="step.ll").read_text()
            body = re.search(r"^define [^\n]*@select_one\(.*?^}", ir, re.M | re.S)
            assert body and ("span.out_of_range" in body[0]) == (step == 2), ir

    # Inspect front-end guarantees before LLVM infers attributes itself.
    if "-O2" in flags and "-g" not in flags:
        wrappers = source("allocations", """
import std.memory.resource
import std.memory.allocator
fun acquire(n: usize): int* = allocator<int>().allocate(n)
fun allocate(n: usize, old: int*): int* = old
fun choose(old: int*, grow: bool, n: usize): int* {
    if (!grow) return old
    return acquire(n)
}
fun bytes(tag: int, n: usize): void* {
    unsafe { return heap.allocate(n, 8) }
}
fun optional_bytes(n: usize): void* {
    if (n < 4) return null
    return bytes(1, n)
}
""")
        path = directory / "allocations.ll"
        subprocess.run([compiler, "--emit-llvm", wrappers, "-o", path], check=True)
        ir = path.read_text()
        def signature(name):
            return re.search(r"^define .*@" + name + r"\(.*$", ir, re.M)[0]
        assert "noalias" in signature("acquire")
        assert "returned" in signature("allocate") and "noalias" not in signature("allocate")
        assert "noalias" not in signature("choose") and "returned" not in signature("choose")
        assert "noalias" in signature("bytes")
        group = re.search(r"#(\d+)", signature("bytes"))[1]
        assert re.search(r"^attributes #" + group + r" = .*allocsize\(1\)", ir, re.M)
        assert "#" + group + " " not in signature("optional_bytes")

    # A conditional append may run fewer than n times. Only the proven
    # call may ignore the full-buffer path, even in the same module.
    if "-O2" in flags and "-g" not in flags:
        case = source("field_bounds", """class buffer() {
    var position = 0
    var bound = 0
    var misses = 0
    fun ensure(n: int) {
        if (this.bound < n) this.bound = n
    }
    fun size(): int = this.position
    fun submit() {
        if (this.size() >= this.bound) this.misses += 1
        this.position += 1
    }
}
fun measured(n: int, mask: int): int {
    val b = buffer()
    b.ensure(n)
    for (var i = 0; i < n; i += 1) {
        if ((i & mask) == 0) b.submit()
    }
    return b.misses
}
fun unbounded(n: int): int {
    val b = buffer()
    for (var i = 0; i < n; i += 1) b.submit()
    return b.misses
}
""")
        ir = emit([case], "--emit-llvm", output="field_bounds.ll").read_text()
        for name, zero in (("measured", True), ("unbounded", False)):
            body = re.search(r"^define [^\n]*@" + name + r"\(.*?^}", ir, re.M | re.S)
            assert body and ("ret i32 0" in body[0]) == zero, ir
        assert "jvav.field.guard" not in ir

    def body(ir, name):
        return re.search(r"^define [^\n]*@" + name + r"\(.*?^}", ir, re.M | re.S)[0]

    storage = HERE / "temporary_storage.jvav"
    run([storage])
    if ("-O2" in flags or "-O3" in flags) and "-g" not in flags:
        owner = source("local_owner", """import std.memory
[export] fun local_pair(n: int): int {
    var a = indirect<int>(n)
    val b = a
    *a = 42
    return *a + *b
}
fun main(): int = local_pair(7) - 49
""")
        run([owner])
        # The copy has independent storage. With the native heap both
        # slots are local scalars, including after a direct construction.
        pair = body(emit([owner], "--emit-llvm", output="local_owner.ll").read_text(), "local_pair")
        assert "call " not in pair and "alloca " not in pair, pair

    if "-O2" in flags and "-g" not in flags:
        # Lower callers only after the other file's body is available.
        # The forwarding function has a direct, trivially copied result.
        consumer = source("consume", """import std.concurrency.async
async fun immediate_sum(x: int): awaitable<int> {
    val part = await forward_pair(x)
    return part.x + part.y + await later_value(x)
}
async fun real_pause(x: int): awaitable<int> {
    val part = await forward_pair(x)
    await yield_now()
    return part.x + part.y
}""")
        producer = source("produce", """import std.concurrency.async
struct Part(val x: int, val y: int)
fun forward_pair(x: int): awaitable<Part> = ready_pair(x)
async fun ready_pair(x: int): awaitable<Part> = Part(x, x + 1)
async fun later_value(x: int): awaitable<int> = x + 3""")
        ir = emit([consumer, producer], "--emit-llvm", output="completions.ll").read_text()
        assert body(ir, "immediate_sum") and "immediate_sum.resume" not in ir
        assert "real_pause.resume" in ir and "jvav.pending" not in ir

        # A counter that advances twice per append cannot prove the mask safe.
        for step in (1, 2):
            case = source("slots", storage.read_text().replace("count += 1", f"count += {step}"))
            ir = emit([case], "--emit-llvm", output="slots.ll").read_text()

            assert "!jvav.borrowed_slot" in body(ir, "pick")
            assert ("!jvav.slots_check" in body(ir, "pick")) == (step == 2)
            assert "loop.slots" in body(ir, "repeated")
            assert "loop.slots" not in body(ir, "changing")
            assert "!jvav.borrowed_slot" not in body(ir, "revision")

    selection = (HERE / "selection.jvav").read_text()
    for stride in (5, 6, 257, 255):
        # Even strides can hit the same low-bit residue more than once
        # per period. They must never use the odd-stride capacity formula.
        case = source("selection", selection.replace("pos * 5", f"pos * {stride}"))
        run([case])
        if "-O2" in flags and "-g" not in flags:
            ir = emit([case], "--emit-llvm", output="selection.ll").read_text()
            assert ("selection.stride" in ir) == (stride % 2 == 1)
            assert ("selection.capacity" in ir) == (stride % 2 == 1)
            if stride == 5:
                assert "selection.residues" in ir and "selection.pattern" in ir
                assert "selection.partial" in ir
                assert "@llvm.umin.i32" in body(ir, "fresh") or ".mapped" in body(ir, "fresh")
                assert ".mapped" not in body(ir, "many") and "@llvm.umin.i32" not in body(ir, "many")

    # Reversing the reads and their weights keeps the positional checksum.
    # An optimizer that substitutes the reader's induction variable for
    # the requested rank will get a different result.
    reverse = selection.replace("result[j as usize].value * (j + 1)", "result[(count - 1 - j) as usize].value * (count - j)")
    run([source("reverse_selection", reverse)])

    reader = (HERE / "selection_reader.jvav").read_text()
    for nonlinear in (False, True):
        text = reader
        if nonlinear:
            text = text.replace("j * factor", "j * j").replace("j * (factor - 2)", "j * (j - 2)")
        case = source("selection_reader", text)
        run([case])
        if "-O2" in flags and "-g" not in flags:
            ir = emit([case], "--emit-llvm", output="reader.ll").read_text()
            assert ("selection.composed" in ir) == (not nonlinear)

    shared_storage = HERE / "shared_storage.jvav"
    run([shared_storage])
    if "-O3" in flags and "-g" not in flags:
        # Before LLVM inlining, distinguish side counts, padded inline storage
        # and a finalizer whose callback must still run on the last release.
        layout = directory / "shared_layout.ll"
        subprocess.run([compiler, "--emit-llvm", shared_storage, "-o", layout], check=True)
        ir = layout.read_text()
        for args in ((24, 2, 1, 8), (40, 2, 8, 8), (48, 0, 40, 8)):
            signature = ", ".join(f"i64 {x}" for x in (*args, args[1], 0))
            assert f"call ptr @std.detail.native.new_pooled_class({signature})" in ir, args
        optimized = emit([shared_storage], "--emit-llvm", output="shared_optimized.ll").read_text()
        replacement = re.search(r"^define [^\n]*@replace\(.*?^}", optimized, re.M | re.S)
        assert replacement and "store ptr %item" in replacement[0] and "retain_overflow" not in replacement[0]
        # A fresh side count can start with the first additional owner.
        duplicate = re.search(r"^define [^\n]*@duplicate\(.*?^}", optimized, re.M | re.S)
        assert duplicate and "store i8 1," in duplicate[0]
        custom = source("custom_storage", """
import std.memory.resource
class leaf(val n: int)
class pair(val a: leaf, val b: leaf)
fun check(): int {
    val a = pair(leaf(1), leaf(2))
    val first = a.a
    unsafe {
        if (__addressof(a) == __addressof(first)) return 1
        if (remaining() != 3) return 2
    }
    return a.a.n + a.b.n - 3
}
fun main(): int {
    val r = check()
    if (r != 0) return r
    return remaining()
}""")
        run([custom, HERE.parent / "crypto" / "cryptography_heap.jvav"])
    print("Shared class identity, replacement, counter overflow and cleanup passed")

    workers = HERE / "shared_workers.jvav"
    deferred = HERE / "deferred_slots.jvav"
    merge = HERE / "owner_merge.jvav"
    transition = HERE / "ownership_transition.jvav"
    run([transition])
    shared_transition = source("shared_transition", "import std.concurrency.shared\n" + transition.read_text())
    run([shared_transition])
    placement = HERE / "shared_placement.jvav"
    batch = HERE / "closed_batch.jvav"
    joined = HERE / "joined_sequence.jvav"
    for threaded in (workers, HERE / "shared_callback.jvav", placement, batch, joined, deferred, merge):
        obj = emit([threaded], "-c", output="workers.o")
        exe = directory / "workers"
        subprocess.run(["cc", obj, HERE / "shared_workers.c", "-pthread", "-o", exe], check=True)
        subprocess.run([exe], timeout=30, check=True)
    if "-O3" in flags and "-g" not in flags:
        # Inspect ownership effects before LLVM expands the runtime calls.
        path = directory / "placement.ll"
        subprocess.run([compiler, "--emit-llvm", placement, "-o", path], check=True)
        ir = path.read_text()
        # Two classes with identical storage have distinct access patterns.
        # A projection through a custom row varies by lane. A broadcast does not.
        assert "@std.detail.native.new_placed_class(" in body(ir, re.escape('"neighbors$$constructor"'))
        assert "@std.detail.native.new_pooled_class(" in body(ir, re.escape('"broadcast$$constructor"'))
        assert "@std.detail.native.new_placed_class(" in body(ir, re.escape('"element$$constructor"'))
        serial = source("placement_serial", placement.read_text().replace("unsafe launch(worker)", "worker(0)"))
        subprocess.run([compiler, "--emit-llvm", serial, "-o", path], check=True)
        assert "@std.detail.native.new_pooled_class(" in body(path.read_text(), re.escape('"neighbors$$constructor"'))
        path = directory / "closed.ll"
        subprocess.run([compiler, "--emit-llvm", batch, "-o", path], check=True)
        ir = path.read_text()
        for name in ("rotate", "reuse", "observe"):
            code = body(ir, name)
            assert "class.batch = alloca" in code and "class.index = load i8" in code, name
            assert "@std.detail.native.retain(" not in code and "@std.detail.native.release(" not in code
        early = body(ir, "early")
        assert early.count("@std.detail.native.new_unique_class(") == 1
        assert "class.index = load i16" in early
        assert early.count("@std.detail.native.delete_unique_class(") == early.count("ret i32") == 2
        assert "class.batch" not in body(ir, "escape") and "@fresh(" in body(ir, "escape")
        path = directory / "joined.ll"
        subprocess.run([compiler, "--emit-llvm", joined, "-o", path], check=True)
        ir = path.read_text()
        for name in ("together", "sequential"):
            code = body(ir, name)
            assert "class.sequence = alloca" in code and "sequence.drain:" in code, name
            assert "@std.detail.native.delete_unique_class(" in code
            assert re.search(r"@class\.sequence\.append[^ (]*\(ptr [^,]+, i64 %n\)", code), name
        assert re.search(r"@class\.sequence\.append[^ (]*\(ptr [^,]+, i64 1\)", body(ir, "filtered"))
        assert body(ir, "together").count("@reader.joined") == 2
        assert "@reader," in body(ir, "unchecked")
        reader = body(ir, re.escape("reader.joined"))
        assert "@std.detail.native.retain(" not in reader and "@scan(" not in reader
        assert "@scan(" in body(ir, "reader")
        for name in ("unchecked", "published", "after_read", "escaped", "retained"):
            assert "class.sequence" not in body(ir, name), name
        path = directory / "deferred.ll"
        subprocess.run([compiler, "--emit-llvm", deferred, "-o", path], check=True)
        ir = path.read_text()
        assert "!jvav.contained_borrow" in body(ir, "private_row")
        assert ".exchange" in body(ir, "private_row")
        for name in ("overwrite", "conditional", "changing", "readback", "unknown"):
            assert "!jvav.deferred_settlement" in body(ir, name), name
        for name in ("observable", "immediate", "finalizable", "invalidate"):
            assert "!jvav.deferred_settlement" not in body(ir, name), name
            assert ".exchange" not in body(ir, name), name
        subprocess.run([compiler, "--emit-llvm", merge, "-o", path], check=True)
        ir = path.read_text()
        assert re.search(r"@std\.detail\.native\.settle_slots\(.*i\d+ 16\)", body(ir, "compact"))
        assert "@std.detail.native.settle_owners" in body(ir, "wrapped")
        for name in ("large", "scatter"):
            assert "@std.detail.native.settle_indexed" in body(ir, name), name
        assert "call void @std.detail.native.merge_owners" in ir
        for case in (transition, shared_transition):
            subprocess.run([compiler, "--emit-llvm", case, "-o", path], check=True)
            ir = path.read_text()
            assert "@std.detail.native.settle_indexed" in body(ir, "rotate")
            assert ("@std.detail.native.merge_owners" in ir) == (case == shared_transition)
    if "-O3" in flags:
        for threaded in (workers, HERE / "shared_callback.jvav"):
            worker_ir = emit([threaded], "--emit-llvm", output="workers.ll").read_text()
            for word in ("i8", "i32"):
                assert re.search(r"cmpxchg ptr [^,]+, " + word + r" .*acq_rel acquire", worker_ir)
            assert "pool_locks" in worker_ir and "heap_lock" in worker_ir
        explicit = source("shared_import", "import std.concurrency.shared\n" + shared_storage.read_text())
        explicit_ir = emit([explicit], "--emit-llvm", output="explicit.ll").read_text()
        for word in ("i8", "i32"):
            assert re.search(r"cmpxchg ptr [^,]+, " + word + r" .*acq_rel acquire", explicit_ir)
        serial_ir = emit([shared_storage], "--emit-llvm", output="serial.ll").read_text()
        # The linear allocator's idle page slots synchronize independently.
        # They must neither satisfy the shared test nor mask a class counter.
        assert "pool_locks" not in serial_ir and "heap_lock" not in serial_ir
        for line in serial_ir.splitlines():
            if "cmpxchg" in line:
                assert "@.global.idle_blocks" in line and "release monotonic" in line, line
    print("Concurrent class storage, saturation, sparse and parallel publication passed")

    # A caller can use a local slot across a factory, handle alias and view
    # without changing the last-release semantics of the destructor.
    local = source("local_class", """var total = 0
class Box(val n: int = 40) {
    var extra = 0
    init { extra = n + 1 }
    ~Box() { total += extra }
}
fun read(value: view Box): int = value.n
fun make(): Box = Box(n: 40)
fun main(): int {
    {
        val a = make()
        val b = a
        if (read(a) != 40 || b.extra != 41) return 1
        total = 1
    }
    return total
}""")
    hierarchy = source("local_hierarchy", """class Base(val n: int) {
    virtual fun read(): int = n
}
class Child(n: int) : Base(n) {
    override fun read(): int = n + 1
}
class Leaf(n: int) : Child(n) {
    override fun read(): int = n + 2
}
fun read(value: Base): int = value.read()
fun main(): int = read(Leaf(40))""")
    for example in (local, hierarchy):
        run([example], 42)
        path = example.with_suffix(".ll")
        subprocess.run([compiler, "--emit-llvm", "-O2", example, "-o", path], check=True)
        main = re.search(r"^define [^\n]*@main\(.*?^}", path.read_text(), re.M | re.S)
        assert main and "ret i32 42" in main[0] and " call " not in main[0], main[0] if main else path.read_text()
    print("Local class lifetime and dispatch through a known concrete type passed")

    # Include a real main with implicit return 0, multiple try expressions and buffered output.
    crypto = HERE / "crypto_main.jvav"
    digits = 2 * (28 + len("你好，Jvav".encode()))
    for files in ([crypto], [crypto, wide]):
        run(files, output=rf"Encrypted packet: [a-f0-9]{{{digits}}}\n")

    # The OS supplies the source parameters and receives the original return value.
    success = source("success", """enum app_error { invalid }
fun main(argc: int, argv: view char8**): int {
    if (argc != 1 || argv == null) throw app_error.invalid
    return argc + 22
}""")
    run([success], 23)

    # The standard library sees identical arguments in an object linked by the
    # system linker and a direct executable with Jvav's own startup code.
    argv_source = HERE / "arguments.jvav"
    linked = directory / "args-linked"
    obj = emit([argv_source], "-c")
    subprocess.run(["cc", obj, "-o", linked], check=True)
    direct = emit([argv_source], output="args-direct")
    for program in (linked, direct):
        for args, code in [([], 0), (["你好", "", "two words", "-v"], 0), ([b"\xff"], 5), (["ok", "", b"\xe2\x82"], 5)]:
            result = subprocess.run([program, *args], capture_output=True)
            assert result.returncode == code, (program, args, result)

    throwing_args = source("throwing_args", '''import std.system.command_line
fun main(): int {
    val args = try arguments()
    return args.size() as int
}''')
    program = emit([throwing_args], output="throwing-args")
    assert subprocess.run([program, "first", "second"]).returncode == 2
    assert subprocess.run([program, *["item"] * 65]).returncode == 65
    print("Native process arguments, empty values, UTF-8 and throwing main passed")

    native_env = source("environment_bytes", """import std.system
fun main(): int {
    try {
        val value = environment.get("JVAV_ARGUMENT_TEST_VALUE") ?: return 1
        if (value != "猫😺") return 2
        return 0
    } catch (environment_error.invalid_encoding) { return 3 }
}""")
    program = emit([native_env], output="environment-bytes")
    for raw, code in [("猫😺".encode(), 0), (b"prefix\x80", 3), (b"\xe0\x80\x80", 3)]:
        result = subprocess.run([program], env={b"JVAV_ARGUMENT_TEST_VALUE": raw}, capture_output=True)
        assert result.returncode == code, (raw, result)
    print("Native environment decoding and invalid UTF-8 reporting passed")

    # Only the OS entry receives the wrapper. Calls from Jvav still propagate to their caller.
    recursive = source("recursive", """enum app_error { stopped }
var nested = false
fun main(): int {
    if (nested) throw app_error.stopped
    nested = true
    try { return main() }
    catch (app_error.stopped) { return 7 }
}""")
    run([recursive], 7)

    caller = source("caller", "fun main(): int = try other()")
    other = source("other", """enum other_failure { code }
fun other(): int { throw other_failure.code }""")
    run([caller, other], 1, "uncaught exception 'other_failure.code'\n")

    void_main = source("void_main", """enum app_error { abort }
fun main() { throw app_error.abort }""")
    run([void_main], 1, "未捕获的异常 'app_error.abort'\n", locale="zh-CN")

    dynamic = source("dynamic", """extern "C" dynamic import "jvav_entry_missing_for_regression.so!unavailable"
fun unavailable(): int
fun main(): int = unavailable()""")
    run([dynamic], 1, "uncaught exception 'dynamic_import_error'\n")

    # A pending print without a newline must be flushed on the exceptional exit too.
    flush = source("flush", """import std.io
import std.cryptography
fun main(): int {
    if (!print("before")) return 4
    val data = try secret_bytes.from_hex("0z")
    if (!println(data.to_hex())) return 5
}""")
    run([flush], 1, "uncaught exception 'std.cryptography.crypto_error.invalid_hex'\n", "before")

    explicit = source("explicit_noexcept", """enum app_error { failed }
noexcept fun main(): int { throw app_error.failed }""")
    result = subprocess.run([compiler, "--locale", "en", explicit], capture_output=True, text=True)
    assert result.returncode == 1 and "noexcept" in result.stderr, result
    print("Native entry, status, cleanup and exception diagnostics passed")


if __name__ == "__main__":
    if len(sys.argv) < 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba [compiler flags], with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp), sys.argv[2:] or ["-g", "-O0"])
