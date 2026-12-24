"""Compile kernel interrupt entries with LLVM and inspect their relocations and returns."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


X86 = """import std.system.x86_64.interrupt

var storage: idt_storage = idt_storage()
[export] var ticks: uint64 = 0

private noalloc noexcept fun tick(frame: interrupt_frame*) { ticks += 1 }
private noalloc noexcept fun fault(frame: interrupt_frame*, error: uint64) {
    unsafe {
        ticks = error
        frame.rip += 2
    }
}

[export] fun setup() {
    val idt = interrupt_table(&storage)
    unsafe idt.install(32, tick)
    unsafe idt.install(14, fault)
    unsafe idt.install(33) { frame -> ticks += 2; return }
    unsafe idt.load()
}
"""

ARM = """import std.system.aarch64.interrupt

[export] var ticks: uint64 = 0

private noalloc noexcept fun trap(frame: interrupt_frame*) {
    unsafe { ticks = frame.esr }
}
private noalloc noexcept fun irq(frame: interrupt_frame*) { ticks += 1 }

[export] fun setup() {
    unsafe install_vectors(trap, irq, irq, trap)
}
"""


def verify(compiler, root):
    def compile_source(arch, source, level="-O2", error=None):
        path = root / "handlers.jvav"
        path.write_text(source)
        obj = root / "handlers.o"
        args = [compiler, "--target", arch + "_freestanding", "--locale", "en", "--no-simd", "--no-red-zone", level, "-c", path, "-o", obj]
        result = subprocess.run(args, text=True, capture_output=True)
        if error is not None:
            assert result.returncode > 0 and error in result.stderr, result
            return
        assert result.returncode == 0, result.stderr
        undefined = subprocess.check_output(["llvm-nm", "-u", obj], text=True)
        assert not undefined.strip(), undefined
        return subprocess.check_output(["llvm-objdump", "-dr", "--no-show-raw-insn", obj], text=True)

    for level in ("-O0", "-O2"):
        x86 = compile_source("x86_64", X86, level)
        assert x86.count("iretq") == 3 and "lidt" in x86, x86
        assert not re.search(r"callq?\s+\*", x86), x86
        arm = compile_source("aarch64", ARM, level)
        assert "eret" in arm and "VBAR_EL1" in arm.upper() and "blr\t" not in arm, arm
        entry = re.search(r"^([0-9a-f]+) <std\.system\.aarch64\.interrupt\.vectors\$.*?>:", arm, re.M)
        assert entry and int(entry[1], 16) % 2048 == 0, arm
        body = arm[entry.end():].split("eret", 1)[0]
        slots = [int(addr, 16) for addr in re.findall(r"^\s*([0-9a-f]+):\s+sub\s+sp, sp,", body, re.M)]
        assert slots == [int(entry[1], 16) + 128 * i for i in range(16)], slots
        assert len(re.findall(r"\bbl\s", body)) == 4, body

    exported = X86.replace("private noalloc noexcept fun tick", "[export] noalloc noexcept fun rax").replace("32, tick", "32, rax")
    assert not re.search(r"callq?\s+\*", compile_source("x86_64", exported))
    compile_source("x86_64", X86.replace("32, tick", "14, tick"), error="pushes an error code")
    compile_source("x86_64", X86.replace("14, fault", "32, fault"), error="does not push an error code")
    compile_source("x86_64", X86.replace("install(32, tick)", "install_gate(32, tick, 8, 8)"), error="IST index")
    compile_source("x86_64", X86.replace("fun setup()", "fun setup(n: uint64)").replace("ticks += 2", "ticks += n"), error="compile time")
    compile_source("x86_64", X86.replace("fun setup()", "fun setup(cb: interrupt_handler)").replace("32, tick", "32, cb"), error="compile time")
    tick = "private noalloc noexcept fun tick(frame: interrupt_frame*) { ticks += 1 }"
    throwing = "enum Fail { stop }\nprivate fun tick(frame: interrupt_frame*) { throw Fail.stop }"
    allocating = "private noexcept fun tick(frame: interrupt_frame*) { val p = allocator<int>().allocate(1); unsafe allocator<int>().deallocate(p, 1) }"
    compile_source("x86_64", X86.replace(tick, throwing), error="exception can escape")
    compile_source("x86_64", "import std.memory.allocator\n" + X86.replace(tick, allocating), error="cannot prove noalloc")
    compile_source("x86_64", X86.replace("unsafe idt.load()", "unsafe __entry_address(tick(null))"), error="naked")
    native = "import std.intrinsic.x86_64\nunsafe naked fun broken() { %s; ret() }\n"
    compile_source("x86_64", native % "code_align(3)", error="power of two")
    compile_source("x86_64", native % "call(symbol_of(missing))", error="compile-time function parameter")


if __name__ == "__main__":
    if len(sys.argv) != 2 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp))
