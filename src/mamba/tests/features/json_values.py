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
    run(r"""
import std.io
import std.memory
import std.serialization.json
struct sample(val a: float, val b: double)
fun main(): int {
    val x = json.decode<sample>("{\"a\":-0.25,\"b\":1.25e+3}")
    if (x.a != -0.25F || x.b != 1250.0) return 1
    if (json.encode(x.a) != "-0.25" || json.encode(0.1) != "0.1") return 2
    val y = json.decode<sample>(json.encode(x))
    if (x.a != y.a || x.b != y.b) return 3
    val root = json.parse("{\"user\":{\"id\":7},\"value\":null}")
    if ((root.find_object("user")?.find<int>("id") ?: 0) != 7) return 7
    if (root.find<int>("absent").has_value || root.find_array("absent").has_value) return 8
    if (!root.find<int?>("value").has_value || root.find<int?>("value")!!.has_value) return 9
    try { discard root.find<int>("user"); return 10 } catch (json_error.wrong_type) {}
    try { discard root.find_array("user"); return 11 } catch (json_error.wrong_type) {}
    if (json.encode(json.decode<double>("-0.0")) != "-0") return 12
    if (json.decode<double>("9007199254740993") != 9007199254740992.0) return 13
    try { discard json.encode(bit_cast<double>(0x7ff0000000000000 as uint64)); return 14 } catch (json_error.overflow) {}
    if (json.decode<double>("5e-324") != bit_cast<double>(1 as uint64)) return 4
    if (json.decode<double>("1.7976931348623157e308") != 1.7976931348623157e308) return 5
    try { discard json.decode<double>("1e309"); return 6 } catch (json_error.overflow) {}
    return 0
}
""")

    run(r"""
import std.serialization.json
import std.io
fun main(): int {
    val root = json.object {
        for (var i = 0; i < 130; i += 1) field(format("k", i), i)
    }
    val encoded = root.to_string()
    val obj = json.parse(encoded)
    if (obj.to_string() != encoded || obj.size != 130) return 1
    for (var i = 0; i < 130; i += 1) {
        val key = format("k", i)
        if (!obj.contains(key) || obj.get<int>(key) != i || (obj.find<int>(key) ?: -1) != i) return 2
    }
    if (obj.find<int>("missing").has_value) return 3
    val duplicate = json_reader(format("{\"a\":[", encoded.slice(0, encoded.size() - 1), ",\"\\u006b15\":0}]}"))
    try { discard duplicate.parse(); return 4 } catch (json_error.duplicate_key) {}
    if (duplicate.path != "$.a[0].k15") return 5
    val invalid = json_reader("{\"a\":[true,{\"b\":[1,2,\"\\z\"]}]}")
    try { discard invalid.parse(); return 6 } catch (json_error.invalid_syntax) {}
    if (invalid.path != "$.a[1].b[2]") return 7
    val names = json.parse("{\"\":1,\"a\":2,\"a\\u0000\":3,\"猫\":4}")
    if (names.get<int>("") != 1 || names.get<int>("a") != 2 || names.get<int>("猫") != 4) return 8
    if (names.get<int>(json.decode<string>("\"a\\u0000\"")) != 3) return 9
    return 0
}
""")
    run(r"""
import std.memory
import std.serialization.json
fun main(): int {
    if (json.encode(bit_cast<double>(1 as uint64)) != "5e-324") return 1
    if (json.encode(bit_cast<double>(0x000fffffffffffff as uint64)) != "2.225073858507201e-308") return 2
    if (json.encode(bit_cast<double>(0x0010000000000000 as uint64)) != "2.2250738585072014e-308") return 3
    if (json.encode(bit_cast<double>(0x7fefffffffffffff as uint64)) != "1.7976931348623157e308") return 4
    if (json.encode(bit_cast<float>(1 as uint32)) != "1e-45") return 5
    if (json.encode(bit_cast<float>(0x7f7fffff as uint32)) != "3.4028235e38") return 6
    if (json.encode(bit_cast<float>(0x80000000 as uint32)) != "-0") return 7
    if (json.encode(bit_cast<double>(0x3fefffffffffffff as uint64)) != "0.9999999999999999") return 8
    if (json.encode(bit_cast<double>(0x3ff0000000000001 as uint64)) != "1.0000000000000002") return 9
    if (json.encode(bit_cast<double>(0x4370000000000000 as uint64)) != "72057594037927940") return 10
    if (json.encode(bit_cast<double>(0x4370000000000001 as uint64)) != "72057594037927950") return 11
    if (json.encode(1e-6) != "0.000001" || json.encode(1e-7) != "1e-7") return 12
    if (json.encode(1e20) != "100000000000000000000" || json.encode(1e21) != "1e21") return 13
    try { discard json.encode(bit_cast<float>(0x7fc00001 as uint32)); return 14 } catch (json_error.overflow) {}
    return 0
}
""")
