"""Single-arm iteration, anonymous bindings and short-circuit evaluation."""


def verify(run, reject):
    run("""
var calls = 0
fun upper(): int {
    calls += 1
    return 4
}
fun main(): int {
    var sum = 0
    for match (0, 2..upper() if it > 0 in 0..5) {
        if (it == 3) continue
        sum += it
    }
    if (sum != 6 || calls != 4) return 1
    val target = 6
    val found = for match (target in 1..10) break it
    if ((found ?: 0) != 6) return 2
    for match (else in 0..<4) sum += it
    return sum - 12
}
""")
    run("""
import std.collections
enum event { stop, data(int), shift(x: int, y: int) }
fun main(): int {
    val events = vector<event>()
    events.push_back(event.stop)
    events.push_back(event.data(18))
    events.push_back(event.shift(3, 4))
    val it = 6
    var sum = 0
    for match (event.data if it > 10 in events) {
        for match (val event.shift(x, _) if x == 3 in events) sum += it
    }
    for match (val event.data(n) in events) sum += it + n
    for match (val event.shift(x, _) if x == 3 in events) sum += x
    for match (it in 0..7) sum += it
    return sum - 51
}
""")
    run("""
import std.collections
struct point(val x: int, val y: int)
fun main(): int {
    val points = vector<point>()
    points.push_back(point(6, 7))
    points.push_back(point(0, 1))
    var sum = 0
    for match (val [x, y: height] if x > 0 in points) sum += x * height
    return sum - 42
}
""")
    reject("fun f() { for match (1 in 0..5) it = 3 }")
    reject("fun f() { for match (1 if it in 0..5) {} }", "match guard")
    reject("fun f() { for match (1 in 0..it) {} }", "undeclared identifier 'it'")
    reject("fun f(): int { for match (0 in 0..5) {}; return it }", "undeclared identifier 'it'")
    reject("""
import std.collections
enum event { stop, data(int) }
fun f(events: vector<event>): int {
    for match (val event.data(n) in events) return it
    return 0
}
""", "undeclared identifier 'it'")
    run("""
import std.concurrency.async
enum event { stop, data(int) }
async fun stream(): async_generator<event> {
    yield event.stop
    yield event.data(0)
    await yield_now()
    yield event.data(42)
}
async fun main(): awaitable<int> {
    val n = for await match (event.data if it > 0 in stream()) break it
    if ((n ?: 0) != 42) return 1
    var sum = 0
    for await match (val event.data(x) if x > 0 in stream()) {
        await yield_now()
        sum += x
    }
    return sum - 42
}
""")
    run("""
struct pair(val x: int, val y: int)
fun sum(limit: int): int {
    var total = 0
    for constexpr match (1, 3..6 if it <= limit in 0..<8) {
        if constexpr (it == 5) continue
        total += it
    }
    for constexpr match (1 in 2..<2) missing()
    return total
}
fun main(): int {
    val p = pair(20, 22)
    var total = 0
    for constexpr match (else in typeof(p).fields) total += it.get(p)
    if (total != 42 || sum(6) != 14 || sum(4) != 8) return 1
    return 0
}
""")
    reject("fun f(n: int) { for constexpr match (1 in 0..<n) {} }", "for constexpr requires")
    reject("fun f() { for await match (1 in 0..3) {} }", "for await requires")
