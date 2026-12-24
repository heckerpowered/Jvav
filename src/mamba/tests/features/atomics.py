"""In-place native atomics, order selection and rejected operations."""


def verify(run, reject):
    run("""
import std.concurrency.atomic

var shared = atomic<uint64>(7)
var other: int = 1
var flag = atomic_flag()

noalloc fun change(order: memory_order): uint64 {
    val old = shared.fetch_add(3, order)
    if (shared.compare_exchange(old + 3, old, order) != old + 3) return 0
    return old
}

fun main(): int {
    if (sizeof(atomic<uint64>) != 8 || sizeof(atomic<bool>) != 1) return 1
    if (!is_always_lock_free<int*>() || !is_always_lock_free<bool>() || is_always_lock_free<bitint(128)>()) return 2
    if (!shared.is_lock_free() || shared.load() != 7) return 3
    if (change(memory_order.relaxed) != 7 || change(memory_order.acquire) != 7) return 4
    if (change(memory_order.release) != 7 || change(memory_order.acquire_release) != 7) return 5
    if (change(memory_order.sequentially_consistent) != 7 || shared.load() != 7) return 6
    shared.store(3, memory_order.release)
    if (shared.exchange(5) != 3 || shared.load(memory_order.acquire) != 5) return 7
    if (shared.compare_exchange(4, 2) != 5 || shared.load() != 5) return 8
    if (shared.compare_exchange(5, 7, memory_order.acquire_release, memory_order.acquire) != 5) return 9
    if (shared.fetch_add(1) != 7 || shared.fetch_sub(2) != 8 || shared.fetch_or(1) != 6) return 10
    if (shared.fetch_and(3) != 7 || shared.fetch_xor(2) != 3 || shared.load() != 1) return 11
    var b = atomic<bool>(true)
    if (!b.exchange(false) || b.load() || b.compare_exchange(false, true) || !b.load()) return 12
    var ptr = atomic<int*>(null)
    if (ptr.compare_exchange(null, &other) != null || ptr.load() != &other) return 13
    if (ptr.exchange(null) != &other || ptr.load() != null) return 14
    var read_only = atomic<view int*>(null)
    if (read_only.load() != null || !is_always_lock_free<view int*>()) return 20
    if (flag.test() || flag.test_and_set() || !flag.test_and_set()) return 15
    flag.clear(memory_order.release)
    if (flag.test(memory_order.acquire)) return 16
    var n = 7
    unsafe {
        val p = atomic_ref.from_pointer(&n)
        val alias = p
        if (p.fetch_add(3) != 7 || alias.load() != 10) return 17
        if (alias.compare_exchange(10, 11) != 10 || p.load() != 11) return 18
    }
    if (n != 11) return 19
    return 0
}
""")
    for word in ("int8", "uint8", "int16", "uint16", "int32", "uint32", "int64", "uint64"):
        run(f"""
import std.concurrency.atomic
fun main(): int {{
    var a = atomic<{word}>(1)
    if (a.fetch_add(2, memory_order.relaxed) != 1) return 1
    if (a.compare_exchange(3, 9) != 3 || a.load() != 9) return 2
    return 0
}}
""")
    prefix = "import std.concurrency.atomic\n"
    reject(prefix + "fun f() { var a = atomic<ubitint(24)>(0) }", "atomic_value")
    reject(prefix + "fun f() { var a = atomic<bitint(128)>(0) }", "atomic_value")
    reject(prefix + "fun f() { var a = atomic<double>(1.0) }", "atomic_value")
    reject(prefix + "fun f() { var a = atomic<int>(1); val b = a }", "cannot be copied")
    reject(prefix + "fun f() { var a = atomic<int>(1); val b = move a }", "cannot be moved")
    reject(prefix + "fun f() { var a = atomic<bool>(true); discard a.fetch_add(false) }", "requires an integer")
    reject(prefix + "fun f() { var a = atomic<int>(1); discard a.load(memory_order.release) }", "invalid memory order")
    reject(prefix + "fun f() { var a = atomic<int>(1); a.store(0, memory_order.acquire) }", "invalid memory order")
    reject(prefix + "fun f() { var a = atomic<int>(1); discard a.compare_exchange(1, 0, memory_order.relaxed, memory_order.acquire) }", "invalid memory order")
    reject(prefix + "fun f() { var flag = atomic_flag(); flag.clear(memory_order.acquire) }", "invalid memory order")
    reject(prefix + "fun f() { val n = 1; unsafe { discard atomic_ref.from_pointer(&n) } }", "cannot infer")
    reject(prefix + "fun f() { var n = 1; discard __atomic_load(&n, memory_order.relaxed) }", "requires unsafe")
    reject(prefix + "fun f() { var n = 1; unsafe { __atomic_store(&n, 1, memory_order.acquire) } }", "invalid memory order")
    reject(prefix + "fun f() { var n = 1; unsafe { discard __atomic_compare_exchange(&n, 1, 2, memory_order.release, memory_order.acquire) } }", "invalid memory order")
