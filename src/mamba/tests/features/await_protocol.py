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
