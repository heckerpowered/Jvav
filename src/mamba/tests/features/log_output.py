"""Check logger prefix evaluation, filtering, and output routing."""


def verify(run, reject):
    run(r"""
import std.io
import std.io.logging
var calls = 0
fun main(): int {
    val output = string_buffer()
    val network = logger(name: "network", output: output, level: log_level.info) {
        calls += 1
        this.print("[", level, "] [", name, "] ")
    }
    discard println(network.debug, "ignored")
    discard println(network.info, "port=", 8080)
    if (calls != 1 || output.take() != format("[INFO] [network] port=8080", '\n')) return 1
    val standard = logger("app", output)
    discard print(standard.warning, "event")
    if (output.take() != "[WARNING] [app] event") return 2
    discard print(log.debug, "silent")
    return 0
}
""")
