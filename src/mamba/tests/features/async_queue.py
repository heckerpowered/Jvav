"""Bounded FIFO, competing tasks, cancellation and ownership on one event loop."""


def verify(run, reject):
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    try { discard async_queue<int>(0); return 1 } catch (async_error.invalid_capacity) {}
    val q = async_queue<int>(2)
    if (q.capacity != 2 || !q.empty() || q.full() || q.closed()) return 2
    val a = q.push_async(1)
    val b = q.push_async(2)
    val c = q.push_async(3)
    if (!a.done() || !b.done() || c.done() || !q.full() || q.size() != 2) return 3
    if (await q.pop_async() != 1) return 4
    val d = q.push_async(4)
    if (d.done()) return 5
    await c
    if (d.done() || await q.pop_async() != 2) return 6
    await d
    if (await q.pop_async() != 3 || await q.pop_async() != 4) return 7
    if (!q.empty()) return 8
    return 0
}
""")
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val a = receiver.pop_async()
    val b = receiver.pop_async()
    if (a.done() || b.done()) return 1
    val first = sender.push_async(10)
    val c = receiver.pop_async()
    val second = sender.push_async(20)
    val third = sender.push_async(30)
    if (c.done() || second.done() || third.done()) return 2
    await when_all(first, second, third)
    if (await c != 30 || await b != 20 || await a != 10) return 3
    if (!receiver.empty()) return 4
    return 0
}
""")
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    await sender.push_async(1)
    val a = sender.push_async(2)
    val b = sender.push_async(3)
    sender.close()
    sender.close()
    if (!receiver.closed() || receiver.empty()) return 1
    try { await b; return 2 } catch (async_error.closed) {}
    try { await a; return 3 } catch (async_error.closed) {}
    try { await sender.push_async(4); return 4 } catch (async_error.closed) {}
    if (await receiver.pop_async() != 1) return 5
    try { discard await receiver.pop_async(); return 6 } catch (async_error.closed) {}
    val other = async_queue<int>(1)
    val x = other.pop_async()
    val y = other.pop_async()
    val z = other.pop_async()
    await other.push_async(5)
    other.close()
    try { discard await z; return 7 } catch (async_error.closed) {}
    try { discard await y; return 8 } catch (async_error.closed) {}
    if (await x != 5) return 9
    return 0
}
""")
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val source = cancellation_source()
    val a = receiver.pop_async()
    val b = receiver.pop_async(source.token)
    val c = receiver.pop_async()
    source.cancel()
    try { discard await b; return 1 } catch (async_error.cancelled) {}
    if (a.done() || c.done()) return 2
    try { await sender.push_async(7, source.token); return 3 } catch (async_error.cancelled) {}
    await sender.push_async(8)
    await sender.push_async(9)
    if (await a != 8 || await c != 9) return 4
    await sender.push_async(10)
    try { discard await receiver.pop_async(source.token); return 5 } catch (async_error.cancelled) {}
    if (await receiver.pop_async() != 10) return 6
    return 0
}
""")
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val producer = cancellation_source()
    await sender.push_async(1)
    val a = sender.push_async(2, producer.token)
    val b = sender.push_async(3)
    if (await receiver.pop_async() != 1) return 1
    producer.cancel()
    try { await a; return 2 } catch (async_error.cancelled) {}
    await b
    if (await receiver.pop_async() != 3) return 3
    val consumer = cancellation_source()
    val x = receiver.pop_async(consumer.token)
    val y = receiver.pop_async()
    await sender.push_async(4)
    consumer.cancel()
    try { discard await x; return 4 } catch (async_error.cancelled) {}
    if (await y != 4) return 5
    await sender.push_async(5)
    val z = sender.push_async(6)
    if (await receiver.pop_async() != 5) return 6
    sender.close()
    try { await z; return 7 } catch (async_error.closed) {}
    if (!receiver.empty()) return 8
    return 0
}
""")
    run("""
import std.concurrency.async

