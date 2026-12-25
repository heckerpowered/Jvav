"""Reuse workers, await across schedulers, propagate errors and drain on shutdown."""


def verify(run, reject):
    run(r"""
import std.concurrency.async
import std.concurrency.thread
import std.time

async fun transform(x: awaitable<int>): awaitable<int> {
    val n = await x
    return n + 1
}
enum failure { expected }
fun fail(): int { throw failure.expected }
fun detached(): awaitable<int> {
    val local = thread_pool(2)
    return local.submit { 42 }
}
fun main(): int {
    val pool = thread_pool(1)
    val sched = scheduler()
    val first = pool.submit { this_thread.id() }
    val second = pool.submit { this_thread.id() }
    if (first.join() == this_thread.id() || first.join() != second.join()) return 1
    val n = 40
    val pending = pool.submit { n + 1 }
    val result = sched.submit { transform(pending) }
    if (sched.run(result) != 42) return 2
    val error = pool.submit { fail() }
    try { discard error.join(); return 3 } catch (failure.expected) {}
    val unit = pool.submit { this_thread.yield() }
    unit.join()
    if (detached().join() != 42) return 4
    try { discard thread_pool(0); return 5 } catch (thread_error.invalid_argument) {}
    return 0
}
""")
