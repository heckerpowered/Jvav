"""Exercise both device contracts without depending on particular random outputs."""


def verify(run, reject):
    provider = """
namespace std.cryptography.primitives.random.device

import std.memory
var calls = 0
var received: usize = 0
fun attempts(): int = calls
fun count_received(): usize = received
unsafe fun random_chunk(dst: byte*, length: usize): bool {
    calls += 1
    received += length
    unsafe {
        val part = span<byte>(dst, length)
        for (var i: usize = 0; i < part.length; i += 1) part[i] = 71
    }
    return length == 256
}
"""
    main = """
import std.memory
import std.cryptography.primitives.random
import std.cryptography.primitives.random.device
fun main(): int {
    var data: byte[515] = {}
    val all = span<byte>(data)
    for (var i: usize = 0; i < all.length; i += 1) all[i] = 57
    if (!secure_random(all.subspan(1, 0)) || attempts() != 0) return 1
    if (secure_random(all.subspan(1, 513))) return 2
    if (all[0] != 57 || all[514] != 57) return 3
    for (var i: usize = 1; i < 514; i += 1) if (all[i] != 0) return 4
    if (count_received() != 513 || attempts() != EXPECTED) return 5
    if (!secure_random(all.subspan(1, 256))) return 6
    for (var i: usize = 1; i <= 256; i += 1) if (all[i] != 71) return 7
    return 0
}
"""
    run([provider, main.replace("EXPECTED", "3")])
    bulk = """
unsafe fun random_range(dst: byte*, length: usize): bool {
    if (length <= 256) unsafe { return random_chunk(dst, length) }
    calls += 1
    received += length
    unsafe { *dst = 91 }
    return false
}
"""
    run([provider + bulk, main.replace("EXPECTED", "1")])
    run("""
import std.memory
import std.cryptography.primitives.random
fun main(): int {
    var data: byte[4099] = {}
    val all = span<byte>(data)
    all[0] = 7
    all[4098] = 9
    if (!secure_random(all.subspan(1, 4097))) return 1
    if (all[0] != 7 || all[4098] != 9) return 2
    return 0
}
""")