var drops = 0
class Item {
    val id: int
    ~Item() { drops += 1 }
}
async fun transfer(): awaitable<int> {
    val (sender, receiver) = async_queue<Item>(1)
    val source = cancellation_source()
    await sender.push_async(Item(1))
    val cancelled = sender.push_async(Item(2), source.token)
    val next = sender.push_async(Item(3))
    if (drops != 0) return 1
    source.cancel()
    try { await cancelled; return 2 } catch (async_error.cancelled) {}
    val read = receiver.pop_async()
    val item = await read
    if (item.id != 1 || read.result() != item) return 3
    await next
    val rejected = sender.push_async(Item(4))
    sender.close()
    try { await rejected; return 4 } catch (async_error.closed) {}
    return 0
}
async fun main(): awaitable<int> {
    val status = await transfer()
    if (status != 0) return status
    if (drops != 4) return 5
    return 0
}
""")
    run("""
import std.concurrency.async

async fun produce(sender: async_sender<int>, first: int) {
    for (var i = 0; i < 16; i += 1) await sender.push_async(first + i)
}
async fun consume(receiver: async_receiver<int>): awaitable<int> {
    var sum = 0
    for (var i = 0; i < 16; i += 1) sum += await receiver.pop_async()
    return sum
}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(2)
    val left = produce(sender, 1)
    val right = produce(sender, 17)
    val a = consume(receiver)
    val b = consume(receiver)
    await when_all(left, right)
    val x = await a
    val y = await b
    if (x + y != 528 || !receiver.empty()) return 1
    return 0
}
""")
    run("""
import std.concurrency.async
import std.io

async fun produce(sender: async_sender<int>) {
    await sender.push_async(10)
    await sender.push_async(20)  // Wait for the consumer to make room.
}

async fun main() {
    val (sender, receiver) = async_queue<int>(1)
    val producer = produce(move sender)
    for await (item in receiver) println(item)
    await producer
}
""", output="10\n20\n")
    run("""
import std.concurrency.async

fun filled(): async_receiver<int> {
    val [receiver, sender] = async_queue<int>(2)
    sender.push_async(10).result()
    sender.push_async(20).result()
    return receiver
}
async fun main(): awaitable<int> {
    val receiver = filled()
    if (!receiver.closed() || receiver.size() != 2 || receiver.capacity != 2) return 1
    if (await receiver.pop_async() != 10 || await receiver.pop_async() != 20) return 2
    try { discard await receiver.pop_async(); return 3 } catch (async_error.closed) {}
    val (sender, _) = async_queue<int>(1)
    if (!sender.closed()) return 4
    try { await sender.push_async(1); return 5 } catch (async_error.closed) {}
    val [receiver: only] = async_queue<int>(1)
    if (!only.closed()) return 6
    return 0
}
""")
    run("""
import std.concurrency.async

fun release<T>(move endpoint: T) {}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val copy = sender
    release(move sender)
    if (receiver.closed()) return 1
    val a = receiver.pop_async()
    val b = receiver.pop_async()
    val c = receiver.pop_async()
    await copy.push_async(10)
    release(move copy)
    if (!receiver.closed()) return 2
    try { discard await c; return 3 } catch (async_error.closed) {}
    try { discard await b; return 4 } catch (async_error.closed) {}
    if (await a != 10) return 5
    return 0
}
""")
    run("""
import std.concurrency.async

var drops = 0
class Item(val id: int) { ~Item() { drops += 1 } }
fun release<T>(move endpoint: T) {}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<Item>(1)
    val copy = receiver
    release(move receiver)
    if (sender.closed()) return 1
    await sender.push_async(Item(1))
    val a = sender.push_async(Item(2))
    val b = sender.push_async(Item(3))
    if (a.done() || b.done() || drops != 0) return 2
    release(move copy)
    if (!sender.closed() || sender.size() != 0 || drops != 1) return 3
    try { await b; return 4 } catch (async_error.closed) {}
    try { await a; return 5 } catch (async_error.closed) {}
    try { await sender.push_async(Item(4)); return 6 } catch (async_error.closed) {}
    if (drops != 4) return 7
    return 0
}
""")
    run("""
import std.concurrency.async

