"""Clock domains, decimal rendering and timers requiring the native event loop."""


def verify(run, reject):
    run("""
import std.time
fun main(): int {
    if (1.seconds != 1000.milliseconds) return 1
    val now = instant.now()
    if (now != now) return 2
    if (timestamp.from_unix_seconds(1) != timestamp.from_unix_seconds(1)) return 3
    return 0
}
""")
    run("""
import std.time
import std.io
import std.concurrency.async

async fun main(): awaitable<int> {
    val watch = stopwatch.start_new()
    val deadline = instant.now() + milliseconds(2)
    await sleep(milliseconds(2))
    if (!deadline.expired() || deadline.remaining() != nanoseconds(0)) return 1
    val start = instant.now()
    await sleep(microseconds(500))
    if (start.elapsed() < microseconds(500)) return 2
    watch.stop()
    val frozen = watch.elapsed
    await sleep(1)
    if (watch.elapsed != frozen || frozen < microseconds(2500)) return 3
    println(nanoseconds(int64.min_value))
    println(timestamp.from_unix_seconds(951782400))
    return 0
}
""", output="-9223372036.854775808s\n2000-02-29T00:00:00Z\n")
    reject("import std.time\nfun invalid(a: instant, b: timestamp): duration = a - b", "cannot be applied")
    reject("import std.time\nfun invalid(a: timestamp): timestamp = a + a", "cannot be applied")
    reject("import std.time\nfun invalid(): timestamp = timestamp(0, -1)", "private")
