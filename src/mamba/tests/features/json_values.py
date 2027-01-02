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

    run(r"""
import std.serialization.json
import std.io

fun main(): int {
    val source = "[{\"key\":1,\"kid\":2},{\"key\":3,\"kid\":4},{\"key\":5,\"字\":6},{\"key\":7,\"\":8}]"
    val data = json.parse(source)
    if (data.to_string() != source || data.size != 4) return 1
    if (data.object(0).get<int>("key") != 1 || data.object(1).get<int>("kid") != 4) return 2
    if (data.object(2).get<int>("字") != 6 || data.object(3).get<int>("") != 8) return 3
    val nested = json_reader("{\"key\":{\"key\":0,\"kid\":1,\"k\\u0065y\":?}}")
    try { discard nested.parse(); return 4 } catch (json_error.duplicate_key) {}
    if (nested.path != "$.key.key") return 5
    val incorrect = json_reader("{\"key\":[{\"key\":0},{\"key\":null?}]}")
    try { discard incorrect.parse(); return 6 } catch (json_error.invalid_syntax) {}
    if (incorrect.path != "$.key[1].key") return 7
    return 0
}
""")

    run(r"""
import std.serialization.json
import std.text

fun main(): int {
    val doc = json.parse("{\"📦\\\"/\\\\\":[{},[],null,false,true,-0,6.020e+23,{\"\":\"这\\t是\\n测试\"}]}")
    if (doc.to_string() != "{\"📦\\\"/\\\\\":[{},[],null,false,true,-0,6.020e+23,{\"\":\"这\\u0009是\\u000a测试\"}]}") return 1
    val controls = "\"\\u0000\\u0001\\u0002\\u0003\\u0004\\u0005\\u0006\\u0007\\u0008\\u0009\\u000a\\u000b\\u000c\\u000d\\u000e\\u000f\\u0010\\u0011\\u0012\\u0013\\u0014\\u0015\\u0016\\u0017\\u0018\\u0019\\u001a\\u001b\\u001c\\u001d\\u001e\\u001f\""
    if (json.parse(controls).to_string() != controls) return 2
    val content = "x🦊".repeat(1024)
    val records = json.array {
        add(content)
        add("")
        add(-4)
        add(false)
    }
    val before = records.to_string()
    if (before != "[\"" + content + "\",\"\",-4,false]") return 3
    if (records.to_string() != before || json.parse(before).get<string>(0) != content) return 4
    if (json.array {}.to_string() != "[]" || json.object {}.to_string() != "{}") return 5
    for (var i: usize = 0; i < 33; i += 1) {
        val lead = "a".repeat(i)
        val value = lead + "🖋\n\"\\尾" + lead
        val encoded = json.encode(value)
        if (encoded != "\"" + lead + "🖋\\u000a\\\"\\\\尾" + lead + "\"") return 6
        if (json.parse(encoded).to_string() != encoded) return 7
    }
    return 0
}
""")

    run(r"""
import std.serialization.json
import std.memory

fun main(): int {
    val raw = "[-0,0,-123456789012345678,999999999999999999,1000000000000000000,1.00,2E+3,-0.0]"
    val numbers = json.parse(raw)
    if (numbers.to_string() != raw || numbers.at(2).offset != 6) return 1
    if (bit_cast<uint64>(numbers.get<double>(0)) != (0x8000000000000000 as uint64)) return 2
    if (numbers.get<int64>(2) != -123456789012345678 || numbers.get<int64>(3) != 999999999999999999) return 3
    if (numbers.get<int64>(4) != 1000000000000000000 || numbers.get<double>(6) != 2000.0) return 4
    val made = json.array {
        add(int.min_value)
        add(int.max_value)
        add(int64.min_value)
        add(int64.max_value)
        add(uint64.max_value)
        add(0)
    }
    if (made.to_string() != "[-2147483648,2147483647,-9223372036854775808,9223372036854775807,18446744073709551615,0]") return 5
    if (made.get<int>(0) != int.min_value || made.get<int64>(2) != int64.min_value) return 6
    if (made.get<uint64>(3) != int64.max_value as uint64 || made.get<uint64>(4) != uint64.max_value) return 7
    if (made.get<double>(1) != 2147483647.0 || made.get<float>(5) != 0.0F) return 8
    if (made.at(1).offset != 0 || made.at(5).to_string() != "0") return 9
    try { discard made.get<uint64>(0); return 10 } catch (json_error.overflow) {}
    try { discard numbers.get<int>(3); return 11 } catch (json_error.overflow) {}
    try { discard numbers.get<int64>(5); return 12 } catch (json_error.wrong_type) {}
    try { discard json.parse("01"); return 13 } catch (json_error.invalid_syntax) {}
    try { discard json.parse("-"); return 14 } catch (json_error.invalid_syntax) {}
    try { discard json.parse("10e-"); return 15 } catch (json_error.invalid_syntax) {}
    val doc = json.parse(" \n { \"rows\" : [ 0, \t -8 , -0.2e2 ] } \r ")
    if (doc.array("rows").get<int>(1) != -8 || doc.array("rows").get<double>(2) != -20.0) return 16
    val bad = json_reader("[0,1, {\"key\" : 1.  }]")
    try { discard bad.parse(); return 17 } catch (json_error.invalid_syntax) {}
    if (bad.path != "$[2].key" || bad.position != 17) return 18
    return 0
}
""")

    run(r"""
import std.serialization.json
import std.io
import std.text

private fun select_row(): json_value {
    val record = "{\"user\":1,\"size\":12,\"ok\":false,\"label\":\"猫\",\"aa\":4,\"ab\":5,\"ac\":6,\"ad\":7}"
    val text = format("[", record, (",\n" + record).repeat(37), "]")
    val reader = json_reader(text)
    val root = reader.parse()
    if (reader.position != text.size()) throw json_error.invalid_syntax
    return root.object(25)
}

fun main(): int {
    // A selected subtree owns both its keys and its values after the
    // reader and the last caller reference to the input have gone away.
    val row = select_row()
    if (row.get<string>("label") != "猫" || row.get<bool>("ok")) return 1
    if (row.get<int>("size") != 12 || row.get<int>("user") != 1) return 2
    if (row.get<int>("aa") != 4 || row.get<int>("ad") != 7 || row.contains("ae")) return 3
    for (var n: usize = 63; n <= 65; n += 1) {
        val k = "q".repeat(n)
        val data = format("{\"", k, "\":-0,\"\":1,\"x\":2,\"é\":false}")
        if (json.parse(data).to_string() != data) return 4
        val duplicate = json_reader(format("[", data, ",{\"", k, "\":1,\"", k, "\" ?}]"))
        try { discard duplicate.parse(); return 5 } catch (json_error.duplicate_key) {}
        if (duplicate.path != "$[1]." + k) return 6
    }
    val bad = json_reader(format(" \t", "[{\"n\": ", "12.5e+}]\r\n"))
    try { discard bad.parse(); return 7 } catch (json_error.invalid_syntax) {}
    if (bad.path != "$[0].n" || bad.position != 15) return 8
    val parsed = json.parse(format(" \t", "[1,\n-2,", "3.5E2, true, null] \r"))
    if (parsed.to_string() != "[1,-2,3.5E2,true,null]") return 9
    val wide = string_buffer()
    discard wide.print("{\"k0\":0")
    for (var i = 1; i <= 128; i += 1) discard wide.print(",\"k", i, "\":", i)
    val root = json.parse(wide.to_string() + "}")
    if (root.size != 129 || root.contains("k129")) return 10
    for (var i = 128; i >= 0; i -= 1) {
        if (root.get<int>(format("k", i)) != i) return 11
    }
    val again = json_reader(wide.take() + ",\"k32\":?}")
    try { discard again.parse(); return 12 } catch (json_error.duplicate_key) {}
    if (again.path != "$.k32") return 13
    return 0
}
""")

    run(r"""
import std.serialization.json
import std.io

fun read_child(count: int): json_value {
    val parent = json.object {
        array("rows") {
            object {
                for (var i = 0; i < count; i += 1) field(format("key", i), i)
                field("末尾", "值")
                field("zero", 0)
            }
        }
    }
    return parent.array("rows").object(0)
}

fun main(): int {
    for (var n = 0; n <= 65; n += 1) {
        val child = read_child(n)
        val parsed = json.parse(child.to_string())
        for (var j = 0; j < n; j += 1) {
            val key = format("key", j)
            if (child.get<int>(key) != j || parsed.at(key).get<int>() != j) return 1
            if ((parsed.find<int>(key) ?: -1) != j) return 2
        }
        if (child.get<string>("末尾") != "值" || parsed.get<string>("末尾") != "值") return 3
        if (child.get<int>("zero") != 0 || child.find<int>("missing") != null) return 4
        try { discard child.array("末尾"); return 5 } catch (json_error.wrong_type) {}
        try { discard child.object("absent"); return 6 } catch (json_error.missing) {}
    }
    val values = json.parse("{\"values\":[0, null, 256, [1], {\"a\":2}]}").array("values")
    if (values.get<int?>(1) != null || values.array(3).get<int>(0) != 1) return 7
    if (values.object(4).get<int>("a") != 2) return 8
    try { discard values.get<uint8>(2); return 9 } catch (json_error.overflow) {}
    try { discard values.get<int>("x"); return 10 } catch (json_error.wrong_type) {}
    try { discard values.object(0); return 11 } catch (json_error.wrong_type) {}
    try { discard values.array(5); return 12 } catch (json_error.missing) {}
    return 0
}
""")

    run(r"""
import std.serialization.json
import std.memory

fun main(): int {
    val values = json.parse("[16777217,16777219,9007199254740993,-9223372036854775808,-0.0,1.000000059604644775390626,5e-324,1e309]")
    if (values.get<float>(0) != 16777216.0F || values.get<float>(1) != 16777220.0F) return 1
    if (values.get<double>(2) != 9007199254740992.0 || values.get<double>(3) != -9223372036854775808.0) return 2
    if (bit_cast<uint64>(values.get<double>(4)) != 0x8000000000000000 as uint64) return 3
    if (bit_cast<uint32>(values.get<float>(5)) != 0x3f800001) return 4
    if (bit_cast<uint64>(values.get<double>(6)) != 1) return 5
    try { discard values.get<double>(7); return 6 } catch (json_error.overflow) {}
    return 0
}
""")
