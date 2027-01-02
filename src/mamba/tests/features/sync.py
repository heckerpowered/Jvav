"""Synchronous locks, shared captures and guard lifetimes."""


def verify(run, reject):

    run("""
import std.concurrency.thread
import std.concurrency.sync

fun count(counter: mutex<int>) {
    for (var i = 0; i < 2000; i += 1)
        counter.with_lock { n -> n += 1 }
}

fun main(): int {
    val counter = mutex(0)
    val a = thread { count(counter) }
    val b = thread { count(counter) }
    count(counter)
    a.join()
    b.join()
    val n = counter.with_lock { it }
    if (n != 6000) return 1
    return 0
}
""")

    run("""
import std.concurrency.sync
import std.concurrency.thread
var counter = 0
var gate: spin_mutex = spin_mutex()
fun increment() {
    for (var i = 0; i < 10000; i += 1) gate.with_lock { counter += 1 }
}
fun main(): int {
    val a = thread { increment() }
    increment()
    a.join()
    if (counter != 20000) return 1
    return 0
}
""")

    run("""
import std.concurrency.sync
import std.concurrency.thread
import std.concurrency.atomic
import std.time

var ready = atomic<int>(0)
fun hold(m: mutex<void>) {
    val guard = m.lock()
    ready.store(1)
    while (ready.load() == 1) this_thread.yield()
}

fun main(): int {
    val m = mutex()
    val worker = thread { hold(m) }
    while (ready.load() == 0) this_thread.yield()
    val busy = m.try_lock() == null
    val start = instant.now()
    val timed_out = m.try_lock(milliseconds(5)) == null
    val elapsed = start.elapsed()
    ready.store(2)
    worker.join()
    if (!busy || !timed_out || elapsed < milliseconds(4)) return 1
    val guard = m.try_lock(milliseconds(100)) ?: return 2
    return 0
}
""")

    run("""
import std.concurrency.sync
import std.time
enum failure { expected }
fun work() { throw failure.expected }
fun update_count(c: mutex<int>) {
    var g = c.lock()
    g.value += 5
    if (c.try_lock() != null) throw failure.expected
}
fun main(): int {
    val c = mutex(10)
    update_count(c)
    try {
        c.with_lock { n -> n += 1; work() }
        return 1
    } catch (failure.expected) {}
    var g = c.try_lock(milliseconds(1)) ?: return 2
    if (g.value != 16) return 3
    val gate = mutex()
    try { gate.with_lock { work() }; return 4 } catch (failure.expected) {}
    val hold = gate.try_lock() ?: return 5
    return 0
}
""")

    run("""
import std.concurrency.sync

fun main(): int {
    var total = 0
    val gate = mutex()
    gate.with_lock { total += 1 }
    val n = gate.with_lock { total += 1; total }
    if (n != 2) return 1
    var spin = spin_mutex()
    spin.with_lock { total += 1 }
    if (total != 3) return 2
    val g = spin.try_lock() ?: return 3
    if (spin.try_lock() != null) return 4
    return 0
}
""")

    run("""
import std.concurrency.sync
import std.collections
struct pair(var a: int, var b: int)
fun main(): int {
    val p = mutex(pair(3, 4))
    p.with_lock { v -> v.a += v.b }
    if (p.with_lock { v -> v.a } != 7) return 1
    val a = mutex(vector<int>())
    a.with_lock { items -> items.push_back(123) }
    if (a.with_lock { items -> items[0] } != 123) return 2
    return 0
}
""")

    run("""
import std.concurrency.sync
import std.concurrency.async
async fun main(): awaitable<int> {
    val c = mutex(10)
    if (true) {
        var g = c.lock()
        g.value += 2
    }
    await yield_now()
    return c.with_lock { value -> value - 12 }
}
""")

    reject("""
import std.concurrency.sync
import std.concurrency.async
async fun main() {
    val c = mutex(0)
    var g = c.lock()
    await yield_now()
    g.value += 1
}
""", "cannot suspend while holding")

    reject("""
import std.concurrency.sync
import std.concurrency.async
async fun main() {
    val c = mutex(0)
    val g = c.try_lock()
    await yield_now()
}
""", "cannot suspend while holding")

    reject("""
import std.concurrency.sync
import std.concurrency.coroutine
fun suspend(): coroutine<void> {
    val m = mutex()
    val g = m.lock()
    yield
}
""", "cannot suspend while holding")

    reject("""
import std.concurrency.sync
import std.concurrency.async
async fun main() {
    val m = mutex()
    m.with_lock { await yield_now() }
}
""", "await requires an async function")

    reject("""
import std.concurrency.sync
fun copy() {
    val counter = mutex(0)
    val g = counter.lock()
    val alias = g
}
""", "cannot be copied")

    reject("""
import std.concurrency.sync
fun escape(counter: mutex<int>): mut ref int {
    var g = counter.lock()
    return ref g.value
}
""", "a returned reference")

    reject("""
import std.concurrency.sync
import std.concurrency.thread
fun main() {
    val c = mutex(10)
    c.with_lock { value ->
        val w = thread { value + 1 }
        discard w.join()
    }
}
""", "cannot capture parameter")

    reject("""
import std.concurrency.sync
fun bad(m: mutex<int>): int* {
    unsafe {
        return m.with_lock { n -> &n }
    }
}
""", "address may outlive")

    run("""
import std.concurrency.sync
var dropped = 0
class Item(val id: int) {
    ~Item() { dropped += id }
}
var state = mutex(Item(1))
fun replace() { state = mutex(Item(2)) }
fun main(): int {
    val first = state.with_lock { item ->
        replace()
        dropped != 0 ? 7 : item.id
    }
    if (first != 1 || dropped != 1) return 1
    val second = state.with_lock { it.id }
    if (second != 2) return 2
    return 0
}
""")


    run("""
import std.concurrency.atomic
import std.concurrency.sync
import std.concurrency.thread
import std.time
var started = atomic<int>(0)
fun update(m: mutex<int>) {
    discard started.fetch_add(1)
    for (var i = 0; i < 256; i += 1) {
        var guard = m.try_lock(nanoseconds(1)) ?: m.lock()
        guard.value += 1
    }
}
fun main(): int {
    val m = mutex(0)
    val a = thread { update(m) }
    val b = thread { update(m) }
    val c = thread { update(m) }
    while (started.load() != 3) this_thread.yield()
    update(m)
    a.join()
    b.join()
    c.join()
    val held = m.try_lock(milliseconds(10)) ?: return 1
    if (held.value != 1024 || m.try_lock() != null) return 2
    return 0
}
""")

    run(r"""
import std.concurrency.sync

enum Failure { expected }
var drops = 0
class Payload(val id: int) {
    ~Payload() { drops += 1 }
}

fun replace_owner(): int {
    var owner = mutex(Payload(0))
    for (var i = 0; i < 8; i += 1) {
        val guard = owner.lock()
        owner = mutex(Payload(i + 1))
        if (guard.value.id != i || drops != i) return 1
    }
    return 0
}

fun from_local(): lock_guard {
    val owner = mutex()
    return owner.lock()
}

fun main(): int {
    if (replace_owner() != 0 || drops != 9) return 1
    val escaped = from_local()
    val gate = mutex()
    val counter = mutex(0)
    for (var i = 0; i < 20; i += 1) {
        try {
            val hold = gate.lock()
            var guard = counter.lock()
            guard.value += 1
            if (i == 3) throw Failure.expected
            if (i == 5) continue
        } catch (Failure.expected) {}
        val again = gate.try_lock() ?: return 3
        val value = counter.try_lock() ?: return 4
        if (value.value != i + 1) return 5
    }
    return 0
}
""")
