"""Check logger prefix evaluation, filtering, and output routing."""


def verify(run, reject):
    run(r"""
import std.io
import std.io.logging
var calls = 0
val output = string_buffer()
val standard = logger("app", output)
fun main(): int {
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
    discard print(standard.warning, "event")
    if (output.take() != "[WARNING] [app] event") return 2
    val nested = logger("outer", output) {
        discard try? println(standard.info, "inner")
        this.print(name, "> ")
    }
    if (!print(nested.debug, "unused") || output.size != 0) return 5
    if (!println(nested.warning, "test") || output.take() != "[INFO] [app] inner\nouter> test\n") return 6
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

    run(r"""
import std.io
import std.io.logging
import std.time
import std.text

var retained: log_record? = null
var calls = 0

fun main(): int {
    val out = string_buffer()
    val instance = logger("app", out) {
        retained = this
        calls += 1
        this.print(level, " [", name, "]", " 猫")
    }
    discard println(instance.debug, "ignored")
    if (calls != 0 || retained != null || out.size != 0) return 1
    discard print(instance.info, " one")
    val first = retained ?: return 2
    if (!first.finish().empty() || out.take() != "INFO [app] 猫 one") return 3
    discard first.print("reused")
    discard println(instance.warning, " two")
    if (out.take() != "WARNING [app] 猫 two\n" || calls != 2) return 4
    if (first.finish() != "reused") return 5
    val record = log_record("app", "INFO")
    for (var n: usize = 0; n < 70; n += 1) {
        val s = "x".repeat(n)
        if (!record.print("", s) || !record.print("猫")) return 6
        if (record.finish() != s + "猫" || !record.finish().empty()) return 7
    }
    val a = "x".repeat(1024)
    if (!record.print("start") || !record.print(a) || !record.print(42) || !record.print("猫")) return 8
    if (record.finish() != "start" + a + "42猫") return 9
    val bad = 0xc2 as char8
    val fresh = log_record("log", "DEBUG")
    if (!fresh.print("valid") || fresh.print(bad) || fresh.finish() != "valid") return 10
    if (!fresh.print("keep") || fresh.print(a, bad) || fresh.finish() != "keep") return 11
    if (!fresh.print(a) || !fresh.print(1.seconds) || fresh.finish() != a + "1s") return 12
    return 0
}
""")

    run(r"""
import std.io
import std.io.logging
import std.text

fun main(): int {
    val output = string_buffer()
    val invalid = 0xc2 as char8
    for (var n: usize = 1; n <= 34; n += 1) {
        val record = log_record("app", "INFO")
        if (!output.print("x") || !record.print("x")) return 1
        // A truncated sequence at any byte offset must leave the
        // previously accepted prefix intact.
        for (var i: usize = 0; i < n; i += 1) {
            val left = "a".repeat(i)
            val right = "b".repeat(n - i - 1)
            if (output.print(left, invalid, right) || output.size != 1) return 2
        }
        val text = "a".repeat(n)
        if (!output.print(text) || !record.print(text)) return 3
        if (output.take() != "x" + text || record.finish() != "x" + text) return 4
        val unicode = "水" + text
        if (!output.print(unicode) || !record.print(unicode)) return 5
        if (output.take() != unicode || record.finish() != unicode) return 6
    }
    return 0
}
""")

    run(r"""
import std.io
import std.io.logging
import std.text

fun main(): int {
    val output = string_buffer()
    for (var i: usize = 0; i <= 35; i += 1) {
        val label = "x".repeat(i)
        val log = logger(label, output) { this.print(name) }
        if (!print(log.info, "") || output.take() != label) return 1
        if (!output.print("begin") || !println(log.warning, "猫", 123)) return 2
        val snapshot = output.view()
        if (snapshot != "begin" + label + "猫123\n") return 3
        if (!println(log.info, -45) || output.take() != snapshot + label + "-45\n") return 4
        val unicode = logger(label, output) {
            this.print("水")
            this.print(name, "\0")
        }
        if (!print(unicode.info, "尾") || output.take() != "水" + label + "\0尾") return 5
    }
    return 0
}
""")
