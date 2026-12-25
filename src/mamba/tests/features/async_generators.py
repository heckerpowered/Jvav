"""Drive lazy async frames, including repeated probes and abandoned waiters."""


def verify(run, reject):
    run("""
import std.concurrency.async
enum failure { boom }
var starts = 0
var released = 0
struct guard { ~guard() { released += 1 } }
async fun numbers(n: int): async_generator<int> {
    val resource = guard()
    starts += 1
    for (i in 1..n) {
        await yield_now()
        yield i
    }
}
async fun fail(): async_generator<int> {
    yield 1
    await sleep(1)
    throw failure.boom
}
async fun main(): awaitable<int> {
    val source = numbers(4)
    if (starts != 0) return 1
    var sum = 0
    for await (n in source) sum += n
    if (sum != 10 || starts != 1 || released != 1) return 2
    for await (n in source) { if (n == 2) break }
    if (starts != 2 || released != 2) return 3
    try { for await (n in fail()) sum += n; return 4 } catch (failure.boom) {}
    val mapped = await source.as_async_sequence().filter { it > 1 }.map { it * 2 }.take(2).to_vector()
    if (mapped.size() != 2 || mapped[0] != 4 || mapped[1] != 6) return 5
    return 0
}
""")
    run("""
import std.concurrency.async
var released = 0
struct guard { ~guard() { released += 1 } }
async fun names(first: string): async_generator<string> {
    val lifetime = guard()
    await sleep(1)
    yield first + "!"
    await yield_now()
    yield "last"
}
fun detached(): awaitable<bool> {
    val cursor = names("gone").async_iterator()
    return cursor.has_next_async()
}
async fun main(): awaitable<int> {
    if (!await detached() || released != 1) return 1
    val source = names("first")
    val a = source.async_iterator()
    val b = source.async_iterator()
    val x = a.has_next_async()
    val y = a.has_next_async()
    val z = b.has_next_async()
    if (!await x || !await y || !await z) return 2
    if (!await a.has_next_async() || a.next() != "first!" || b.next() != "first!") return 3
    if (!await a.has_next_async() || a.next() != "last" || await a.has_next_async()) return 4
    if (await a.has_next_async()) return 5
    return 0
}
""")
    reject("import std.concurrency.async\nfun wrong(): async_generator<int> { yield 1 }")
    reject("import std.concurrency.async\nasync fun wrong(): awaitable<int> { yield 1 }")
    reject("import std.concurrency.async\nasync fun wrong(): async_generator<int> { yield }")
    run(r"""
import std.concurrency.async
import std.time
async fun numbers(): async_generator<int> {
    yield 1
    await sleep(8)
    yield 2
}
async fun main(): awaitable<int> {
    val (tx, rx) = async_queue<int>(2)
    val cursor = rx.with_timeout(milliseconds(1)).async_iterator()
    try { discard await cursor.has_next_async(); return 1 } catch (async_error.timeout) {}
    if (await cursor.has_next_async()) return 2
    await tx.push_async(8)
    if (await rx.pop_async() != 8) return 3
    val source = cancellation_source()
    val task = rx.filter { it > 0 }.map { it * 2 }.take(1).with_timeout(seconds(2)).with_cancellation(source.token).async_iterator().has_next_async()
    source.cancel()
    try { discard await task; return 4 } catch (async_error.cancelled) {}
    var sum = 0
    try {
        for await (n in numbers().with_timeout(milliseconds(1))) sum += n
        return 5
    } catch (async_error.timeout) {}
    if (sum != 1) return 6
    return 0
}
""")
    run(r"""
import std.concurrency.async
async fun numbers(): async_generator<int> {
    yield 3
    await yield_now()
    yield 4
}
async fun main(): awaitable<int> {
    val result = await numbers().filter { it > 3 }.map { it * 2 }.to_vector()
    return result[0] - 8
}
""")
