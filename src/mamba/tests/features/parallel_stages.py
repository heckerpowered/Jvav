"""Exercise bounded stages and failure propagation through actual scheduler and worker calls."""


def verify(run, reject):
    run("""
import std.collections
fun first(v: vector<int>): int? = v[0]
fun main(): int {
    val v = vector<int>()
    v.push_back(42)
    return first(v) ?: 1
}
""", status=42)
    run("""
import std.collections
import std.concurrency.thread
import std.concurrency.async
fun check(n: int) { discard n + 1 }
fun main(): int {
    val values = vector<int>()
    for (i in 1..7) values.push_back(i)
    val pool = thread_pool(2)
    if (values.as_parallel(2).sum() != 28) return 6
    if (values.as_parallel().sum() != 28) return 7
    val stage = values.as_parallel(pool)
    val result = stage.map { it * 2 }.take(3).to_vector()
    if (result.size() != 3 || result[0] != 2 || result[2] != 6) return 1
    if ((stage.reduce { a, b -> a + b } ?: 0) != 28) return 2
    if (stage.sum() != 28) return 3
    stage.for_each { check(it) }
    return 0
}
""")
    run("""
import std.concurrency.async
import std.time
enum failure { boom }
var finished = 0
async fun slow(cancel: cancellation_token): awaitable<int> {
    try { await sleep(2000, cancel) } catch (async_error.cancelled) { finished += 1 }
    return 3
}
async fun fail() {
    await yield_now()
    throw failure.boom
}
async fun main(): awaitable<int> {
    val group = task_group()
    val a = group.fork { slow(token) }
    val b = group.fork { fail() }
    try {
        await group.join()
        return 1
    } catch (failure.boom) {}
    if (finished != 1 || !a.done() || !b.done()) return 2
    return 0
}
""")
    run("""
import std.collections
import std.concurrency.async
var running = 0
var peak = 0
async fun work(n: int): awaitable<int> {
    running += 1
    if (running > peak) peak = running
    await sleep(7 - n)
    running -= 1
    return n * n
}
async fun main(): awaitable<int> {
    val values = vector<int>()
    for (n in 1..6) values.push_back(n)
    val mapped = await values.as_concurrent(2).map_async { work(it) }.to_vector()
    if (running != 0 || peak != 2 || mapped.size() != 6 || mapped[0] != 1 || mapped[5] != 36) return 1
    val others = await values.as_concurrent(2, prefetch: 1).unordered().map_async { work(it) }.take(2).to_vector()
    if (others.size() != 2 || running != 0) return 2
    return 0
}
""")
    run("""
import std.concurrency.async
async fun main(): awaitable<int> {
    val (tx, rx) = async_queue<int>(8)
    for (i in 1..6) await tx.push_async(i)
    val items = rx.as_async_sequence().filter { it % 2 == 0 }.map { it * 2 }
    val zero = await items.take(0).to_vector()
    if (!zero.empty() || rx.size() != 6) return 1
    val first = await items.take(2).to_vector()
    if (first.size() != 2 || first[0] != 4 || first[1] != 8 || rx.size() != 2) return 2
    for await (n in items.take(1)) if (n != 12) return 3
    if (!rx.empty()) return 4
    return 0
}
""")
    run("""
import std.concurrency.async
var finished = 0
async fun slow(): awaitable<int> {
    await sleep(1)
    finished += 1
    return 42
}
async fun main(): awaitable<int> {
    val result = await task_group {
        discard fork { slow() }
        fork { slow() }
    }
    if (finished != 2 || result != 42) return 1
    val g = task_group()
    val n = g.fork { slow() }
    await g.join()
    return n.result() - 42
}
""")
    run("""
import std.concurrency.async
import std.collections
var active = 0
var peak = 0
async fun worker(value: int): awaitable<int> {
    active += 1
    if (active > peak) peak = active
    await yield_now()
    active -= 1
    return value
}
fun main(): int {
    val values = vector<int>()
    for (i in 1..8) values.push_back(i)
    val sched = scheduler(default_concurrency: 2)
    val pending = values.as_concurrent(scheduler: sched).map_async { worker(it) }.to_vector()
    val result = sched.run(pending)
    if (peak != 2 || result.size() != 8) return 1
    val other = values.as_concurrent(4, scheduler: sched).map_async { worker(it) }.to_vector()
    discard sched.run(other)
    if (peak != 4) return 2
    return 0
}
""")
    run("""
import std.collections
import std.concurrency.thread
import std.concurrency.async
fun inner(item: int): int {
    val values = vector<int>()
    values.push_back(item)
    values.push_back(1)
    val worker = this_thread.id()
    val ids = values.as_parallel(2).map { n -> this_thread.id() }.to_vector()
    if (ids[0] != worker || ids[1] != worker) return 999
    return values.as_parallel().sum()
}
fun main(): int {
    val values = vector<int>()
    values.push_back(3)
    val pool = thread_pool(1)
    val mapped = values.as_parallel(pool).map { try! inner(it) }.to_vector()
    if (mapped[0] != 4) return 1
    val ids = values.as_parallel(1).map { n -> this_thread.id() }.to_vector()
    if (ids[0] == this_thread.id()) return 2
    try { discard values.as_parallel(0); return 3 } catch (thread_error.invalid_argument) {}
    return 0
}
""")
