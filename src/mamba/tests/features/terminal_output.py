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
