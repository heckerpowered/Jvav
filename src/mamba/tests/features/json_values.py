"""Verify dynamic JSON, typed records and diagnostic locations."""


def verify(run, reject):
    run(r"""
import std.serialization.json
import std.io
struct user(val name: string, val age: int = 4)
fun main(): int {
    val root = json.object {
        field("success", true)
        array("users") {
            object { field("name", "Ada") }
        }
    }
    if (root.array("users").object(0).get<string>("name") != "Ada") return 1
    if (root.array("users").get<user>(0).age != 4) return 2
    if (json.encode(user("Bob", 5)) != "{\"name\":\"Bob\",\"age\":5}") return 3
    val parsed = json.parse("{\"users\":[{\"name\":\"\\uD83D\\uDE00\", \"age\":-42}],\"empty\":null}")
    if (format(parsed) != parsed.to_string()) return 11
    if (parsed.array("users").get<user>(0).name != "😀") return 4
    if (parsed.get<int?>("empty") != null) return 5
    if (json.decode<user>("{\"age\":3,\"name\":\"you\"}").age != 3) return 6
    try { discard json.decode<int>("2147483648"); return 7 } catch (json_error.overflow) {}
    try { discard json.parse("{\"a\":1,\"a\":2}"); return 8 } catch (json_error.duplicate_key) {}
    val reader = json_reader("{\"a\":[01]}")
    try { discard reader.parse(); return 9 } catch (json_error.invalid_syntax) {}
    if (reader.position != 7 || reader.path != "$.a[0]") return 10
    val bad = json_reader("{\"name\":\"Ada\",\"age\":true}")
    try { discard bad.decode<user>(); return 12 } catch (json_error.wrong_type) {}
    if (bad.path != "$.age" || bad.position != 20) return 13
    if (json.decode<uint64>("18446744073709551615") != uint64.max_value) return 14
    if (json.decode<int64>("-9223372036854775808") != int64.min_value) return 15
    try { discard json.decode<uint64>("18446744073709551616"); return 16 } catch (json_error.overflow) {}
    try { discard json.decode<uint64>("-1"); return 17 } catch (json_error.overflow) {}
    try { discard json.object { field("x", 1); field("x", 2) }; return 18 } catch (json_error.duplicate_key) {}
    if (json.parse("[1.25e-2]").to_string() != "[1.25e-2]") return 19
    return 0
}
""")
    reject("""
import std.serialization.json
fun unsupported(): string = json.encode(1.5)
""", "Unsupported JSON source type")
