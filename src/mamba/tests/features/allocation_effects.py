"""Byte extents, result origins and releases through ordinary source calls."""


def verify(run, reject):
    wrappers = """
import std.memory.allocator
import std.memory.resource
import std.runtime
fun obtain(n: usize): int* = allocator<int>().allocate(n)
fun indirect(tag: int, length: usize): int* = obtain(length)
fun same(input: int*): int* = input
fun choose(previous: int*, grow: bool, n: usize): int* {
    if (!grow) return previous
    return obtain(n)
}
fun forward(grow: bool, n: usize, old: int*): int* = choose(old, grow, n)
fun fixed(): int* = obtain(4)
fun give_back(n: usize, base: int*) {
    unsafe { allocator<int>().deallocate(base, n) }
}
fun checked(n: usize): int* {
    if (n > usize.max_value / sizeof(int)) fastfail()
    unsafe { return heap.allocate(n * sizeof(int), alignof(int)) as int* }
}
"""
    use = """
fun main(): int {
    val p = indirect(length: 4, tag: 9)
    p[3] = 7
    val result_value = p[3]
    give_back(4, p)
    return result_value - 7
}
"""
    run(wrappers + use)
    for call in ("checked(4)", "fixed()", "choose(null, true, 4)", "forward(true, 4, null)"):
        run(wrappers + use.replace("indirect(length: 4, tag: 9)", call))
    reject(wrappers + use.replace("fun main()", "fun test(grow: bool)").replace("indirect(length: 4, tag: 9)", "choose(null, grow, 4)"), "within bounds")
    run(wrappers + """
fun main(): int {
    val empty = obtain(0)
    give_back(0, empty)
    val p = obtain(1)
    val q = obtain(1)
    if (same(p) != p || p == q) return 1
    give_back(1, q)
    give_back(1, p)
    return 0
}
""")
    reject(wrappers + use.replace("give_back(4", "give_back(5"), "matches the original allocation")
    reject(wrappers + use.replace("p[3] = 7", "give_back(4, p)"), "already been released")
    reject(wrappers + use.replace("p[3] = 7", ""), "initialized on every path")
    reject(wrappers + use.replace("p[3]", "p[4]"), "outside the accessible range")
    reject(wrappers + use.replace("give_back(4, p)", "unsafe { give_back(4, same(p)) }; give_back(4, p)"), "already been released")
    reject(wrappers + "noalloc fun wrong(n: usize): int* = indirect(1, n)", "cannot prove noalloc")
    for body in [
        "unsafe { return heap.allocate(n * sizeof(int), alignof(int)) as int* }",
        "if (n < 2) return null; return obtain(n)",
        "if (n > usize.max_value / sizeof(int)) fastfail(); unsafe { return heap.allocate(n * sizeof(int), 1) as int* }",
        "if (n < 2) return obtain(1); return obtain(n)",
    ]:
        reject(wrappers + "fun acquire(n: usize): int* { " + body + " }" +
               use.replace("fun main()", "fun test(n: usize)").replace("indirect(length: 4, tag: 9)", "acquire(n)"), "within bounds")
