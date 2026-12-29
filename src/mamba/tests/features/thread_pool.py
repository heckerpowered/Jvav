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

    run(r"""
import std.collections
import std.concurrency.async
import std.concurrency.thread

fun drain(pool: thread_pool, count: int): int {
    val jobs = vector<awaitable<int>>()
    for (var i = 0; i < count; i += 1) {
        val n = i
        jobs.push_back(pool.submit { n * 3 + 1 })
    }
    for (var i = count; i > 0; i -= 1) {
        val job = jobs[(i - 1) as usize]
        val expected = (i - 1) * 3 + 1
        if (job.join() != expected || job.join() != expected) return 1
    }
    return 0
}

fun nested(pool: thread_pool): awaitable<int> {
    val local = thread_pool(2)
    val pending = local.submit { 41 }
    if (drain(pool, 257) != 0) return local.submit { 0 }
    return pending
}

fun main(): int {
    val pool = thread_pool(2)
    if (drain(pool, 1) != 0) return 1
    if (nested(pool).join() != 41) return 2
    if (drain(pool, 513) != 0) return 3
    if (drain(pool, 4) != 0) return 4
    return 0
}
""")

    run(r"""
import std.concurrency.async
import std.concurrency.thread
import std.concurrency.completion
import std.collections

#if target.darwin || target.linux
fun exercise(loop: scheduler, count: usize): int {
    val watches = vector<exit_watch>()
    for (var i: usize = 0; i < count; i += 1) {
        val watch = subscribe_exit(101 + i, true)
        if (watch.failed) return 1
        watches.push_back(watch)
        post_result(watch.registration)
    }
    discard loop.run_one()
    var delivered: usize = 0
    for (var i: usize = 0; i < count; i += 1) {
        val old = watches[i]
        if (old.event.wait().done()) delivered += 1
        else withdraw_exit(old)
        val fresh = subscribe_exit(old.source, true)
        if (fresh.failed || fresh.key == old.key) return 2
        watches[i] = fresh
    }
    if (delivered != 1) return 3
    for (var i: usize = 0; i < count + 4; i += 1) discard loop.run_one()
    for (watch in watches) {
        if (watch.event.wait().done()) return 4
        post_result(watch.registration)
    }
    for (var i: usize = 0; i < count + 4; i += 1) discard loop.run_one()
    for (watch in watches) {
        if (!watch.event.wait().done()) return 5
    }
    return 0
}
#endif

fun main(): int {
#if target.darwin || target.linux
    val loop = scheduler()
    for (var pass = 0; pass < 8; pass += 1) {
        if (exercise(loop, 2) != 0) return 1
        if (exercise(loop, 17) != 0) return 2
        if (exercise(loop, 65) != 0) return 3
    }
#endif
    return 0
}
""")

    run(r"""
import std.concurrency.thread
import std.concurrency.async
import std.concurrency.completion
import std.collections

fun submit_all(first: thread_pool, second: thread_pool, count: int, base: int): vector<awaitable<int>> {
    val work = vector<awaitable<int>>()
    for (var i = 0; i < count; i += 1) {
        val value = base + i
        if ((i & 1) == 0) work.push_back(first.submit { value + 1 })
        else work.push_back(second.submit { value + 1 })
    }
    return work
}

fun exercise(): int {
    val loop = scheduler()
    val first = thread_pool(2)
    val second = thread_pool(2)
    for (var round = 0; round < 8; round += 1) {
        val base = round * 1024
        val count = round % 3 == 0 ? 1 : (round % 3 == 1 ? 23 : 513)
        val work = submit_all(first, second, count, base)
        for (var i = count; i > 0; i -= 1) {
            val task = work[(i - 1) as usize]
            var remaining = 300000
            while (!task.done() && remaining > 0) {
                if (!loop.run_one()) this_thread.yield()
                remaining -= 1
            }
            if (!task.done() || task.join() != base + i || task.join() != base + i) return 1
        }
#if target.darwin || target.linux
        val plain = subscribe_exit(977, true)
        if (plain.failed) return 2
        for (var i = 0; i < 5; i += 1) discard loop.run_one()
        if (plain.event.wait().done()) return 3
        post_result(plain.registration)
        for (var i = 0; i < 32; i += 1) discard loop.run_one()
        if (!plain.event.wait().done()) return 4
#endif
    }
    return 0
}

fun main(): int {
    if (exercise() != 0) return 1
    if (exercise() != 0) return 2
    return 0
}
""")
