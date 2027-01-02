"""Record results share storage with a completion and outlive its producer."""


def verify(run, reject):
    run("""
import std.concurrency.async
import std.concurrency.coroutine
import std.io
alignas(32) struct Wide { var x: int64 var y: int64 var z: int64 }
async fun ready(): awaitable<Wide> {
    await yield_now()
    return Wide(11, 22, 33)
}
fun manual(): coroutine<Wide> {
    yield
    return Wide(44, 55, 66)
}
fun rows(): generator<Wide> {
    yield Wide(1, 2, 3)
    yield Wide(4, 5, 6)
}
async fun pages(): async_generator<Wide> {
    await yield_now()
    yield await ready()
}
async fun main(): awaitable<int> {
    constexpr { assert(sizeof(Wide) == 32 && alignof(Wide) == 32 && typeof(async_io_result).is_struct) }
    val task = ready()
    val a = await task
    val b = await task
    if (a.x != 11 || b.y != 22 || task.result().z != 33) return 2
    val job = manual()
    job.resume()
    job.resume()
    if (job.result().x != 44 || job.result().z != 66) return 3
    var total: int64 = 0
    for (item in rows()) total += item.z
    for await (item in pages()) total += item.z
    if (total != 42) return 4
    return 0
}
""")
    run("""
import std.concurrency.async
import std.concurrency.coroutine
var copies = 0
var drops = 0
struct Item(val n: int) {
    Item(view other: Item) { n = other.n; copies += 1 }
    ~Item() { drops += 1 }
}
async fun make(): awaitable<Item> {
    await yield_now()
    return Item(7)
}
fun manual(): coroutine<Item> {
    yield
    return Item(9)
}
async fun observe(): awaitable<int> {
    val task = make()
    val a = await task
    val b = task.result()
    val c = await task
    if (a.n + b.n + c.n != 21 || copies != 3 || drops != 0) return 1
    val job = manual()
    job.resume()
    job.resume()
    val d = job.result()
    val e = job.result()
    job.close()
    job.close()
    if (d.n + e.n != 18 || copies != 5 || drops != 1) return 2
    return 0
}
async fun main(): awaitable<int> {
    val early = manual()
    early.resume()
    early.close()
    if (drops != 0) return 3
    val code = await observe()
    if (code != 0) return code
    if (drops != 7) return 4
    return 0
}
""")
    run("""
import std.concurrency.async
import std.concurrency.coroutine
var drops = 0
struct Unique(val id: int) {
    Unique(view other: Unique) = delete
    ~Unique() { drops += 1 }
}
fun items(): generator<Unique> {
    yield Unique(10)
    yield Unique(20)
}
async fun more(): async_generator<Unique> {
    await yield_now()
    yield Unique(30)
    yield Unique(40)
}
fun consume(): int {
    val cursor = items().iterator()
    if (!cursor.has_next() || !cursor.has_next()) return 1
    val a = cursor.next()
    if (a.id != 10 || drops != 0 || !cursor.has_next()) return 2
    cursor.close()
    cursor.close()
    if (drops != 1) return 3
    return 0
}
fun abandon(): awaitable<bool> = more().async_iterator().has_next_async()
async fun main(): awaitable<int> {
    val code = consume()
    if (code != 0) return code
    if (drops != 2 || !await abandon() || drops != 3) return 4
    for await (item in more()) {
        if (item.id != 30) return 5
        break
    }
    if (drops != 4) return 6
    return 0
}
""")
    run("""
import std.concurrency.async
import std.concurrency.coroutine
enum Failure { produce, copy }
var fail_copy = true
var drops = 0
struct Item(val n: int) {
    Item(view other: Item) {
        n = other.n
        if (fail_copy) throw Failure.copy
    }
    ~Item() { drops += 1 }
}
async fun make(fail: bool): awaitable<Item> {
    await yield_now()
    if (fail) throw Failure.produce
    return Item(42)
}
fun manual(): coroutine<Item> {
    yield
    throw Failure.produce
}
fun rows(): generator<Item> { yield Item(1); throw Failure.produce }
async fun pages(): async_generator<Item> { yield Item(2); await yield_now(); throw Failure.produce }
async fun observe(): awaitable<int> {
    val task = make(true)
    try { discard await task; return 1 } catch (Failure.produce) {}
    try { discard task.result(); return 2 } catch (Failure.produce) {}
    val job = manual()
    job.resume()
    try { job.resume(); return 3 } catch (Failure.produce) {}
    try { discard job.result(); return 4 } catch (Failure.produce) {}
    job.close()
    val ready = make(false)
    try { discard await ready; return 5 } catch (Failure.copy) {}
    try { discard ready.result(); return 6 } catch (Failure.copy) {}
    if (drops != 0) return 7
    fail_copy = false
    val value = await ready
    if (value.n != 42) return 8
    return 0
}
async fun main(): awaitable<int> {
    val code = await observe()
    if (code != 0) return code
    if (drops != 2) return 9
    val cursor = rows().iterator()
    discard cursor.next()
    try { discard cursor.next(); return 10 } catch (Failure.produce) {}
    try { for await (item in pages()) { if (item.n != 2) return 11 }; return 12 } catch (Failure.produce) {}
    if (drops != 4) return 13
    return 0
}
""")
    run("""
import std.concurrency.async
import std.concurrency.coroutine
struct Row(val label: string, val number: int)
async fun make(n: int): awaitable<Row> = Row("hello" + "!", n)
fun repeated(): generator<Row> {
    val a = Row("a" + "b", 17)
    yield a
    yield a
}
async fun main(): awaitable<int> {
    val task = make(42)
    val values = await when_all(task, task)
    if (values[0].number != 42 || values[1].label != "hello!") return 1
    val cursor = repeated().iterator()
    val a = cursor.next()
    val b = cursor.next()
    cursor.close()
    if (a.label != "ab" || b.label != "ab") return 2
    val (sender, receiver) = async_queue<Row>(1)
    val pending = receiver.pop_async()
    await sender.push_async(a)
    val row = await pending
    if (row.label != "ab" || pending.result().number != 17) return 3
    return 0
}
""")
    reject("""
import std.concurrency.async
struct Unique(val n: int) { Unique(view other: Unique) = delete }
async fun bad(): awaitable<Unique> = Unique(1)
""", "cannot be copied")
    reject("""
import std.concurrency.coroutine
struct Unique(val n: int) { Unique(view other: Unique) = delete }
fun bad(): coroutine<Unique> { yield; return Unique(1) }
""", "cannot be copied")
    reject("""
import std.concurrency.async
struct Fixed(val n: int) { Fixed(move other: Fixed) = delete }
async fun bad(): async_generator<Fixed> { yield Fixed(1) }
""", "cannot be moved")
    reject("""
import std.concurrency.coroutine
struct Borrow(ref n: int)
fun bad(): generator<Borrow> { val x = 1; yield Borrow(ref x) }
""", "non-owning reference")
    run("""
import std.concurrency.async
import std.concurrency.coroutine
alignas(64) struct Block { var n: int }
var copies = 0
var moves = 0
var misaligned = false
struct Record(val data: Block) {
    Record(view other: Record) {
        unsafe { if (&other as uintptr % 64 != 0) misaligned = true }
        data = other.data
        copies += 1
    }
    Record(move other: Record) {
        unsafe { if (&other as uintptr % 64 != 0) misaligned = true }
        data = other.data
        moves += 1
    }
}
async fun task(): awaitable<Record> = Record(Block(10))
fun job(): coroutine<Record> { yield; return Record(Block(11)) }
fun items(): generator<Record> { yield Record(Block(12)) }
async fun more(): async_generator<Record> { await yield_now(); yield Record(Block(9)) }
async fun main(): awaitable<int> {
    val a = await task()
    val work = job()
    work.resume()
    work.resume()
    val b = work.result()
    val c = items().iterator().next()
    val cursor = more().async_iterator()
    if (!await cursor.has_next_async()) return 1
    val d = cursor.next()
    if (a.data.n + b.data.n + c.data.n + d.data.n != 42) return 2
    if (copies != 2 || moves != 2 || misaligned) return 3
    return 0
}
""")
    reject("""
import std.concurrency.async
struct Secret(val n: int) { private Secret(view other: Secret) = default }
async fun make(): awaitable<Secret> = Secret(7)
async fun read() { discard await make() }
""", "private")
    reject("""
import std.concurrency.coroutine
struct Secret(val n: int) { private Secret(move other: Secret) = default }
fun entries(): generator<Secret> { yield Secret(7) }
fun read() { discard entries().iterator().next() }
""", "private")
    run("""
import std.concurrency.coroutine
enum Failure { copy }
var drops = 0
var early = false
var fail = false
var active: coroutine<Item>? = null
struct Item(val n: int) {
    Item(view other: Item) {
        val before = drops
        active!!.close()
        if (drops != before) early = true
        n = other.n
        if (fail) throw Failure.copy
    }
    ~Item() { drops += 1 }
}
fun job(): coroutine<Item> {
    val item = Item(42)
    yield
    return item
}
fun copy(): int {
    val source = job()
    active = source
    source.resume()
    source.resume()
    val value = source.result()
    if (early || !source.done() || value.n != 42) return 1
    return 0
}
fun main(): int {
    val early_exit = job()
    early_exit.resume()
    early_exit.close()
    if (drops != 1) return 1
    if (copy() != 0 || drops != 3) return 2
    fail = true
    try { discard copy(); return 3 } catch (Failure.copy) {}
    active = null
    if (early || drops != 4) return 4
    return 0
}
""")
    run("""
import std.concurrency.async
enum Failure { bad }
var drops = 0
var calls = 0
alignas(32) struct ReadyWide { var a: int64 var b: int64 var c: int64 }
async fun wide(): awaitable<ReadyWide> = ReadyWide(12, 13, 14)
struct Answer(val x: int, val y: int64, val z: int64) {
    Answer(view other: Answer) { x = other.x; y = other.y; z = other.z }
    ~Answer() { drops += 1 }
}
async fun make(n: int): awaitable<Answer> {
    calls += 1
    if (n < 0) throw Failure.bad
    return Answer(n, 12, 13)
}
async fun text(n: string): awaitable<string> = n + "!"
async fun notify(fail: bool): awaitable<void> {
    calls += 1
    if (fail) throw Failure.bad
}
async fun large(x: int): awaitable<int> {
    var data: int[2048] = {}
    data[2047] = x
    return data[2047] + data[0]
}
async fun read_twice(): awaitable<int> {
    val first = make(7)
    val alias = first
    if (calls != 1 || !alias.done()) return 1
    val a = await alias
    await yield_now()
    val b = first.result()
    if (a.x != 7 || b.y != 12 || a.z != b.z || drops != 0) return 2
    val failed = make(-1)
    if (!failed.done() || calls != 2) return 3
    try { discard await failed; return 4 } catch (Failure.bad) {}
    try { discard failed.result(); return 5 } catch (Failure.bad) {}
    return 0
}
async fun main(): awaitable<int> {
    val rc = await read_twice()
    if (rc != 0) return rc
    if (drops != 3) return 6
    discard make(3)
    if (drops != 4) return 7
    val message = text("ready")
    if (!message.done() || await message != "ready!" || await message != "ready!") return 8
    val good = notify(false)
    val bad = notify(true)
    if (!good.done() || !bad.done() || calls != 5) return 9
    await good
    try { await bad; return 10 } catch (Failure.bad) {}
    if (await large(99) != 99) return 11
    val result = await wide()
    if (result.a + result.b + result.c != 39) return 12
    return 0
}
""")

    run("""
import std.concurrency.async
enum Problem { deferred }
var calls = 0
async fun value(n: int): awaitable<int> {
    calls += 1
    if (n == 0) throw Problem.deferred
    return 60 / n
}
fun sync_reads(): int {
    val good = value(2)
    val bad = value(0)
    if (calls != 2 || !bad.done() || !good.done()) return 1
    if (good.result() + good.result() != 60) return 2
    try { discard bad.result(); return 3 } catch (Problem.deferred) {}
    try { discard bad.result(); return 4 } catch (Problem.deferred) {}
    return calls == 2 ? 0 : 5
}
async fun twice(n: int): awaitable<int> {
    val task = value(n)
    if (!task.done()) return -1
    return await task + await task
}
async fun main(): awaitable<int> {
    val code = sync_reads()
    if (code != 0) return code
    for (var n = 0; n < 8; n += 1) {
        val x = twice(n)
        if (calls != n + 3) return 6
        if (n == 0) {
            try { discard await x; return 7 } catch (Problem.deferred) {}
        } else if (await x != (60 / n) * 2) return 8
    }
    val delayed = value(5)
    val other = value(5)
    if (delayed == other) return 9
    await yield_now()
    if (await delayed != 12 || other.result() != 12 || calls != 12) return 10
    return 0
}
""")
    run(["""
import std.concurrency.async
async fun number(n: int): awaitable<int> = n + 1
""", """
import std.concurrency.async
fun main(): int {
    val x = number(8)
    if (!x.done()) return 1
    if (x.result() != 9) return 2
    return 0
}
"""])

    run(["""
import std.concurrency.async

async fun combine(n: int): awaitable<int> {
    val pair = await forwarded(n)
    return pair.x + pair.y + await increment(n)
}

async fun split(n: int): awaitable<int> {
    val task = ready(n)
    val first = await task
    await yield_now()
    val again = await task
    return first.x + again.y
}

async fun recurse(n: int): awaitable<int> {
    if (n == 0) return 0
    return 1 + await recurse(n - 1)
}

async fun main(): awaitable<int> {
    val good = combine(5)
    if (!good.done() || await good != 17 || await good != 17 || call_count() != 1) return 1
    val bad = combine(-1)
    if (!bad.done() || call_count() != 2) return 2
    try { discard await bad; return 3 } catch (failure.bad) {}
    try { discard await bad; return 4 } catch (failure.bad) {}
    val waiting = split(10)
    if (waiting.done() || call_count() != 3) return 5
    if (await waiting != 21 || call_count() != 3) return 6
    if (await recurse(7) != 7) return 7
    return 0
}
""", """
import std.concurrency.async

enum failure { bad }
alignas(32) struct Pair { val x: int val y: int }
var calls = 0
fun call_count(): int = calls

async fun ready(n: int): awaitable<Pair> {
    calls += 1
    if (n < 0) throw failure.bad
    return Pair(n, n + 1)
}

fun forwarded(n: int): awaitable<Pair> = ready(n)
async fun increment(n: int): awaitable<int> = n + 1
"""])
