"""Verify single-pass formatting, snapshots and string output."""


def verify(run, reject):
    run(r"""
import std.time
import std.io
import std.format.integer

fun main(): int {
    val text = format("{}", hex(42), -123, true)
    if (text != "{}2a-123true") return 1
    val buffer = string_buffer()
    buffer.reserve(64)
    if (!println(buffer, text)) return 2
    val snapshot = buffer.to_string()
    discard print(buffer, "abc")
    if (buffer.take() != snapshot + "abc" || buffer.size != 0) return 3
    val result = build_string {
        this.println(123)
        this.print("xyz")
    }
    if (result != format("123", '\n', "xyz")) return 4
    if (format(1.seconds) != "1s") return 5
    if (format(uint64.max_value) != "18446744073709551615") return 7
    val full = string_buffer()
    discard full.print("abc")
    val saved = full.view()
    full.clear()
    discard full.print("def")
    if (saved != "abc" || full.take() != "def") return 6
    return 0
}
""")
