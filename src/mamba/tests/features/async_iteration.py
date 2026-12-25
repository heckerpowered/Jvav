"""Asynchronous iteration, loop values and queue lifetime on the native event loop."""


def verify(run, reject):
    run("""
import std.concurrency.async

async fun produce(sender: async_sender<int>) {
    await yield_now()
    for (i in 1..4) await sender.push_async(i)
}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val producer = produce(move sender)
    var seen = 0
    for await (item in receiver) {
        if (item == 2) continue
        seen = seen * 10 + item
        await yield_now()
    }
    await producer
    if (seen != 134 || !receiver.closed() || !receiver.empty()) return 1
    val missing = for await (item in receiver) { break item }
    if (missing.has_value) return 2
    return 0
}
""")
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(3)
    for (i in 1..3) await sender.push_async(i)
    val found: int? = for await (value in receiver) {
        if (value == 2) break value
    }
    if ((found ?: 0) != 2 || receiver.size() != 1) return 1
    val cursor = receiver.async_iterator()
    if (!await cursor.has_next_async() || !await cursor.has_next_async()) return 2
    if (cursor.next() != 3 || !receiver.empty()) return 3
    sender.close()
    if (await cursor.has_next_async()) return 4
    return 0
}
""")
    run("""
import std.concurrency.async
import std.collections

async fun later(n: int): awaitable<int> {
    await yield_now()
    return n
}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<awaitable<int>>(1)
    await sender.push_async(later(40))
    val x = await for await (task in receiver) { break task }!!
    sender.close()
    val missing = await (for await (task in receiver) { break task } ?: later(7))
    if (missing != 7) return 1
    val tasks = vector<awaitable<int>>()
    tasks.push_back(later(2))
    val y = await for (task in tasks) { break task }!!
    return x + y
}
""", status=42)
    traversal = """
import std.concurrency.async

struct Point(val x: int, val y: int)
struct Entry(val index: int, val point: Point)
var starts = 0
var checks = 0
async fun check(n: int): awaitable<bool> {
    checks += 1
    await yield_now()
    return n < 3
}
class Cursor : async_iterator<Entry> {
    private var index = 0
    fun has_next_async(): awaitable<bool> = check(this.index)
    fun next(): Entry {
        this.index += 1
        return Entry(this.index, Point(this.index * 2, 4))
    }
}
class Entries : async_iterable<Entry> {
    fun async_iterator(): Cursor = Cursor()
}
fun entries(): Entries {
    starts += 1
    return Entries()
}
"""
    run(traversal + """
async fun main(): awaitable<int> {
    val result = for await ((n, [x]) in entries()) {
        if (n == 2) break x
    }
    if ((result ?: 0) != 4 || starts != 1 || checks != 2) return 1
    var sum = 0
    for await ([point: (a, b)] in entries()) sum += a + b
    if (sum != 24 || starts != 2 || checks != 6) return 2
    return 0
}
""")
    run("""
import std.concurrency.async

enum failure { expected }
async fun fail(): awaitable<bool> {
    await yield_now()
    throw failure.expected
}
class Stream {
    fun async_iterator(): Stream = this
    fun has_next_async(): awaitable<bool> = fail()
    fun next(): int = 42
}
async fun main(): awaitable<int> {
    try {
        for await (n in Stream()) return n
        return 1
    } catch (failure.expected) {}
    val (sender, receiver) = async_queue<int>(1)
    await sender.push_async(1)
    try {
        for await (item in receiver) throw async_error.closed
        return 2
    } catch (async_error.closed) {}
    return 0
}
""")
    run("""
import std.concurrency.async

struct Point(val x: int, val y: int)
async fun produce(sender: async_sender<Point>) {
    await sender.push_async(Point(1, 2))
    await sender.push_async(Point(20, 22))
}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<Point>(1)
    val producer = produce(move sender)
    var sum = 0
    for await ((x, y) in receiver) sum += x + y
    await producer
    return sum
}
""", status=45)
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val a = receiver.async_iterator()
    val b = receiver.async_iterator()
    val first = a.has_next_async()
    val second = receiver.pop_async()
    val third = b.has_next_async()
    await sender.push_async(1)
    await sender.push_async(2)
    await sender.push_async(3)
    sender.close()
    if (!await third || !await first || await second != 2) return 1
    if (b.next() != 3 || a.next() != 1) return 2
    if (await a.has_next_async() || await b.has_next_async()) return 3
    return 0
}
""")
    run("""
import std.concurrency.async

var drops = 0
class Item(val n: int) { ~Item() { drops += 1 } }
async fun take_one(receiver: async_receiver<Item>): awaitable<int> {
    val value = for await (item in receiver) { break item.n }
    return value ?: 0
}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<Item>(2)
    await sender.push_async(Item(7))
    await sender.push_async(Item(8))
    if (await take_one(move receiver) != 7) return 1
    if (!sender.closed() || drops != 2) return 2
    return 0
}
""")
    reject("""
import std.concurrency.async
class NotAsync {
    fun async_iterator(): NotAsync = this
    fun has_next_async(): bool = false
    fun next(): int = 0
}
async fun bad() { for await (item in NotAsync()) {} }
""", "await requires")
    reject(traversal + "fun bad() { for await (item in entries()) {} }", "await requires an async function")
    reject(traversal + "async fun bad() { for (item in entries()) {} }", "iterator")
    reject("import std.concurrency.async\nasync fun bad() { for await (i in 0..<3) {} }", "for await requires")
    reject("import std.concurrency.async\nasync fun bad() { for await (var i = 0; i < 3; i += 1) {} }", "for await requires")
    reject("""
import std.concurrency.async
async fun bad(receiver: async_receiver<awaitable<int>>) {
    discard await for await (task in receiver) { break task }
}
""", "await requires")