fun release<T>(move endpoint: T) {}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    await sender.push_async(1)
    val write = sender.push_async(2)
    release(move sender)
    if (!receiver.closed()) return 1
    try { await write; return 2 } catch (async_error.closed) {}
    if (await receiver.pop_async() != 1 || !receiver.empty()) return 3

    val [sender: out, receiver: input] = async_queue<int>(1)
    val read = input.pop_async()
    await out.push_async(3)
    release(move input)
    if (!out.closed() || out.size() != 0) return 4
    try { discard await read; return 5 } catch (async_error.closed) {}
    return 0
}
""")
    run("""
import std.concurrency.async

enum failure { expected }
async fun fail(sender: async_sender<int>) {
    await yield_now()
    throw failure.expected
}
async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val producer = fail(move sender)
    val source = cancellation_source()
    val first = receiver.pop_async(source.token)
    val last = receiver.pop_async()
    source.cancel()
    try { discard await first; return 1 } catch (async_error.cancelled) {}
    try { discard await last; return 2 } catch (async_error.closed) {}
    try { await producer; return 3 } catch (failure.expected) {}
    return 0
}
""")
    run("""
import std.concurrency.async

async fun main(): awaitable<int> {
    val (sender, receiver) = async_queue<int>(1)
    val cursor = receiver.async_iterator()
    for (var i = 0; i < 32; i += 1) {
        val prior = receiver.pop_async()
        if (prior.done()) return 1
        await sender.push_async(4 * i)
        val later = cursor.has_next_async()
        await sender.push_async(4 * i + 1)
        if (await prior != 4 * i || !await later || cursor.next() != 4 * i + 1) return 2
        await sender.push_async(4 * i + 2)
        val waiting = sender.push_async(4 * i + 3)
        if (waiting.done()) return 3
        if (await receiver.pop_async() != 4 * i + 2) return 4
        await waiting
        if (!await cursor.has_next_async() || cursor.next() != 4 * i + 3) return 5
    }
    sender.close()
    if (await cursor.has_next_async()) return 6
    return 0
}
""")
    run("""
import std.concurrency.async
import std.runtime

var drops = 0
class Ticket(val code: int) {
    ~Ticket() { drops += 1 }
}

async fun check() {
    val (sender, receiver) = async_queue<Ticket>(1)
    await sender.push_async(Ticket(1))
    val blocked = sender.push_async(Ticket(2))
    val shared = receiver.pop_async()
    await blocked
    val one = await shared
    val two = await receiver.pop_async()
    if (one.code != 1 || two.code != 2 || (await shared).code != 1) fastfail()
    if (drops != 0) fastfail()
}

async fun main(): awaitable<int> {
    await check()
    if (drops != 2) return 1
    val (sender, receiver) = async_queue<string>(1)
    var name = "hello"
    await sender.push_async(name + "1")
    val blocked = sender.push_async(name + "2")
    name = ""
    if (await receiver.pop_async() != "hello1") return 2
    await blocked
    if (await receiver.pop_async() != "hello2") return 3
    return 0
}
""")
    run("""
import std.concurrency.async

var drops = 0
class Box(val n: int) {
    ~Box() { drops += 1 }
}
struct Record(val value: Box)

async fun pass_records(): awaitable<int> {
    val (sender, receiver) = async_queue<Record>(1)
    await sender.push_async(Record(Box(17)))
    val pending = sender.push_async(Record(Box(18)))
    if (pending.done()) return 1
    val got = receiver.pop_async()
    await pending
    val one = await got
    val two = await receiver.pop_async()
    if (one.value.n != 17 || two.value.n != 18 || (await got).value.n != 17) return 2
    return 0
}

async fun main(): awaitable<int> {
    if (await pass_records() != 0 || drops != 2) return 3
    val (sender, receiver) = async_queue<byte[]>(1)
    await sender.push_async(byte[](1))
    val pending = sender.push_async(byte[](2))
    if ((await receiver.pop_async()).length != 1) return 4
    await pending
    if ((await receiver.pop_async()).length != 2) return 5
    return 0
}
""")
    reject("import std.concurrency.async\nfun bad(s: async_sender<int>) { discard s.pop_async() }", "pop_async")
    reject("import std.concurrency.async\nfun bad(r: async_receiver<int>) { discard r.push_async(1) }", "push_async")
