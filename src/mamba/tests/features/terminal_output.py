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
    val out = string_buffer()
    out.reserve(12)
    if (!out.print("Error".red.bold, hex(42).cyan, "end".rgb(32, 4, 255))) return 3
    if (!out.println("!".green) || out.size != 12 || out.take() != "Error2aend!\n") return 4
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

    run(r"""
import std.io
import std.io.terminal
import std.format.integer

fun render(n: int): string {
    val out = string_buffer()
    val item = hex(n).cyan
    if (!out.print("[", item.bold, "]")) return ""
    val before = out.take()
    if (!out.print(item.red, "好".rgb(40, 72, 5))) return ""
    return format(before, " ", out.take(), " ", item)
}

fun main(): int {
    if (render(42) != "[2a] 2a好 2a") return 1
    val label = format("温度 ", 12, "°C").green.bold
    if (format(label, label.cyan) != "温度 12°C温度 12°C") return 2
    if (format("".bold, hex(0).blue) != "0") return 3
    return 0
}
""")

    run(r"""
import std.io
import std.text
import std.memory
import std.memory.buffer
import std.io.terminal

fun main(): int {
    for (var n: usize = 0; n <= 70; n += 1) {
        val one = "A".repeat(n) + "\0"
        val snow = "雪" + "💫".repeat(n)
        val expected = one + snow + "!"
        if (format(one.bold, snow.rgb(0, 77, 255), "!".yellow) != expected) return 1
        val out = string_buffer()
        if (!out.print(one.red, snow.blue, "!".bold)) return 2
        if (out.take() != expected) return 3
    }
    val bytes = byte[](384)
    val data = bytes.writable
    for (var move_by: usize = 1; move_by < 40; move_by += 1) {
        for (var n: usize = 0; n <= 129; n += 1) {
            for (var i: usize = 0; i < data.length; i += 1) data[i] = (i & 127) as byte
            unsafe {
                val text = string_view(data.data as view char8*, n)
                if (copy_utf8(data.subspan(move_by, n), text, 0, false) != n) return 4
            }
            for (var i: usize = 0; i < n; i += 1) {
                if (data[i + move_by] != ((i % move_by) & 127) as byte) return 5
            }
            for (var i: usize = 0; i < data.length; i += 1) data[i] = (i & 127) as byte
            unsafe {
                val text = string_view(&data[move_by] as view char8*, n)
                if (copy_utf8(data.subspan(0, n), text, 0, false) != n) return 6
            }
            for (var i: usize = 0; i < n; i += 1) {
                if (data[i] != ((i + move_by) & 127) as byte) return 7
            }
        }
    }
    return 0
}
""")
