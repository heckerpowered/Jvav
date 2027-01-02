"""Check default enum output and the two existing printer customization points."""

from pathlib import Path


def verify(run, reject):
    run(r"""
import std.io

enum cache_kind { data, instruction, unified }
enum event { idle, user(name: string) }
enum result<T> { ok(T), failed }

fun show(kind: cache_kind, e: event): bool = println("L1 ", kind, " ", e)
fun main(): int {
    if (!println(cache_kind.data)) return 1
    if (!show(cache_kind.instruction, event.user("hidden"))) return 2
    if (!println(event.idle, " ", event.user("hidden"), " ", result.ok(42))) return 3
    if (format(cache_kind.unified, "/", event.user("hidden")) != "unified/user") return 4
    val buffer = string_buffer()
    if (!buffer.println(cache_kind.data) || buffer.to_string() != "data\n") return 5
    return 0
}
""", output="data\nL1 instruction user\nidle user ok\n")

    reject('import std.io\nstruct person(val name: string)\nfun main() { println(person("hidden")) }', "cannot print argument")

    # An explicit std.io source replaces the bundled namespace.
    io = Path(__file__).resolve().parents[3] / "stdlib/io"
    modules = ("io", "stdout", "hosted", "strings", "streams", "print_buffer", "floating", "scan", "transfer", "scatter")
    # The runner adds the final newline. Preserve the exact hosted source so
    # the compiler recognizes its standard-output cleanup at main's return.
    sources = [(io / f"{module}.jvav").read_text(encoding="utf-8").removesuffix("\n") for module in modules]
    run([*sources, r"""
namespace palette
enum shade { red, blue }
enum tone { high, low }
""", r"""
namespace std.io
import std.system
import palette
unsafe fun print_value_nolock<Output, shade>(channel: value Output, item: shade): bool
    unsafe requires __exclusive(channel) {
    return print_value_nolock(channel, item == shade.red ? "R" : "B")
}
unsafe fun print_one_nolock<tone>(channel: stream, item: tone): bool
    unsafe requires __exclusive(channel) {
    return print_nolock(channel, "[", item.name, "]")
}
""", r"""
import std.io
import palette
fun main(): int {
    if (!println(shade.red, tone.high, shade.blue, " ", shade.red.name)) return 1
    if (format(shade.red, tone.low) != "Rlow") return 2
    return 0
}
"""], output="R[high]B red\n")
