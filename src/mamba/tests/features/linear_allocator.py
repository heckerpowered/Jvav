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
    run(r"""
import std.memory
import std.memory.allocator
import std.memory.resource

fun main(): int {
    var data: byte[80] = {}
    var fixed = fixed_linear_allocator(span<byte>(data).subspan(1, 71))
    val values = fixed.allocate<uint64>(8)
    unsafe { if (values as uintptr % alignof(uint64) != 0) return 1 }
    if (fixed.try_allocate<uint64>(1) != null) return 2
    var mem = linear_allocator(capacity: 32)
    for (var i = 0; i < 3; i += 1) {
        val head = mem.allocate<uint8>(31)
        unsafe { *head = 11 }
        if (true) {
            val cp = mem.checkpoint()
            val middle = mem.allocate<uint64>(4)
            val big = mem.allocate<uint8>(70000)
            unsafe {
                *middle = 123
                big[0] = 44
                big[69999] = 99
                heap.trim()
                if (*head != 11 || *middle != 123 || big[0] != 44 || big[69999] != 99) return 3
            }
        }
        if (mem.used_bytes != 31 || mem.capacity < 70063) return 4
        val held = mem.capacity
        mem.reset()
        if (mem.allocate<uint8>(31) != head || mem.capacity != held) return 5
        mem.release()
        if (mem.capacity != 0 || mem.used_bytes != 0) return 6
    }
    heap.trim()
    return 0
}
""")
    run([r"""
namespace std.memory.resource
import std.runtime

struct heap {
    static unsafe noexcept fun allocate(bytes: usize, alignment: usize): void* { fastfail() }
    static unsafe noexcept fun deallocate(address: void*, bytes: usize, alignment: usize) { fastfail() }
}
unsafe noexcept fun try_allocate_bytes(bytes: usize, alignment: usize): void* { fastfail() }
""", r"""
import std.memory.allocator

fun main(): int {
    var mem = linear_allocator()
    val p = mem.allocate<int>(2048)
    unsafe { *p = 91 }
    mem.release()
    return 0
}
"""])
    run(r"""
import std.memory.allocator
import std.concurrency.thread

fun exercise(seed: int): int {
    for (var i = 0; i < 128; i += 1) {
        var mem = linear_allocator(capacity: 4096)
        val p = mem.allocate<int>(1024)
        val q = mem.allocate<int>(1024)
        unsafe {
            p[1023] = seed
            q[0] = i
            if (p[1023] != seed || q[0] != i) return 1
        }
    }
    return 0
}
fun main(): int {
    val a = thread { exercise(11) }
    val b = thread { exercise(22) }
    val here = exercise(33)
    return here + a.join() + b.join()
}
""")
