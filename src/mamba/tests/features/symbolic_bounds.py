"""Relations between integer expressions, loop counters and captured extents."""


def verify(run, reject):
    run("""
import std.memory
fun capped(x: usize, upper: usize): usize ensures result <= upper = x < upper ? x : upper
unsafe fun masked(p: int*, n: usize, key: usize): int unsafe requires __readable(p, n) {
    if (n == 0) return 0
    val mask = n - 1
    val index = key & mask
    return p[index] + p[key % n] + p[capped(key, mask)]
}
unsafe fun selected(p: int*, n: usize): int unsafe requires __readable(p, n) {
    val data = span<view int>(p, n)
    var total = 0
    var written: usize = 0
    for (var i: usize = 0; i < n; i += 1) {
        if ((i & 1) == 0) {
            total += p[written] + data[written]
            written += 1
        }
    }
    return total
}
fun main(): int {
    var a: int[5] = {1, 2, 3, 4, 5}
    unsafe {
        if (masked(&a[0], 5, 7) != 13) return 1
        if (masked(&a[0], 0, 7) != 0) return 2
        if (selected(&a[0], 5) != 12) return 3
        if (selected(&a[0], 0) != 0) return 4
    }
    return 0
}
""")
    for expr in ("key & (n - 1)", "key & n", "(key & (n - 1)) + 1"):
        reject(f"""
unsafe fun read(p: int*, n: usize, key: usize): int unsafe requires __readable(p, n) {{
    return p[{expr}]
}}
""", "cannot prove that the index")
    for update in ("j += 2", "j += 1; j += 1", "j = n", "j += 1; i = 0", "replace(ref j, n)"):
        reject(f"""
fun replace(mut ref x: usize, n: usize) {{ x = n }}
unsafe fun read(p: int*, n: usize): int unsafe requires __readable(p, n) {{
    var total = 0
    var j: usize = 0
    for (var i: usize = 0; i < n; i += 1) {{
        total += p[j]
        {update}
    }}
    return total
}}
""", "cannot prove that the index")
    reject("""
unsafe fun read(p: int*, n: usize): int unsafe requires __readable(p, n) {
    if (n == 0) return 0
    var j: usize = 0
    for (var i: usize = 0; i < n; i += 1) {
        j += 1
        if (i == n - 1) return p[j]
    }
    return 0
}
""", "cannot prove that the index")
