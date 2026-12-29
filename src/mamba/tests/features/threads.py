"""Desktop native threads, ownership and executor notifications."""


def verify(run, reject):
    run("""
import std.concurrency.thread
import std.concurrency.async
import std.time

var value = 0
fun publish_value() {
    this_thread.sleep(milliseconds(2))
    value = 42
}
fun scope() {
    val worker = thread { publish_value() }
    val alias = worker
    if (alias.id == this_thread.id()) throw thread_error.start_failed
}
async fun main(): awaitable<int> {
    scope()
    if (value != 42) return 1
    val parent = this_thread.id()
    val worker = thread(name: "identity", stack_size: 1048576) { this_thread.id() }
    if (worker.id == parent || worker.id != await worker || this_thread.id() != parent) return 2
    if (worker.join() != worker.id) return 3
    val n = 40
    val number: thread<int> = thread { n + 2 }
    val same = await when_all(number, number)
    if (same[0] != 42 || same[1] != 42 || number.join() != 42) return 4
    val unit = thread { this_thread.yield() }
    await unit
    unit.join()
    return 0
}
""")

    run("""
import std.concurrency.thread
import std.concurrency.async
import std.time
enum failure { expected }
fun fail(): int { throw failure.expected }
async fun main(): awaitable<int> {
    val worker = thread { fail() }
    try { discard await worker; return 1 } catch (failure.expected) {}
    try { discard worker.join(); return 2 } catch (failure.expected) {}
    val unit = thread { throw failure.expected }
    try { unit.join(); return 3 } catch (failure.expected) {}
    try { await unit; return 4 } catch (failure.expected) {}
    val other = thread { this_thread.sleep(milliseconds(2)); 23 }
    try { discard await when_all(worker, other); return 5 } catch (failure.expected) {}
    if (other.join() != 23) return 6
    return 0
}
""")

    run("""
import std.concurrency.thread
import std.concurrency.async
import std.time
var destroyed = 0
class result(val n: int) { ~result() { destroyed += 1 } }
async fun once(n: int): awaitable<int> {
    val worker = thread { result(n) }
    val a = await worker
    val b = worker.join()
    if (a != b || a.n != n) return 1
    return 0
}
async fun main(): awaitable<int> {
    for (var i = 0; i < 100; i += 1) {
        if (await once(i) != 0) return 1
        val worker = thread { 42 }
        val pending = when_any(worker)
        if (worker.join() != 42) return 2
        // A runnable continuation must not starve the already posted notification.
        for (var turn = 0; turn < 16 && !pending.done(); turn += 1) await yield_now()
        if (!pending.done() || await pending != 0) return 3
    }
    if (destroyed != 100) return 3
    return 0
}
""")

    run("""
import std.concurrency.async
import std.concurrency.atomic
import std.concurrency.thread
import std.time
var gate = atomic<int>(0)
fun gated(): int {
    while (gate.load() == 0) this_thread.yield()
    return 42
}
async fun main(): awaitable<int> {
    val worker = thread { gated() }
    val first = await when_any(worker, milliseconds(1))
    var timed_out = false
    try {
        discard await wait_for(limit: milliseconds(1), task: worker)
    } catch (async_error.timeout) { timed_out = true }
    gate.store(1)
    val result = await wait_until(worker, instant.now() + seconds(5))
    if (first != 1 || !timed_out || result != 42) return 1
    return 0
}
""")

    reject("""
enum failure { bad }
fun invoke(action: () -> void) { action() }
noexcept fun checked() { invoke { throw failure.bad } }
""", "noexcept")

    run(r"""
import std.collections
import std.text
import std.concurrency.thread

var shared = ""

fun lookup(): int {
    val map = hash_map<string, int>()
    map["abé\0".repeat(32)] = 42
    for (var i = 0; i < 128; i += 1) {
        if (!map.contains(shared) || map[shared] != 42) return 1
    }
    return 0
}

fun main(): int {
    for (var i = 0; i < 16; i += 1) {
        shared = "abé\0".repeat(32)
        val first = thread { lookup() }
        val second = thread { lookup() }
        val here = lookup()
        val a = first.join()
        val b = second.join()
        if (here != 0 || a != 0 || b != 0) return 1
    }
    return 0
}
""")

    run(r"""
import std.concurrency.thread
import std.concurrency.async

fun observe(): uintptr {
    val start = this_thread.id()
    for (var i = 0; i < 32; i += 1) {
        if (this_thread.id() != start) return 0
    }
    this_thread.yield()
    if (this_thread.id() != start) return 0
    return start
}

async fun main(): awaitable<int> {
    val parent = observe()
    if (parent == 0) return 1
    val worker = thread { observe() }
    if (worker.id == parent || worker.id != await worker) return 2
    if (worker.join() == 0 || this_thread.id() != parent) return 3
    if (this_thread.id() != observe()) return 4
    return 0
}
""")
