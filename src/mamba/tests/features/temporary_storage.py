"""Idle heap pages and live allocations have separate lifetimes."""


def verify(run, reject):
    run("""
import std.memory.resource

fun main(): int {
    unsafe {
        if (heap.allocate(0, 8) != null) return 1
        heap.deallocate(null, 0, 8)
        val a = heap.allocate(131072, 64)
        val live = heap.allocate(131072, 64) as uint8*
        if (a == live as void* || live as uintptr % 64 != 0) return 2
        live[131071] = 42
        heap.deallocate(a, 131072, 64)
        val b = heap.allocate(131072, 64) as uint8*
        if (b == live || b as uintptr % 64 != 0) return 3
        b[131071] = 7
        heap.deallocate(b as void*, 131072, 64)
        val larger = heap.allocate(262144, 4096) as uint8*
        if (larger as uintptr % 4096 != 0) return 4
        larger[262143] = 9
        heap.deallocate(larger as void*, 262144, 4096)
        heap.trim()
        heap.trim()
        if (live[131071] != 42) return 5
        heap.deallocate(live as void*, 131072, 64)
        val huge = heap.allocate(2097153, 8)
        heap.deallocate(huge, 2097153, 8)
        // Fill and evict differently-sized mappings. A smaller request can
        // reuse a larger extent, which still needs its original release size.
        var pages: uint8*[21] = {}
        for (var round: usize = 0; round < 3; round += 1) {
            for (var i: usize = 0; i < pages.length; i += 1) {
                val bytes: usize = 16384 + i * 8192 - round * 4096
                val p = heap.allocate(bytes, 64) as uint8*
                if (p as uintptr % 64 != 0) return 7
                p[bytes - 1] = i as uint8
                pages[i] = p
            }
            for (var i: usize = 0; i < pages.length; i += 1) {
                val bytes: usize = 16384 + i * 8192 - round * 4096
                if (pages[i][bytes - 1] != i as uint8) return 8
                heap.deallocate(pages[i] as void*, bytes, 64)
            }
        }
        heap.trim()
        heap.trim()
        // Fill more than one page per bucket. Free in a different order,
        // trim with live neighbors, then exercise the same sizes again.
        for (var round = 0; round < 3; round += 1) {
            var slots: uint8*[96] = {}
            for (var i: usize = 0; i < slots.length; i += 1) {
                val n: usize = (i & 1) == 0 ? 2040 : 3064
                val p = heap.allocate(n, 8) as uint8*
                p[n - 1] = i as uint8
                slots[i] = p
            }
            for (var i: usize = 0; i < slots.length; i += 2) heap.deallocate(slots[i] as void*, 2040, 8)
            heap.trim()
            for (var i: usize = 1; i < slots.length; i += 2) {
                if (slots[i][3063] != i as uint8) return 6
                heap.deallocate(slots[i] as void*, 3064, 8)
            }
        }
        heap.trim()
    }
    return 0
}
""")
