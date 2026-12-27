"""Verify destination-aware styling without requiring an interactive device."""


def verify(run, reject):
    run(r"""
import std.io
import std.io.terminal
import std.format.integer
import std.system

fun main(): int {
    if (format("Error".red.bold, hex(42).cyan, "end".rgb(32, 4, 255)) != "Error2aend") return 1
    if (terminal.move_cursor(0, 2)) return 2
    return 0
}
""")

    run(r"""
import std.io
import std.io.terminal
import std.text

fun main(): int {
    val counts: usize[10] = {0, 1, 253, 254, 255, 256, 257, 510, 511, 770}
    for (n in counts) {
        val prefix = repeat("x", n)
        val expected = prefix + "猫!"
        if (format(prefix.red, "猫".bold, '!') != expected) return 1
        val buffer = string_buffer()
        if (!buffer.print("start")) return 2
        if (buffer.print(prefix.red, 255 as char8)) return 3
        if (buffer.to_string() != "start") return 4
        if (!buffer.print(prefix.red, "猫".bold, '!')) return 5
        if (buffer.take() != "start" + expected) return 6
    }
    return 0
}
""")

    run(r"""
import std.io
import std.io.buffer
import std.system

fun main(): int {
    val writer = buffered_output(stdout(), 3)
    if (!writer.print("id=", 42) || !writer.println("猫")) return 1
    if (!print(writer, "ok", 7) || !println(writer, "!")) return 2
    if (!writer.flush() || writer.used != 0) return 3
    val invalid = buffered_output(stdin(), 4)
    if (invalid.print("not writable") || invalid.used != 0) return 4
    return 0
}
""", output="id=42猫\nok7!\n")

    run(r"""
import std.io.terminal.device
fun main(): int = 0
""")

    run(r"""
import std.system.host
fun main(): int = 0
""")
