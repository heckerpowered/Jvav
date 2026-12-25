"""Exercise growable and fixed linear storage, rollback and cleanup."""


def verify(run, reject):
    run(r"""
import std.memory.allocator
import std.memory

var trace = 0
struct item(val id: int) { ~item() { trace = trace * 10 + id } }
fun main(): int {
    var mem = linear_allocator(capacity: 32)
    val a = mem.create<item>(1)
    if (true) {
        val cp = mem.checkpoint()
        discard mem.create<item>(2)
        discard mem.create<item>(3)
    }
    if (trace != 32) return 1
    mem.reset()
    if (trace != 321 || mem.used_bytes != 0) return 2
    var storage: uint8[64] = {}
    var fixed = fixed_linear_allocator(storage)
    discard fixed.allocate<int>(3)
    if (fixed.try_allocate<int>(40) != null) return 3
    try { discard fixed.allocate<int>(30); return 4 } catch (allocation_error.out_of_memory) {}
    if (true) {
        val outer = mem.checkpoint()
        var inner = mem.checkpoint()
        discard mem.create<item>(4)
        inner.commit()
        try { mem.release(); return 5 } catch (allocation_error.checkpoint_active) {}
    }
    if (trace != 3214) return 6
    mem.release()
    if (mem.capacity != 0 || mem.try_allocate<int>(usize.max_value) != null) return 7
    var small: uint8[8] = {}
    var tiny = fixed_linear_allocator(small)
    try { discard tiny.create<item>(5); return 8 } catch (allocation_error.out_of_memory) {}
    if (tiny.used_bytes != 0 || trace != 3214) return 9
    return 0
}
""")
