"""Check the board allocator's shorter list of small allocation sizes on the host."""

from pathlib import Path


def verify(run, reject):
    provider = Path(__file__).resolve().parents[3] / "stdlib/memory/pages_provider.jvav"
    source = provider.read_text(encoding="utf-8").removeprefix("#if target.freestanding || target.wasm\n").removesuffix("#endif\n")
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

    # 4 KiB pages with a 2 KiB size class have one usable slot. Fill,
    # empty, reuse and trim pages while a different allocation stays live.
    cached = tracked.replace("bucket_count: usize = 9", "bucket_count: usize = 10") + """
constexpr fun idle_mapping_limit(): usize = page_bytes
"""
    run([cached, """
import std.memory.pages
import std.memory.resource

fun main(): int {
    val sizes: usize[4] = { 2032, 1000, 409, 17 }
    unsafe {
        var items: void*[40] = {}
        for (var k: usize = 0; k < sizes.length; k += 1) {
            val n = sizes[k]
            val keep = heap.allocate(n, 8) as byte*
            keep[n - 1] = 71
            for (var round = 0; round < 3; round += 1) {
                for (var i: usize = 0; i < items.length; i += 1) {
                    val p = try_allocate_bytes(n, 8)
                    if (p == null) return 1
                    items[i] = p
                    (p as byte*)[n - 1] = i as byte
                }
                for (var step: usize = 0; step < 2; step += 1) {
                    for (var i = step; i < items.length; i += 2) {
                        val p = items[i]
                        if ((p as byte*)[n - 1] != i as byte) return 2
                        heap.deallocate(p, n, 8)
                    }
                    if (step == 0) heap.trim()
                    if (keep[n - 1] != 71) return 3
                }
            }
            heap.deallocate(keep as void*, n, 8)
            if (all_pages_released()) return 4
            heap.trim()
            if (!all_pages_released()) return 5
        }
    }
    return 0
}
"""])

    # A page released from a full size class and an idle page may coexist.
    # Empty either one first, then trim twice or allocate without trimming.
    run([cached + """
fun page_count(): int {
    var count = 0
    for (var i: usize = 0; i < occupied.length; i += 1) {
        if (occupied[i] != 0) count += 1
    }
    return count
}
""", """
import std.memory.pages
import std.memory.resource

fun main(): int {
    constexpr val width = (1024 as usize) - sizeof(slot)
    constexpr { assert((page_bytes - sizeof(page)) / 1024 == 3) }
    var slots: byte*[6] = {}
    unsafe {
        for (var round = 0; round < 3; round += 1) {
            for (var i: usize = 0; i < slots.length; i += 1) {
                val p = heap.allocate(width, alignof(slot)) as byte*
                slots[i] = p
                p[width - 1] = i as byte
            }
            if (page_count() != 2) return 1
            if (round == 1) heap.deallocate(slots[3] as void*, width, alignof(slot))
            for (var i: usize = 0; i < 3; i += 1) {
                heap.deallocate(slots[i] as void*, width, alignof(slot))
            }
            if (round != 1) heap.deallocate(slots[3] as void*, width, alignof(slot))
            if (page_count() != 2) return 2
            if (round != 2) {
                heap.trim()
                heap.trim()
                if (page_count() != 1) return 3
            }
            for (var i: usize = 0; i < 4; i += 1) {
                val p = heap.allocate(width, alignof(slot)) as byte*
                slots[i] = p
                p[width - 1] = i as byte
            }
            if (page_count() != 2) return 4
            for (var i: usize = 0; i < slots.length; i += 1) {
                if (slots[i][width - 1] != i as byte) return 5
                heap.deallocate(slots[i] as void*, width, alignof(slot))
            }
            if (page_count() != 1) return 6
            heap.trim()
            if (!all_pages_released()) return 7
        }
    }
    return 0
}
"""])

    # The dedicated cache may lend its entire mapping to the caller.
    # Overwrite even the bytes which hold links when the page is idle.
    ceiling = tracked + """
constexpr fun idle_mapping_limit(): usize = 2 * page_bytes

fun mapped_pages(): usize {
    var total: usize = 0
    for (var i: usize = 0; i < occupied.length; i += 1) {
        if (occupied[i] != 0) total += 1
    }
    return total
}
"""
    run([ceiling, """
import std.memory
import std.memory.buffer
import std.memory.pages
import std.memory.resource

fun check_reused_array(length: usize): bool {
    val data = byte[](length)
    val a = data.writable
    for (var i: usize = 0; i < a.length; i += 1) {
        if (a[i] != 0) return false
        a[i] = 41
    }
    return true
}

fun main(): int {
    val n = idle_mapping_limit()
    unsafe {
        for (var delta: usize = 0; delta < 2; delta += 1) {
            val p = try_allocate_bytes(n - delta, 8)
            if (p == null || mapped_pages() != 2) return 1
            fill_bytes(p as byte*, 0x81, n - delta)
            heap.deallocate(p, n - delta, 8)
            if (mapped_pages() != 2) return 2
            val smaller = heap.allocate(n - 192, 8) as byte*
            if (mapped_pages() != 2) return 3
            smaller[n - 193] = 29
            val q = heap.allocate(n, 8)
            if (mapped_pages() != 4) return 4
            fill_bytes(q as byte*, 0x72, n)
            heap.trim()
            if (mapped_pages() != 4 || smaller[n - 193] != 29) return 5
            heap.deallocate(smaller as void*, n - 192, 8)
            heap.deallocate(q, n, 8)
            if (mapped_pages() != 2) return 6
            if (!check_reused_array(n - 32) || !check_reused_array(n + 1)) return 7
            heap.trim()
            if (!all_pages_released()) return 8
        }
        val aligned = heap.allocate(n, 32)
        if (aligned as uintptr % 32 != 0) return 9
        fill_bytes(aligned as byte*, 0x6b, n)
        heap.deallocate(aligned, n, 32)
        val larger = try_allocate_bytes(n + 1, 8)
        if (larger == null) return 10
        fill_bytes(larger as byte*, 0x6d, n + 1)
        heap.deallocate(larger, n + 1, 8)
        if (!all_pages_released()) return 11
    }
    return 0
}
"""])
