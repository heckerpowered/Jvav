"""Event-loop ordering, cooperative cancellation and ownership of pending inputs."""


def verify(run, reject):
    run("""
import std.concurrency.async

enum Failure { expected }
async fun fail(): awaitable<int> { throw Failure.expected }
async fun main(): awaitable<int> {
    val first = cancellation_source()
    val pending = first.token.wait()
    val failed = fail()
    val ready = when_any(pending, failed, sleep(0))
    if (!ready.done() || ready.result() != 1 || pending.done()) return 1
    try {
        discard await failed
        return 2
    } catch (Failure.expected) {}
    val repeated = when_any(pending, pending)
    val single = when_any(pending)
    if (repeated.done() || single.done()) return 3
    first.cancel()
    if (await repeated != 0 || await single != 0) return 4
    return 0
}
""")
    run("""
import std.concurrency.async
async fun main(): awaitable<int> {
    val a = cancellation_source()
    val b = cancellation_source()
    val x = a.token.wait()
    val y = b.token.wait()
    val first = when_any(x, y)
    val second = when_any(y, x)
    val both = when_all(x, y)
    b.cancel()
    a.cancel()
    if (await first != 1 || await second != 0) return 1
    await both
    if (await when_any(x, y) != 0) return 2
    return 0
}
""")
    run("""
import std.concurrency.async
import std.time

async fun produce(gate: awaitable<void>): awaitable<int> {
    await gate
    return 42
}
async fun main(): awaitable<int> {
    val source = cancellation_source()
    val task = produce(source.token.wait())
    try {
        discard await wait_for(task, milliseconds(1))
        return 1
    } catch (async_error.timeout) {}
    if (task.done()) return 2
    try {
        await wait_until(source.token.wait(), instant.now() - seconds(1))
        return 3
    } catch (async_error.timeout) {}
    source.cancel()
    if (await wait_for(task, seconds(1)) != 42) return 4
    if (await wait_for(task, nanoseconds(0)) != 42) return 5
    return 0
}
""")
    run("""
import std.concurrency.async
import std.time

async fun main(): awaitable<int> {
    val cancel = cancellation_source()
    val token = cancel.token
    val gate = cancellation_source()
    val work = gate.token.wait()
    val a = sleep(seconds(60), token)
    val b = wait_for(work, token)
    val c = wait_for(work, seconds(90), token)
    if (a.done() || b.done() || c.done() || token.cancelled()) return 1
    cancel.cancel()
    cancel.cancel()
    if (!token.cancelled()) return 2
    try { token.throw_if_cancelled(); return 3 } catch (async_error.cancelled) {}
    try { await a; return 4 } catch (async_error.cancelled) {}
    try { await b; return 5 } catch (async_error.cancelled) {}
    try { await c; return 6 } catch (async_error.cancelled) {}
    try { await sleep(0, token); return 7 } catch (async_error.cancelled) {}
    if (work.done()) return 8
    gate.cancel()
    await work
    return 0
}
""")
    run("""
import std.concurrency.async

var order = 0
async fun mark(n: int) {
    await yield_now()
    order = order * 10 + n
}
async fun main(): awaitable<int> {
    val a = mark(1)
    val b = mark(2)
    if (order != 0 || a.done() || b.done()) return 1
    await yield_now()
    if (order != 12) return 2
    await when_all(a, b)
    return 0
}
""")
    run("""
import std.concurrency.async
import std.time

var drops = 0
class Token {
    val id: int
    ~Token() { drops += 1 }
}
async fun make(): awaitable<Token> {
    await yield_now()
    return Token(7)
}
async fun race(signal: awaitable<void>): awaitable<int> {
    val item = make()
    val either = when_any(signal, item, item)
    if (await either != 1) return 1
    val kept = await wait_for(item, seconds(30))
    if (kept.id != 7 || kept != item.result() || drops != 0) return 2
    return 0
}
async fun main(): awaitable<int> {
    val gate = cancellation_source()
    val status = await race(gate.token.wait())
    if (status != 0) return status
    if (drops != 1) return 3
    gate.cancel()
    await yield_now()
    if (drops != 1) return 4
    return 0
}
""")
    run("""
import std.concurrency.async
import std.time

enum Failure { expected }
async fun fail(): awaitable<int> {
    await yield_now()
    throw Failure.expected
}
async fun main(): awaitable<int> {
    val cancel = cancellation_source()
    val task = fail()
    try {
        discard await wait_until(task, instant.now() + seconds(60), cancel.token)
        return 1
    } catch (Failure.expected) {}
    try { discard task.result(); return 2 } catch (Failure.expected) {}
    await sleep(milliseconds(1), cancel.token)
    if (cancel.token.cancelled()) return 3
    cancel.cancel()
    await cancel.token.wait()
    return 0
}
""")
    reject("""
import std.concurrency.async
fun bad() { discard when_any(sleep(0), 1) }
""", "when_any requires")
