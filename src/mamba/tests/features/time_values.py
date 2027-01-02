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

    run("""
import std.time

private fun durations(seed: int): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 512; i += 1) {
        val k = (seed + i * 59) & 65535
        val delta = (k % 52).weeks + (k % 6).days + (k % 23).hours + (k % 60).minutes
        total += delta.nanoseconds as uint64
    }
    return total
}

private fun large_units(seed: int): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 512; i += 1) {
        val k = (seed + i * 59) & 65535
        total += ((k % 8191) as uint64) * 4096000000 + ((k % 10) as uint64) * 1000000
    }
    return total
}

private fun observed_totals(seed: int): uint64 {
    var total: uint64 = 0
    var observed: uint64 = 0
    for (var i = 0; i < 512; i += 1) {
        val k = (seed + i * 59) & 65535
        total += ((k % 24) as uint64) * 60000000 + ((k % 37) as uint64) * 1000000
        observed += total
    }
    return observed
}

fun main(): int {
    if (durations(30719) != 8021178720000000000) return 1
    // The scaled-down total alone is larger than a 32-bit accumulator.
    if (large_units(30719) != 8469555464000000) return 2
    if (observed_totals(30719) != 93345739000000) return 3
    return 0
}
""")

    run(r"""
import std.concurrency.async
import std.time

enum issue { expected }
var starts = 0

async fun ready(x: int): awaitable<int> {
    starts += 1
    if (x < 0) throw issue.expected
    return x
}

async fun pending(x: int): awaitable<int> {
    starts += 1
    await yield_now()
    return x + 1
}

fun choose(limit: int, x: int): awaitable<int> {
    if (limit <= 0) return ready(x)
    return pending(x)
}

fun forward(ms: int, x: int): awaitable<int> = choose(ms * 1000, x)

async fun immediate(): awaitable<int> {
    await sleep(0)
    await sleep(-1)
    await sleep(0.nanoseconds)
    return await forward(0, 21)
}

async fun main(): awaitable<int> {
    val a = immediate()
    if (!a.done() || a.result() != 21 || starts != 1) return 1
    val b = sleep(0)
    await b
    await b
    if (!b.done()) return 2
    if (await forward(1, 2) != 3 || starts != 2) return 3
    try { discard await forward(-1, -1); return 4 } catch (issue.expected) {}
    if (starts != 3) return 5
    for (var i = -2; i <= 2; i += 1) {
        val x = await forward(i, 4)
        if (x != (if (i <= 0) 4 else 5)) return 6
    }
    if (starts != 8) return 7
    val stop = cancellation_source()
    stop.cancel()
    try { await sleep(0, stop.token); return 8 } catch (async_error.cancelled) {}
    await sleep(1)
    return 0
}
""")

    run(r"""
import std.io
import std.time

fun verify(ns: int64, expected: string): bool {
    val value = nanoseconds(ns)
    val text = format(value)
    val output = string_buffer()
    return output.print(value) && text == expected && output.take() == text && format("", value) == text
}

fun main(): int {
    if (!verify(0, "0ns") || !verify(-999, "-999ns") || !verify(999, "999ns")) return 1
    if (!verify(-1000, "-1µs") || !verify(1001, "1.001µs") || !verify(999999, "999.999µs")) return 2
    if (!verify(-1000000, "-1ms") || !verify(1020300, "1.0203ms") || !verify(999999999, "999.999999ms")) return 3
    if (!verify(-1000000000, "-1s") || !verify(1010000000, "1.01s") || !verify(1000000001, "1.000000001s")) return 4
    if (!verify(int64.max_value, "9223372036.854775807s") || !verify(int64.min_value, "-9223372036.854775808s")) return 5
    if (!verify(9223372036000000000, "9223372036s") || !verify(-9223372036000000000, "-9223372036s")) return 7
    if (format("t=", 345.seconds, "/", (-72).seconds) != "t=345s/-72s") return 8
    // A single duration and the generic multi-value path must agree.
    var word: uint64 = 0xd1762484
    for (var i = 0; i < 8192; i += 1) {
        word = word * 6364136223846793005 + 1
        val scale = i % 3 == 0 ? 0 : i % 3 == 1 ? 32 : 47
        val ns = (word as int64) >> scale
        val item = nanoseconds(ns)
        if (format(item) != format("", item) || !verify(ns, format(item))) return 6
    }
    return 0
}
""")

    run(r"""
import std.time

fun rising(seed: int): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 512; i += 1) {
        val value = (i * 997 + seed) & 65535
        val delta = value.seconds + i.milliseconds - 10.microseconds
        total += delta.nanoseconds as uint64
    }
    return total
}

fun falling(seed: int): uint64 {
    var total: uint64 = 0
    for (var i = 0; i < 513; i += 1) {
        val value = (i * 997 + seed) & 65535
        total += value as uint64 * 100000000000000003 + 13 - i as uint64 * 100000000000000011
    }
    return total
}

fun main(): int {
    for (var seed = 0; seed < 65536; seed += 127) {
        var a: uint64 = 0
        var b: uint64 = 0
        var step: uint64 = 0
        // Work backwards, summing the values and offsets separately.
        for (var i = 512; i >= 0; i -= 1) {
            val value = ((i * 997 + seed) & 65535) as uint64
            b += value
            step += i as uint64
            if (i < 512) a += value
        }
        if (rising(seed) != a * 1000000000 + (step - 512) * 1000000 - 512 * 10000) return 1
        if (falling(seed) != b * 100000000000000003 + 513 * 13 - step * 100000000000000011) return 2
    }
    return 0
}
""")

    run(r"""
import std.time
import std.text

enum failed_stage { early, late }

class sample {
    var value: int = 7
}

fun make_sample(mode: int): sample {
    if (mode < 0) throw failed_stage.early
    val x = sample()
    x.value = mode + 9
    if (mode == 0) throw failed_stage.late
    return x
}

fun observe(mode: int): int {
    try {
        val x = make_sample(mode)
        val y = x
        y.value += 3
        return x.value
    } catch (failed_stage.early) {
        return -1
    } catch (failed_stage.late) {
        return -2
    }
}


class record_value(val key: string, val data: string)

fun make_record(key: string, data: string, mode: int): record_value {
    if (mode < 0) throw failed_stage.early
    if (mode == 0) throw failed_stage.late
    return record_value(key, data)
}

fun check_records(mode: int, key: string, data: string): bool {
    try {
        val x = make_record(key, data, mode)
        val y = make_record(data, key, mode)
        return mode > 0 && x.key == y.data && x.data == y.key && x.data == data && x.key == key
    } catch (failed_stage.early) {
        return mode < 0
    } catch (failed_stage.late) {
        return mode == 0
    }
}

fun main(): int {
    for (var i = 0; i < 24; i += 1) {
        if (!check_records(i - 1, "left".repeat((i + 1) as usize), "right".repeat((i + 2) as usize))) return 8
        val first = stopwatch.start_new()
        if (!first.is_running || first.elapsed < nanoseconds(0)) return 1
        val other = first
        other.stop()
        if (first.is_running) return 2
        val frozen = other.elapsed
        first.stop()
        if (first.elapsed != frozen) return 3
        other.reset()
        if (first.elapsed != nanoseconds(0)) return 4
        first.restart()
        if (!other.is_running || first.elapsed < nanoseconds(0)) return 5
        if (observe(-1) != -1 || observe(0) != -2 || observe(i + 1) != i + 13) return 6
        val x = make_sample(i + 2)
        val y = make_sample(i + 3)
        if (x == y || x.value != i + 11 || y.value != i + 12) return 7
    }
    return 0
}
""")
