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
    run("""
import std.concurrency.atomic

distinct port<T> = uint16
using serial = port<uint8>
enum State { idle, busy }
struct Packet(val tag: serial, val data: uint16)
alignas(4) struct Slot { var packet: Packet }
noalloc fun change(order: memory_order): int {
    var p = atomic<serial>(serial(65535))
    if (p.exchange(serial(1), order) != serial(65535)) return 1
    if (p.compare_exchange(serial(2), serial(3), order) != serial(1) || p.load() != serial(1)) return 2
    if (p.compare_exchange(serial(1), serial(3), order) != serial(1) || p.load() != serial(3)) return 3
    var flag = atomic<State>(State.idle)
    if (flag.exchange(State.busy) != State.idle || flag.load() != State.busy) return 4
    val a = Packet(serial(42), 12)
    val b = Packet(serial(42), 13)
    var cell = atomic<Packet>(a)
    if (sizeof(atomic<Packet>) != 4 || alignof(atomic<Packet>) != 4) return 5
    if (cell.compare_exchange(b, b, order).data != 12 || cell.load().data != 12) return 6
    cell.store(b, memory_order.release)
    if (cell.load(memory_order.acquire).data != 13 || cell.exchange(a).data != 13) return 7
    var slot = Slot(a)
    unsafe {
        val ref = atomic_ref.from_pointer(&slot.packet)
        ref.store(b)
        if (ref.load().tag != serial(42) || ref.exchange(a).data != 13) return 8
        if (ref.compare_exchange(a, b, order, memory_order.relaxed).data != 12) return 9
    }
    return slot.packet.data as int - 13
}
fun main(): int {
    if (!is_always_lock_free<serial>() || !is_always_lock_free<Packet>()) return 10
    if (change(memory_order.release) != 0) return 11
    return change(memory_order.acquire_release)
}
""")
    run("""
import std.concurrency.atomic

struct Gap { var a: uint8 var b: uint16 }
struct Empty {}
struct Owner { private var text: string }
struct Borrow(mut ref n: int)
struct Drop { var n: int ~Drop() {} }
struct NoMove { var n: int NoMove(move other: NoMove) = delete }
struct Odd { var a: uint8 var b: uint8 var c: uint8 }
struct Wide { var a: uint64 var b: uint64 }
struct Plain { private var value: int }
fun main(): int {
    if (is_always_lock_free<void>() || is_always_lock_free<Empty>()) return 1
    if (is_always_lock_free<Gap>() || is_always_lock_free<Odd>() || is_always_lock_free<Wide>()) return 2
    if (is_always_lock_free<Owner>() || is_always_lock_free<Borrow>()) return 3
    if (is_always_lock_free<Drop>() || is_always_lock_free<NoMove>()) return 4
    if (is_always_lock_free<int[2]>() || is_always_lock_free<(int) -> int>()) return 5
    if (!is_always_lock_free<Plain>() || !is_always_lock_free<char>()) return 6
    return 0
}
""")
    run("""
import std.concurrency.atomic
import std.concurrency.thread

struct Counters(val n: uint32, val twice: uint32)
var counters = atomic<Counters>(Counters(0, 0))
fun increment(): int {
    for (i in 0..<1000) {
        var before = counters.load(memory_order.acquire)
        while (true) {
            if (before.twice != before.n * 2) return 1
            val next = Counters(before.n + 1, before.twice + 2)
            val observed = counters.compare_exchange(before, next, memory_order.acquire_release, memory_order.acquire)
            if (observed.n == before.n && observed.twice == before.twice) break
            before = observed
        }
    }
    return 0
}
fun main(): int {
    val worker = thread { increment() }
    val local = increment()
    if (worker.join() != 0 || local != 0) return 1
    val final = counters.load()
    if (final.n != 2000 || final.twice != 4000) return 2
    return 0
}
""")
    run("""
import std.concurrency.atomic
import std.concurrency.thread

var slot = atomic<int>(0)

fun publish(base: int): int {
    var balance = 0
    for (var i = 1; i <= 4096; i += 1) {
        val old = slot.compare_exchange(0, base + i, memory_order.acquire_release, memory_order.acquire)
        if (old < 0 || old > 8192) return -100000
        if (old == 0) balance += 1
        if ((i & 3) == 0 && slot.exchange(0) != 0) balance -= 1
    }
    return balance
}

fun main(): int {
    // Each publication has exactly one matching reset, even when a
    // different writer wins between a probe and the exchange.
    val other = thread { publish(4096) }
    val local = publish(0)
    if (local + other.join() != 0 || slot.load() != 0) return 1

    for (var i = 1; i <= 256; i += 1) {
        val old = slot.compare_exchange(0, i, memory_order.relaxed)
        if (old != (i % 2 == 0 ? i - 1 : 0)) return 2
        if (i % 2 == 0 && slot.exchange(0) != i - 1) return 3
    }
    for (var i = 1; i <= 256; i += 1) {
        if (slot.compare_exchange(0, i) != (i == 1 ? 0 : 1)) return 4
    }
    return slot.load() - 1
}
""")
    prefix = "import std.concurrency.atomic\n"
    reject(prefix + "fun f() { var a = atomic<ubitint(24)>(0) }", "atomic_value")
    reject(prefix + "fun f() { var a = atomic<bitint(128)>(0) }", "atomic_value")
    reject(prefix + "fun f() { var a = atomic<double>(1.0) }", "atomic_value")
    reject(prefix + "struct Gap(var x: uint8, var y: uint16)\nfun f() { var a = atomic<Gap>(Gap(1, 2)) }", "atomic_value")
    reject(prefix + "struct Box(val value: string)\nfun f() { var a = atomic<Box>(Box(\"x\")) }", "atomic_value")
    reject(prefix + "distinct Id = uint32\nfun f() { var a = atomic<Id>(Id(1)); a.store(2) }", "incompatible nominal types")
    reject(prefix + "distinct Id = uint32\nfun f() { var a = atomic<Id>(Id(1)); discard a.fetch_add(Id(2)) }", "atomic access requires")
    reject(prefix + "distinct Id = uint32\nfun f() { var a = atomic<Id>(Id(1)); discard a.load(memory_order.release) }", "invalid memory order")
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
