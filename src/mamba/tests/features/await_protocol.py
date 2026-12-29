"""Adapt ordinary types once at each await or standard task combinator."""


def verify(run, reject):
    run("""
import std.concurrency.async
import std.time
var evaluations = 0
var conversions = 0
async fun delayed(n: int): awaitable<int> {
    await yield_now()
    return n
}
struct job(val n: int) {
    operator fun await(): awaitable<int> {
        conversions += 1
        return delayed(this.n)
    }
}
fun next_job(): job {
    evaluations += 1
    return job(evaluations)
}
fun take<T>(task: awaitable<T>): awaitable<T> = task
fun explicit_task(n: int, task: awaitable<int>): awaitable<int> = task
async fun main(): awaitable<int> {
    if (await next_job() != 1) return 1
    val values = await when_all(next_job(), delayed(10), next_job())
    if (values[0] != 2 || values[1] != 10 || values[2] != 3) return 2
    val event = async_event()
    event.set()
    if (await when_any(next_job(), event) != 1) return 3
    await event
    await milliseconds(1)
    if (evaluations != 4 || conversions != 4) return 4
    if (await take(next_job()) != 5) return 5
    if (await explicit_task(task: next_job(), n: 0) != 6) return 6
    if (evaluations != 6 || conversions != 6) return 7
    return 0
}
""")

    run("""
import std.concurrency.async
enum failure { invalid, deferred }
struct request(val mode: int)
async fun failed(): awaitable<int> { throw failure.deferred }
operator await(r: request): awaitable<int> {
    if (r.mode == 0) throw failure.invalid
    return failed()
}
async fun main(): awaitable<int> {
    try { discard await request(0); return 1 } catch (failure.invalid) {}
    try { discard await request(1); return 2 } catch (failure.deferred) {}
    return 0
}
""")

    reject("""
import std.concurrency.async
struct bad { operator await(): int = 0 }
""", "operator await must return awaitable<T>")
    reject("""
import std.concurrency.async
fun main() { await async_event() }
""", "await requires an async function")
    reject("""
import std.concurrency.async
struct bad(val n: int)
async fun main() { await bad(0) }
""", "await requires an async function")

    run("""
import std.concurrency.async

enum issue { expected }
var started = 0
var released = 0
class Guard(val n: int) {
    ~Guard() { released += 1 }
}
private async fun immediate(value: int): awaitable<int> {
    started += 1
    if (value < 0) throw issue.expected
    return value
}
private async fun later(value: int): awaitable<int> {
    started += 1
    await yield_now()
    if (value < 0) throw issue.expected
    return value
}
private fun choose(queued: bool, value: int): awaitable<int> {
    val guard = Guard(value)
    if (queued) return later(value)
    return immediate(value)
}
private fun forward(queued: bool, value: int): awaitable<int> = choose(queued, value)

async fun main(): awaitable<int> {
    for (var i = 1; i <= 32; i += 1) {
        val queued = (i & 1) != 0
        if (await forward(queued, i) != i) return 1
        try { discard await forward(queued, -i); return 2 } catch (issue.expected) {}
        val shared = forward(queued, i + 1)
        if (await shared != i + 1 || await shared != i + 1) return 3
        if (started != i * 3 || released != i * 3) return 4
    }
    return 0
}
""")

    run("""
import std.concurrency.async
import std.io
import std.io.buffer
import std.memory
import std.memory.buffer

private async fun deferred(input: byte[]): awaitable<int> {
    await yield_now()
    return input.bytes[0] as int
}

private async fun relay(input: byte[]): awaitable<int> {
    val buffer = memory_buffer(8)
    await buffer.write_async(input)
    val dst = byte[](input.size())
    await buffer.read_exactly_async(dst)
    return dst.bytes[0] as int
}

private async fun captured(): awaitable<int> {
    var array = byte[](4)
    array.writable[0] = 17
    val alias = array
    val delayed = deferred(array)
    array = byte[](4)
    array.writable[0] = 1
    alias.writable[0] = 29
    if (await relay(alias) != 29 || await relay(array) != 1) return 4
    if (await delayed != 29 || await delayed != 29) return 5
    return 0
}

async fun main(): awaitable<int> {
    val src = byte[](4)
    val dst = byte[](4)
    val buffer = memory_buffer(4)
    for (var i = 1; i <= 80; i += 1) {
        buffer.clear()
        src.writable[0] = i as byte
        src.writable[3] = (i + 1) as byte
        await buffer.write_async(src)
        await buffer.read_exactly_async(dst)
        if (dst.bytes[0] != i as byte || dst.bytes[3] != (i + 1) as byte) return 1
        buffer.rewind()
        buffer.cursor = 1
        try { await buffer.read_exactly_async(dst); return 2 } catch (stream_error.truncated) {}
        if (buffer.cursor != 4 || dst.bytes[2] != (i + 1) as byte) return 3
        if (i % 10 == 0) await yield_now()
    }
    return await captured()
}
""")

    run(r"""
import std.concurrency.async

enum fault { expected }
var started = 0
var yielded = 0
var released = 0

class Option(val bias: int) {
    ~Option() { released += 1 }
}
class Result(val n: int) {
    ~Result() { released += 1 }
}

private async fun complete(n: int): awaitable<Result> {
    started += 1
    if (n < 0) throw fault.expected
    return Result(n)
}
private async fun delayed(n: int, limit: int?, option: Option?): awaitable<Result> {
    started += 1
    await yield_now()
    yielded += 1
    if (n < 0) throw fault.expected
    return Result(n + (limit ?: 0) + (option == null ? 0 : option!!.bias))
}
private fun request(n: int, limit: int? = null, option: Option? = null): awaitable<Result> {
    if (limit == null && option == null) return complete(n)
    return delayed(n, limit, option)
}
private async fun run(n: int): awaitable<int> {
    val local = await request(n)
    if (local.n != n || yielded != 0) return 1
    try { discard await request(-n); return 2 } catch (fault.expected) {}
    if (yielded != 0) return 3
    val timed = await request(n, 7)
    if (timed.n != n + 7 || yielded != 1) return 4
    val with_option = await request(n, null, Option(2))
    if (with_option.n != n + 2 || yielded != 2) return 5
    val shared = request(n)
    val first = await shared
    val again = await shared
    if (first.n != n || again.n != n || started != 5) return 6
    try { discard await request(-n, null, Option(0)); return 7 } catch (fault.expected) {}
    if (yielded != 3 || started != 6) return 8
    return 0
}
async fun main(): awaitable<int> {
    val status = await run(19)
    if (status != 0) return status
    if (released != 6) return 9
    return 0
}
""")
