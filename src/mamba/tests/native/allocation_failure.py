"""Native allocation policy from project selection through typed exception handling."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


POLICY = """import std.io
import std.collections
import std.memory.allocator

class item(val value: int)
consteval fun constant_text(s: string): string = s + s
noexcept fun label_text(): string = constant_text("x")
fun append<A>(v: mut vector<int, A>) { v.push_back(42) }
fun make(): item = item(7)
fun copy(value: string_view): string = string(value)
fun join(a: string, b: string): string = a + b
fun array(n: usize): byte[] = byte[](n)
fun main(): int {
#if target.allocation_failure == "propagate"
    val checked = true
#else
    val checked = false
#endif
    val normal = vector<int>()
    val fixed = vector<int, allocator<int>>()
    val recover = vector<int, throwing_allocator<int>>()
    if (noexcept(make()) == checked || noexcept(array(3)) == checked) return 1
    if (noexcept(copy("ok")) == checked || noexcept(join("a", "b")) == checked) return 2
    if (noexcept(append(normal)) == checked || !noexcept(append(fixed)) || noexcept(append(recover))) return 3
    if (!noexcept(normal.clear()) || !noexcept("text")) return 4
    append(normal)
    append(fixed)
    append(recover)
    try { recover.reserve(usize.max_value); return 5 } catch (allocation_error.size_overflow) {}
    if (normal[0] + fixed[0] + recover[0] != 126) return 6
    if (make().value != 7 || array(0).length != 0 || array(2)[1] != 0) return 7
    if (copy("") != "" || join("a", "b") != "ab") return 8
    if (label_text() != "xx") return 9
    return checked ? 41 : 42
}
"""

FAILURE = """import std.memory.allocator
enum other { sentinel }
class item(val value: int)
var drops = 0
class finalizable {
    ~finalizable() { drops += 1 }
}
fun make(): item = item(7)
fun literal(): int[] = {1, 2, 3}
fun copy(value: string_view): string = string(value)
fun join(a: string, b: string): string = a + b
fun mix(a: string_view, b: string): string = a + b
fun array(n: usize): byte[] = byte[](n)
fun main(): int {
    try { discard make(); return 1 } catch (allocation_error.out_of_memory) {}
    if ((try? finalizable()).has_value || drops != 0) return 2
    if ((try? literal()).has_value || (try? array(1)).has_value) return 3
    if ((try? copy("text")).has_value || (try? join("a", "b")).has_value) return 4
    if ((try? mix("a", "b")).has_value || copy("") != "") return 5
    try { discard array(usize.max_value); return 6 } catch (allocation_error.size_overflow) {}
    return 0
}
"""

LEGACY = """namespace std.memory.resource
import std.runtime
struct heap {
    static unsafe noexcept fun allocate(bytes: usize, alignment: usize): void* { fastfail() }
    static unsafe noexcept fun deallocate(address: void*, bytes: usize, alignment: usize) { fastfail() }
}
"""

RECOVER = """import std.memory.allocator
import std.memory.resource
import std.collections
var drops = 0
class child {
    ~child() { drops += 1 }
}
class parent(val first: child, val second: child)
fun main(): int {
    val values = vector<int>()
    values.push_back(9)
    val capacity = values.capacity()
    deny_after(0)
    try { values.reserve(capacity + 1); return 1 } catch (allocation_error.out_of_memory) {}
    if (values.size() != 1 || values[0] != 9 || values.capacity() != capacity) return 2
    // Fail the second argument, then the constructor after both arguments.
    deny_after(1)
    if ((try? parent(child(), child())).has_value || drops != 1) return 3
    deny_after(2)
    if ((try? parent(child(), child())).has_value || drops != 3) return 5
    deny_after(10)
    values.reserve(capacity + 1)
    values.push_back(7)
    if (values[1] != 7 || values[0] != 9) return 4
    return 0
}
"""


STORAGE = """import std.memory.allocator
import std.memory.resource
import std.collections
import std.algorithm
import std.io
import std.io.buffer
import std.text.encoding
import std.memory

