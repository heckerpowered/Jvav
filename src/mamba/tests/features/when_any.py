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

    run("""
import std.concurrency.async
import std.time

enum failure { broken }
struct item(val text: string, val id: int)
async fun success(): awaitable<item> = item("done", 42)
async fun failed(): awaitable<int> { throw failure.broken }
async fun main(): awaitable<int> {
    val stop = cancellation_source()
    stop.cancel()
    val task = success()
    val result = wait_for(task, milliseconds(0), stop.token)
    if (!result.done() || result.result().id != 42 || (await result).text != "done") return 1
    if ((await wait_for(task, stop.token)).id != 42 || (await task).id != 42) return 2
    val failure_task = failed()
    val earlier = instant.now() - seconds(1)
    val limited = wait_until(failure_task, earlier, stop.token)
    if (!limited.done()) return 3
    try { discard await limited; return 4 } catch (failure.broken) {}
    try { discard await wait_for(failure_task, stop.token); return 5 } catch (failure.broken) {}
    await wait_for(stop.token.wait(), earlier.remaining(), stop.token)
    return 0
}
""")

    run("""
import std.concurrency.async

enum failure { broken }
var trace = 0
var alive = 0
class lease {
    ~lease() { alive -= 1 }
}
async fun mark(n: int): awaitable<int> {
    trace = trace * 10 + n
    return n
}
async fun failed(): awaitable<int> {
    trace = trace * 10 + 1
    throw failure.broken
}
async fun hold(): awaitable<lease> {
    alive += 1
    return lease()
}
async fun later(): awaitable<int> {
    await yield_now()
    trace = trace * 10 + 4
    return 4
}
async fun main(): awaitable<int> {
    val choice = when_any(failed(), mark(2), mark(3))
    if (!choice.done() || choice.result() != 0 || await choice != 0 || trace != 123) return 1
    val background = later()
    if (await when_any(mark(1), background, hold()) != 0) return 2
    if (alive != 0 || trace != 1231 || background.done()) return 3
    val other = when_any(background, mark(2))
    if (await other != 1 || background.done()) return 4
    if (await background != 4 || trace != 123124) return 5
    val alias = mark(2)
    if (await when_any(alias, alias) != 0 || await alias != 2) return 6
    val all = when_all(alias, alias, background)
    if (!all.done()) return 7
    val values = await all
    if (values.size() != 3 || values[0] != 2 || values[1] != 2 || values[2] != 4) return 8
    return 0
}
""")

    run(r"""
import std.concurrency.async
import std.time

enum failed { expected }
var calls = 0
var pending_calls = 0

async fun ready(value: int): awaitable<int> {
    calls += 1
    if (value < 0) throw failed.expected
    return value
}
async fun resume_later(): awaitable<int> {
    pending_calls += 1
    await yield_now()
    return 17
}
async fun observed(input: awaitable<int>): awaitable<int> = input.result() + 1
fun choose(input: awaitable<int>, token: cancellation_token): awaitable<int> {
    if (input.done()) return observed(input)
    if (token.cancelled()) return ready(0)
    return resume_later()
}
async fun main(): awaitable<int> {
    val stop = cancellation_source()
    stop.cancel()
    if (await wait_for(ready(19), 0.seconds, stop.token) != 19) return 1
    if (await choose(ready(20), stop.token) != 21) return 2
    if (await wait_for(ready(22), stop.token) != 22) return 3
    try { discard await wait_for(ready(-1), 0.seconds); return 4 } catch (failed.expected) {}
    try { discard await choose(ready(-1), stop.token); return 5 } catch (failed.expected) {}
    if (calls != 5 || pending_calls != 0) return 6
    val shared = ready(40)
    val first = wait_for(shared, 1.seconds)
    if (await first != 40 || await shared != 40 || first.result() != 40 || calls != 6) return 7
    val future = resume_later()
    if (future.done() || pending_calls != 1) return 8
    if (await choose(future, stop.token) != 0 || calls != 7) return 9
    if (await wait_for(future, 10.seconds) != 17) return 10
    if (await choose(future, stop.token) != 18 || pending_calls != 1) return 11
    return 0
}
""")
