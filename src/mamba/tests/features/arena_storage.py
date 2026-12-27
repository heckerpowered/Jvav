"""Check the board allocator's shorter list of small allocation sizes on the host."""

from pathlib import Path


def verify(run, reject):
    provider = Path(__file__).resolve().parents[3] / "stdlib/memory/pages_provider.jvav"
    source = provider.read_text(encoding="utf-8").removeprefix("// jvav:target freestanding\n")
    tracked = source + """
fun all_pages_released(): bool {
    for (var i: usize = 0; i < occupied.length; i += 1) {
        if (occupied[i] != 0) return false
    }
    return true
}
"""
    run([tracked, """
import std.memory.pages
import std.memory.resource

constexpr { assert(bucket_count == 9) }

fun main(): int {
    val sizes: usize[12] = {1, 8, 9, 1016, 1017, 2040, 2041, 3064, 4025, 4088, 4089, 65536}
    unsafe {
        for (var round = 0; round < 3; round += 1) {
            for (var k: usize = 0; k < sizes.length; k += 1) {
                val n = sizes[k]
                val live = heap.allocate(n, 8) as byte*
                live[n - 1] = 43
                val tmp = heap.allocate(n, 8) as byte*
                if (live == tmp) return 1
                tmp[n - 1] = 91
                heap.deallocate(tmp as void*, n, 8)
                heap.trim()
                if (live[n - 1] != 43) return 2
                heap.deallocate(live as void*, n, 8)
                // All pages must be available for the next allocation
                // without asking the fixed provider to trim.
                if (!all_pages_released()) return 3
            }
        }
    }
    return 0
}
"""])
    run([tracked, """
import std.memory.pages
import std.memory.allocator

fun main(): int {
    var region = linear_allocator(capacity: 64)
    for (var i = 0; i < 4; i += 1) {
        discard region.allocate<byte>(64)
        discard region.allocate<byte>(65536)
        if (all_pages_released()) return 1
        region.reset()
        if (all_pages_released()) return 2
        region.release()
        if (!all_pages_released()) return 3
    }
    return 0
}
"""])
    run([source, """
import std.image
import std.memory

fun fill_image() {
    val image = image_buffer(131072)
    unsafe { fill_bytes(image.bytes.data, 0x5a, image.length) }
}

fun main(): int {
    // A replacement provider can hand back the same dirty pages even
    // when the request is larger than its heap's cache limit.
    fill_image()
    val image = image_buffer(131072)
    for (var i: usize = 0; i < image.length; i += 1) {
        if (image.bytes[i] != 0) return 1
    }
    return 0
}
"""])
