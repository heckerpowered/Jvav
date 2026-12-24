"""Dedicated heap mappings and live allocations have separate lifetimes."""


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
        heap.trim()
    }
    return 0
}
""")
