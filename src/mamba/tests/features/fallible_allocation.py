"""Fallible typed allocation, pointer proofs and provider compatibility."""

from pathlib import Path


def verify(run, reject):
    use = """
import std.memory.allocator
fun acquire(n: usize): int* = allocator<int>().try_allocate(n)
fun main(): int {
    val pool = allocator<int>()
    val p = acquire(4)
    if (p == null) return 1
    p[3] = 42
    val result = p[3]
    pool.deallocate(p, 4)
    return result - 42
}
"""
    run(use)
    run(use.replace("acquire(4)", "pool.try_allocate(4)"))
    reject(use.replace("if (p == null) return 1", ""), "within bounds")
    reject(use.replace("if (p == null) return 1", "if (p != null) return 1"), "null pointer")
    reject(use.replace("p[3] = 42", ""), "initialized on every path")
    reject(use.replace("p[3]", "p[4]"), "outside the accessible range")
    reject(use.replace("pool.deallocate(p, 4)", "pool.deallocate(p, 5)"), "matches the original allocation")
    reject(use.replace("return result - 42", "return p[3]"), "already been released")
    reject(use.replace("fun acquire", "noalloc fun acquire"), "cannot prove noalloc")
    reject("""
import std.memory.allocator
fun unchecked() {
    val pool = allocator<int>()
    val p = pool.try_allocate(1)
    pool.deallocate(p, 1)
}
""", "owns the allocation")

    run("""
import std.memory.allocator
alignas(64) struct wide { var x: int64 }
fun main(): int {
    val pool = allocator<int>()
    if (!noexcept(pool.try_allocate(1))) return 1
    if (pool.try_allocate(0) != null) return 2
    if (pool.try_allocate(usize.max_value / sizeof(int) + 1) != null) return 3
    val bytes = allocator<byte>()
    if (bytes.try_allocate(usize.max_value) != null) return 4
    if (bytes.try_allocate(usize.max_value - 16) != null) return 5
    val aligned = allocator<wide>()
    val p = aligned.try_allocate(400)
    if (p == null) return 6
    unsafe { if (p as uintptr % 64 != 0) return 7 }
    aligned.deallocate(p, 400)
    val q = pool.allocate(1)
    q[0] = 1
    pool.deallocate(q, 1)
    return 0
}
""")

    memory = Path(__file__).resolve().parents[3] / "stdlib/memory"
    arena = (memory / "pages_provider.jvav").read_text().removeprefix("#if target.freestanding || target.wasm\n").removesuffix("#endif\n")
    run([arena + "\nfun arena_size(): usize = occupied.length * page_bytes\n", """
import std.memory.allocator
import std.memory.pages
fun main(): int {
    val pool = allocator<byte>()
    val size = arena_size() - 128
    val p = pool.try_allocate(size)
    if (p == null) return 1
    p[0] = 33
    if (pool.try_allocate(1) != null || pool.try_allocate(8192) != null) return 2
    if (p[0] != 33) return 3
    pool.deallocate(p, size)
    val q = pool.try_allocate(1)
    if (q == null) return 4
    pool.deallocate(q, 1)
    val r = pool.try_allocate(size)
    if (r == null) return 5
    pool.deallocate(r, size)
    return 0
}
"""])
    disabled = (memory / "pages_disabled.jvav.in").read_text().removeprefix("#if target.freestanding || target.wasm\n").removesuffix("#endif\n")
    unavailable = """
import std.memory.allocator
fun main(): int {
    val pool = allocator<int>()
    if (pool.try_allocate(1) != null || pool.try_allocate(4096) != null) return 1
    return 0
}
"""
    run([disabled, unavailable])
    run([disabled.split("unsafe noexcept fun try_map_pages")[0], unavailable])
    legacy = """
namespace std.memory.resource
import std.runtime
struct heap {
    static unsafe noexcept fun allocate(bytes: usize, alignment: usize): void* { fastfail() }
    static unsafe noexcept fun deallocate(address: void*, bytes: usize, alignment: usize) { fastfail() }
}
"""
    run([legacy, unavailable])
    run([legacy + """
var attempts = 0
fun attempt_count(): int = attempts
unsafe noexcept fun try_allocate_bytes(bytes: usize, alignment: usize): void* {
    attempts += 1
    return null
}
""", unavailable.replace("import std.memory.allocator", "import std.memory.allocator\nimport std.memory.resource").replace("return 0", "return attempt_count() - 2")])
