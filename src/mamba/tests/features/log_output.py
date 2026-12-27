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
    for (var i = 0; i < 64; i += 1) {
        if (!println(network.debug, "ignored", i)) return 3
    }
    if (calls != 0 || output.size != 0) return 4
    discard println(network.info, "port=", 8080)
    if (calls != 1 || output.take() != format("[INFO] [network] port=8080", '\n')) return 1
    val standard = logger("app", output)
    discard print(standard.warning, "event")
    if (output.take() != "[WARNING] [app] event") return 2
    discard print(log.debug, "silent")
    return 0
}
""")

    run(r"""
import std.io
import std.io.logging
import std.format.integer
import std.time

var calls = 0
class capture : log_sink() {
    mut var writes = 0
    mut var line = ""
    override fun write(text: string): bool {
        this.writes += 1
        this.line = text
        return false
    }
}

fun main(): int {
    val output = string_buffer()
    val local = logger("reader", output) {
        calls += 1
        this.print(level, " ")
        this.print(name, "> ")
    }
    if (!println(local.info, "part ", hex(42), " 猫", true)) return 1
    val snapshot = output.view()
    if (snapshot != "INFO reader> part 2a 猫true\n") return 2
    if (!println(local.warning, 2.seconds) || calls != 2) return 3
    if (output.take() != snapshot + "WARNING reader> 2s\n") return 4
    if (snapshot != "INFO reader> part 2a 猫true\n") return 5
    if (!print(local.debug, 64) || output.size != 0 || calls != 2) return 6
    val other = capture()
    val dest = log_destination(other, "remote", log_level.info, log_level.info) { this.print(name, "> ") }
    if (println(dest, 17) || other.writes != 1 || other.line != "remote> 17\n") return 7
    return 0
}
""")