interface reader { fun read(): int }
struct big(val a: int, val b: int, val c: int) : reader {
    override fun read(): int = a + b + c
}
fun box(): reader = big(1, 2, 3)
fun copy(value: reader): reader = value
noexcept fun small(): object = 1
class item(val value: int)
fun borrow_many(values: vector<item>): int {
    var current = values[0]
    unsafe {
        val first = __addressof(current)
        for (var i: usize = 0; i < values.size(); i += 1) {
            current = values[i]
            val p = __addressof(current)
            if (__addressof(current) != p || (p == first) != (i == 0)) return 1
        }
    }
    return 0
}
fun pins(first: item, second: item): int {
    var current = first
    unsafe {
        val address = __addressof(current)
        current = second
        if (address == __addressof(current)) return 1
    }
    return 0
}
fun main(): int {
    deny_after(100)
    val original = box()
    val first = item(1)
    val second = item(2)
    val bytes: byte[] = {1, 2}
    val values = vector<int>()
    for (i in 0..<64) values.push_back(64 - i)
    val buffer = string_buffer()
    if (!buffer.print("abc")) return 1
    val snapshot = buffer.view()
    val count = live_blocks()
    deny_after(0)
    try { discard indirect<int>(3); return 15 } catch (allocation_error.out_of_memory) {}
    if ((try? box()).has_value || (try? copy(original)).has_value) return 2
    if (original.read() != 6 || small() as int != 1) return 3
    try { buffer.reserve(40); return 4 } catch (allocation_error.out_of_memory) {}
    try { buffer.reserve(usize.max_value); return 5 } catch (allocation_error.size_overflow) {}
    if (buffer.view() != "abc" || snapshot != "abc") return 6
    if ((try? hex_encoding.encode(bytes)).has_value || (try? memory_buffer(42)).has_value) return 7
    try { stable_sort(values); return 8 } catch (allocation_error.out_of_memory) {}
    for (i in 0..<64) if (values[i as usize] != 64 - i) return 9
    deny_after(1)
    if ((try? pins(first, second)).has_value) return 10
    if (live_blocks() != count) return 14
    deny_after(100)
    if (pins(first, second) != 0 || copy(original).read() != 6) return 11
    // Deny growth after several distinct owners have already been pinned.
    // Each failed attempt must still release the previous set at exit.
    deny_after(256)
    val owners = vector<item>()
    for (i in 0..<65) owners.push_back(item(i))
    val held = live_blocks()
    for (limit in 0..<100) {
        deny_after(limit)
        val result = try? borrow_many(owners)
        if (live_blocks() != held) return 16
        if (result.has_value) {
            if (result!! != 0) return 17
            break
        }
    }
    deny_after(100)
    if (borrow_many(owners) != 0 || live_blocks() != held) return 18
    if (!buffer.print("x") || buffer.view() != "abcx" || snapshot != "abc") return 12
    if (hex_encoding.encode(bytes) != "0102") return 13
    stable_sort(values)
    return values[0] - 1
}
"""

SATURATION = """import std.memory.resource
import std.detail.native
fun main(): int {
    unsafe {
        var status = 0
        val owner = try_new_shared_class(8, 0, 4, 4, &status)
        if (owner == null || status != 0) return 1
        // Simulate a saturated inline count without allocating millions of handles.
        owner.state = count_mask | 8
        val before = live_blocks()
        deny_after(0)
        retain(owner)
        retain(owner)
        if (live_blocks() != before) return 2
        release(owner)
        release(owner)
        if (owner.state != (count_mask | 8)) return 3
        release(owner)
        if (owner.state != (count_mask | 8) - owner_unit) return 4
        owner.state = 8
        release(owner)
        if (live_blocks() != 0) return 5
    }
    return 0
}
"""

ROLLBACK = """import std.memory.allocator
import std.memory.resource
import std.collections
import std.concurrency.shared

