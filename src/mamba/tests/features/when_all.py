"""Joining shared tasks across suspension requires the native event loop."""


def verify(run, reject):
    run("""
import std.concurrency.async

enum Failure { first, second }
var finished = 0
async fun fail_after(delay: int, error: Failure) {
    await sleep(delay)
    finished += 1
    throw error
}
async fun finish() {
    await sleep(3)
    finished += 1
}
async fun main(): awaitable<int> {
    val first = fail_after(1, Failure.first)
    val second = fail_after(0, Failure.second)
    val last = finish()
    val joined = when_all(first, second, last)
    if (first.done() || !second.done() || joined.done()) return 4
    try {
        await joined
        return 1
    } catch (Failure.first) {
        if (finished != 3) return 2
    }
    if (!joined.done() || !last.done()) return 5
    try {
        joined.result()
        return 6
    } catch (Failure.first) {}
    try? await first
    val ready = when_all(last, last)
    if (!ready.done()) return 7
    ready.result()
    if (finished != 3) return 3
    return 0
}
""")
    run("""
import std.concurrency.async
import std.collections

enum Failure { first, second }
var finished = 0
async fun value(delay: int, n: int): awaitable<int> {
    await sleep(delay)
    finished += 1
    if (n == 1) throw Failure.first
    if (n == 2) throw Failure.second
    return n
}
async fun main(): awaitable<int> {
    val first = value(1, 1)
    val second = value(0, 2)
    val last = value(3, 3)
    try {
        discard await when_all(first, second, last)
        return 1
    } catch (Failure.first) {
        if (finished != 3) return 2
    }
    val missing = try? await second
    if (missing.has_value) return 3
    val results = await when_all(value(1, 4), last, last)
    var digits = 0
    for (n in results) digits = digits * 10 + n
    if (digits != 433 || finished != 4) return 4
    if (!last.done() || last.result() != 3) return 5
    try {
        discard second.result()
        return 6
    } catch (Failure.second) {}
    return 0
}
""")
    run("""
import std.concurrency.async
import std.collections

var drops = 0
class Token {
    val id: int
    ~Token() { drops += 1 }
}
async fun make(id: int): awaitable<Token> {
    await sleep(1)
    return Token(id)
}
async fun inspect(): awaitable<int> {
    val task = make(7)
    val pair = when_all(task, task)
    val single = when_all(task)
    val values = await pair
    val other = await single
    val saved = task.result()
    if (saved.id != 7 || saved != task.result() || drops != 0) return 1
    var count = 0
    for (item in values) {
        if (item != saved) return 2
        count += 1
    }
    for (item in other) {
        if (item != saved) return 3
        count += 1
    }
    if (count != 3) return 4
    return 0
}
async fun main(): awaitable<int> {
    val status = await inspect()
    if (status != 0) return status
    if (drops != 1) return 5
    return 0
}
""")
    run("""
import std.concurrency.async
import std.collections
enum Failure { expected }
var drops = 0
class Token {
    val id: int
    ~Token() { drops += 1 }
}
async fun make(): awaitable<Token> {
    await sleep(1)
    return Token(42)
}
async fun fail(): awaitable<Token> { throw Failure.expected }
async fun detach() {
    val task = make()
    discard when_all(task, task)
    discard await task
}
async fun main(): awaitable<int> {
    try {
        discard await when_all(fail(), make())
        return 1
    } catch (Failure.expected) {}
    if (drops != 1) return 2
    await detach()
    // Let queued continuations run after the last user handle is gone.
    await sleep(1)
    if (drops != 2) return 3
    return 0
}
""")
    run("""
import std.concurrency.async
enum Failure { expected }
async fun fail() { throw Failure.expected }
async fun main(): awaitable<int> {
    val joined = when_all(sleep(0), fail(), sleep(1))
    if (joined.done()) return 1
    try {
        await joined
        return 2
    } catch (Failure.expected) {}
    val single = when_all(sleep(0))
    if (!single.done()) return 3
    await single
    return 0
}
""")
    reject("""
import std.concurrency.async
async fun value(): awaitable<int> = 1
fun bad() { discard when_all(sleep(0), value()) }
""", "same awaitable<T>")
