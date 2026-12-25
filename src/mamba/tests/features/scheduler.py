"""Exercise isolated ready queues, inherited waits, custom clocks and self-join."""


def verify(run, reject):
    run(r"""
import std.concurrency.async

var events = 0
var ticks: uint64 = 0
fun read_ticks(): uint64 = ticks
fun advance(delay: uint64) { ticks += delay }

async fun compute(n: int): awaitable<int> {
    await yield_now()
    events = events * 10 + n
    return n * 2
}
async fun delayed(): awaitable<int> {
    await sleep(5)
    return 42
}
async fun parent(task: awaitable<int>): awaitable<int> {
    val n = await task
    return n + 1
}
async fun cannot_join(): awaitable<int> {
    await yield_now()
    val other = compute(3)
    try { discard other.join(); return 0 } catch (scheduler_error.blocking_join) {}
    return await other
}
fun main(): int {
    val a = scheduler()
    val b = scheduler()
    val x = a.submit { compute(1) }
    val y = b.submit { compute(2) }
    val z = b.submit { parent(x) }
    if (a.run(x) != 2 || events != 1 || y.done() || z.done()) return 1
    if (b.run(y) != 4 || b.run(z) != 3 || events != 12) return 2
    if (a.run_one() || b.run_one()) return 3
    a.set_clock(read_ticks)
    a.set_wait(advance)
    val p = a.submit { delayed() }
    if (p.join() != 42 || ticks != 5000000) return 4
    val nested = b.submit { cannot_join() }
    if (b.run(nested) != 6) return 5
    return 0
}
""")