class token(val number: int)
fun main(): int {
    deny_after(100)
    val roots = vector<token>()
    roots.push_back(token(1))
    roots.push_back(token(2))
    val views = shared_views<token>(roots, 1, 2)
    val before = live_blocks()
    for (i in 0..<4) {
        deny_after(i)
        try { views.set(0, 0, 1); return 1 } catch (allocation_error.out_of_memory) {}
        if (views.index(0, 0) != 0 || live_blocks() != before) return 2
    }
    deny_after(100)
    views.set(0, 0, 1)
    val keys = vector<uint32>()
    keys.push_back(0)
    keys.push_back(0)
    deny_after(0)
    try { views.reset(keys); return 3 } catch (allocation_error.out_of_memory) {}
    if (views.index(0, 0) != 1) return 4
    deny_after(1)
    views.reset(keys)
    if (views.index(0, 0) != 0) return 5
    return 0
}
"""

SECRET_BYTES = """import std.memory
import std.memory.allocator
import std.memory.resource
import std.memory.buffer
import std.cryptography

fun main(): int {
    deny_after(100)
    val input = byte[](65)
    input[1] = 42
    if (secret_bytes.create(0).size() != 0 || secret_bytes.copy_from(input.bytes.subspan(1, 0)).size() != 0) return 1
    val before = live_blocks()
    // Fail the allocation for the payload, then the allocation for its enclosing object.
    for (var n = 0; n < 2; n += 1) {
        deny_after(n)
        try { discard secret_bytes.from_array(input); return 2 } catch (allocation_error.out_of_memory) {}
        if (live_blocks() != before || input[1] != 42) return 3
        deny_after(n)
        try { discard secret_bytes.create(65); return 4 } catch (allocation_error.out_of_memory) {}
        if (live_blocks() != before) return 5
    }
    deny_after(100)
    try { discard secret_bytes.create(usize.max_value); return 6 } catch (allocation_error.out_of_memory) {}
    if (live_blocks() != before) return 7
    val data = secret_bytes.from_array(input)
    if (data.bytes[1] != 42) return 8
    return 0
}
"""


FRAMES = """import std.memory.allocator
import std.memory.resource
import std.concurrency.async
import std.concurrency.coroutine

var drops = 0
class token {
    ~token() { drops += 1 }
}
fun numbers(value: token): generator<int> { yield 42 }
async fun later(value: token): awaitable<int> { await yield_now(); return 42 }
async fun stream(): async_generator<int> { yield 23 }
async fun main(): awaitable<int> {
    val before = live_blocks()
    deny_after(1)
    if ((try? numbers(token())).has_value || drops != 1) return 1
    deny_after(2)
    if ((try? numbers(token())).has_value || drops != 2) return 2
    deny_after(2)
    if ((try? later(token())).has_value || drops != 3) return 3
    deny_after(0)
    if ((try? sleep(0)).has_value || (try? yield_now()).has_value) return 4
    deny_after(1)
    if ((try? scheduler()).has_value) return 14
    deny_after(1)
    if ((try? async_event()).has_value) return 15
    deny_after(1)
    if ((try? yield_now()).has_value) return 16
    if (live_blocks() != before) return 12
    deny_after(30)
    val source = numbers(token())
    val cursor = stream().async_iterator()
    val left = yield_now()
    val right = yield_now()
    val waiting = live_blocks()
    deny_after(1)
    if ((try? source.iterator()).has_value) return 5
    if ((try? cursor.has_next_async()).has_value) return 6
    deny_after(1)
    if ((try? when_any(left, right)).has_value) return 7
    deny_after(1)
    if ((try? when_all(left, right)).has_value) return 8
    if (live_blocks() != waiting) return 13
    deny_after(30)
    await when_all(left, right)
    val iter = source.iterator()
    if (!iter.has_next() || iter.next() != 42) return 9
    if (!(await cursor.has_next_async()) || cursor.next() != 23) return 10
    if (await later(token()) != 42) return 11
    return 0
}
"""


def verify(compiler, lakers, directory):
    env = dict(os.environ, JVAV_COMPILER=str(compiler))
    memory = Path(__file__).resolve().parents[3] / "stdlib/memory"

    def run(*args, expected=0):
        result = subprocess.run(args, cwd=directory, env=env, capture_output=True, text=True)
        assert result.returncode == expected, (args, result.returncode, result.stdout, result.stderr)
        return result.stdout.strip() if not expected else result.stderr

    def execute(source, provider, optimization, *runtime):
        (directory / "case.jvav").write_text(source)
        (directory / "provider.jvav").write_text(provider)
        run(compiler, "--locale", "en", "--allocation-failure", "propagate", "case.jvav", "provider.jvav", *runtime, optimization, "-c", "-o", "case.o")
        run("cc", "case.o", "-o", "case")
        run(directory / "case")

    disabled = (memory / "pages_disabled.jvav.in").read_text().removeprefix("#if target.freestanding || target.wasm\n").removesuffix("#endif\n")
    resource = (memory / "resource.jvav").read_text()
    resource = resource.replace("unsafe noexcept fun try_allocate_bytes", """var remaining = 10
