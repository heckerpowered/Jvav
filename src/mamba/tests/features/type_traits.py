"""Compile-time type descriptors, lifetime operations and representation queries."""


def verify(run, reject):
    reject("import std.meta\nfun bad(): bool = is_same<int, int>()", "undeclared function 'is_same'")
    reject("import std.type_traits\nfun bad(): int = pack_size<int>()", "undeclared function 'pack_size'")
    run("""
import std.meta
fun main(): int {
    if (pack_size<int, bool, int>() != 3 || pack_size() != 0) return 1
    if (type_count<int, int, bool, int>() != 2 || type_index<bool, int, bool>() != 1) return 2
    if (type_count<int>() != 0 || type_index<int>() != -1) return 3
    if (value_sum<1, 2, 3>() != 6 || value_product<2, 3, 4>() != 24) return 4
    return 0
}
""")
    run("""
import std.type_traits
import std.meta
distinct Id = uint32
fun main(): int {
    if (!is_one_of<Id, int, Id>() || is_one_of<Id, uint32>() || is_one_of<Id>()) return 1
    if (!is_same<int, int32>() || type_count<Id, Id, uint32>() != 1) return 2
    return 0
}
""")
    run("""
import std.type_traits
distinct port<T> = uint16
using serial = port<uint8>
enum state { ready, done }
fun expression(flag: bool): bool {
    var n = 0
    val pointer = &n
    return typeof(flag ? *pointer : 0) == typeof(int)
}
fun main(): int {
    constexpr val t = typeof(serial)
    if (!t.is_distinct || !is_scalar<t>() || is_integer<t>()) return 1
    if (!is_same<t.underlying_type, uint16>() || is_same<t, uint16>()) return 2
    if (t.template_arguments.length != 1) return 3
    for constexpr (arg in t.template_arguments) {
        if (!is_same<arg, uint8>()) return 4
    }
    if (!is_same<typeof(serial*).element_type, serial>()) return 5
    if (typeof(serial[3]).extent != 3 || !is_fixed_array<serial[3]>()) return 6
    if (typeof(serial?).element_type != t || !is_optional<serial?>()) return 7
    if (typeof(state).underlying_type != typeof(int) || !is_enum<state>()) return 8
    if (!is_function<(serial) -> serial>() || !is_pointer<serial*>()) return 9
    if (!is_signed<int8>() || !is_unsigned<uint64>() || !is_character<char>()) return 10
    if (!is_void<void>() || is_trivially_copyable<void>()) return 11
    if (!expression(true)) return 12
    if (!is_one_of<serial, port<uint8>, port<uint16>>()) return 13
    return 0
}
""")
    run("""
import std.type_traits
struct Deleted { var n: int Deleted(view other: Deleted) = delete }
struct Outer { private var value: Deleted }
struct Defaulted { var n: int Defaulted(view other: Defaulted) = default }
struct Explicit { var n: int explicit Explicit(view other: Explicit) = default }
struct Embedded { var item: Explicit }
struct Custom { var n: int Custom(view other: Custom) { this.n = other.n } }
struct NoMove { var n: int NoMove(move other: NoMove) = delete }
struct Drop { var n: int ~Drop() {} }
struct Nested { private var value: Drop }
class Object(val n: int)
struct Shared { private var value: Object }
struct Borrow(mut ref n: int)
fun main(): int {
    if (!typeof(Outer).copy_constructor.is_deleted || is_copy_constructible<Outer>()) return 1
    constexpr val copy = typeof(Defaulted).copy_constructor
    if (copy.is_implicit || !copy.is_defaulted || !copy.is_trivial || copy.declaring_type != typeof(Defaulted)) return 2
    if (!is_copy_constructible<Custom>() || is_trivially_copyable<Custom>()) return 3
    if (is_move_constructible<NoMove>() || is_trivially_move_constructible<NoMove>()) return 4
    if (!typeof(Nested).destructor.is_implicit || is_trivially_destructible<Nested>()) return 5
    if (typeof(Drop).destructor.is_implicit || !typeof(Drop).copy_constructor.is_deleted) return 6
    if (!is_class<Object>() || is_trivially_copyable<Shared>() || !is_trivially_copyable<Object*>()) return 7
    if (!typeof(Borrow).contains_reference || is_trivially_copyable<Borrow>()) return 8
    for constexpr (field in typeof(Borrow).fields) {
        if (!field.is_reference) return 9
    }
    if (is_trivially_copyable<string>() || is_trivially_destructible<int[]>()) return 10
    if (!typeof(Explicit).copy_constructor.is_explicit || !is_trivially_copy_constructible<Explicit>()) return 11
    if (is_copy_constructible<Embedded>() || is_trivially_copy_constructible<Embedded>()) return 12
    return 0
}
""")
    run("""
import std.type_traits
struct Pair { var a: int16 var b: int16 }
struct Gap { var a: uint8 var b: uint32 }
struct Tail { var a: uint32 var b: uint8 }
struct Nested { private var data: Tail[2] }
pack(1) struct Packed { var a: uint8 var b: uint32 }
struct Empty {}
union Word { var a: int var b: int16 }
enum Mixed { empty, some(int) }
enum Same { left(int), right(int) }
fun main(): int {
    if (has_padding<Pair>() || !has_unique_object_representations<Pair[2]>()) return 1
    if (!is_standard_layout<Gap>() || !is_trivially_copyable<Gap>() || !has_padding<Gap>()) return 2
    if (!has_padding<Nested>() || has_padding<Packed>() || has_padding<Empty>()) return 3
    for constexpr (field in typeof(Gap).all_fields) {
        if constexpr (field.name == "b") { if (field.offset != 4) return 4 }
    }
    if (!has_padding<ubitint(24)>() || has_padding<uint16>() || !has_padding<int?>()) return 5
    if (has_unique_object_representations<double>() || !is_trivially_copyable<double>()) return 6
    if (!is_union<Word>() || !has_padding<Word>()) return 7
    if (!has_padding<Mixed>() || has_padding<Same>() || typeof(Same).variants.length != 2) return 8
    return 0
}
""")
    run(["""
namespace model
struct Word { var a: uint16 var b: uint16 }
struct Record { private var data: Word }
""", """
import std.type_traits
import model
concept Plain<T> = is_trivially_copyable<T>() && !has_padding<T>()
fun accept<T: Plain<T>>(x: T): int = 42
consteval fun check_fields<T>(): bool {
    for constexpr (field in typeof(T).all_fields) {
        if constexpr (!is_standard_layout<field.type>()) return false
    }
    return true
}
fun main(): int {
    if constexpr (!check_fields<Record>()) return 1
    if constexpr (!has_unique_object_representations<Record>()) return 2
    return accept(Word(1, 2)) - 42
}
"""])
    for query in ("typeof(int).underlying_type", "typeof(int).element_type", "typeof(int).extent",
                  "typeof(void).destructor", "typeof(int).copy_constructor.size"):
        reject("fun bad() { constexpr val t = " + query + " }", "invalid reflection property")
    reject("import std.type_traits\nfun bad(): bool = is_scalar<typeof(int).copy_constructor>()", "invalid reflection property")
    reject("import std.type_traits\nstruct S { var i: int }\nfun bad() { for constexpr (f in typeof(S).fields) { discard is_scalar<f>() } }", "invalid reflection property")