var blocks = 0
fun deny_after(count: int) { remaining = count }
fun live_blocks(): int = blocks
unsafe noexcept fun try_allocate_bytes""")
    resource = resource.replace("    unsafe { return reserve_bytes(bytes, alignment, true) }", """    if (remaining == 0) return null
    remaining -= 1
    unsafe {
        val address = reserve_bytes(bytes, alignment, true)
        if (address != null) blocks += 1
        return address
    }""")
    resource = resource.replace("val address = reserve_bytes(bytes, alignment, false)", "val address = reserve_bytes(bytes, alignment, false)\n            if (address != null) blocks += 1")
    resource = resource.replace("if (address == null) return", "if (address == null) return\n        blocks -= 1")
    detail = memory.parent / "detail"
    for opt in ("-O0", "-O2"):
        execute(FAILURE, disabled, opt)
        execute(RECOVER, resource, opt)
        execute(STORAGE, resource, opt)
        execute(SECRET_BYTES, resource, opt)
        execute(FRAMES, resource, opt)
        execute(ROLLBACK, resource, opt)
        execute(SATURATION, resource, opt, detail / "object.jvav", detail / "settlement.jvav", detail / "text.jvav")
    execute(FAILURE, LEGACY, "-O0")

    (directory / "case.jvav").write_text("class item(val x: int)\nnoexcept fun bad(): item = item(1)\n")
    run(compiler, "case.jvav")
    assert "out_of_memory" in run(compiler, "--locale", "en", "--allocation-failure", "propagate", "case.jvav", expected=1)
    assert "unknown" in run(compiler, "--locale", "en", "--allocation-failure", "unknown", "case.jvav", expected=1)

    script = directory / "build.jvav"
    (directory / "src").mkdir()
    (directory / "src/main.jvav").write_text(POLICY)
    for mode in ("terminate", "propagate", "terminate"):
        script.write_text(f"""import std.build
fun build(context: build_context) {{
    context.executable("app") {{ allocation_failure = {mode}_allocation_failure }}
}}
""")
        metadata = json.loads(run(lakers, "metadata", "--json"))
        assert metadata["native"]["allocationFailure"] == mode
        program = Path(run(lakers, "build", "--no-debug"))
        run(program, expected=41 if mode == "propagate" else 42)

    script.write_text("""import std.build
fun build(context: build_context): library {
    val lib = library("example")
    lib.allocation_failure = propagate_allocation_failure
    return lib
}
""")
    assert json.loads(run(lakers, "metadata", "--json"))["native"]["allocationFailure"] == "propagate"
    script.write_text('import std.build\nconsteval fun build(context: build_context): library = library("legacy")\n')
    assert "native" not in json.loads(run(lakers, "metadata", "--json"))
    run(lakers, "check")


if __name__ == "__main__":
    if len(sys.argv) != 3 or not __debug__:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mamba path/to/lakers, with assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(tmp))
