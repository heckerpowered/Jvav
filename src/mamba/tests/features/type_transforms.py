"""Reflected type aliases and library transformations."""


def verify(run, reject):
    run("""
import std.type_traits
distinct page_id = uintptr
enum state { ready, done }
using raw = typeof(page_id).underlying_type
using inferred = typeof(1 + 2)
using item<T> = typeof(T).element_type
using raw_item<T> = typeof(T).element_type.underlying_type
using first = item<page_id[8]>
using result = raw_item<page_id*>
fun main(): int {
    if (!is_same<raw, uintptr>() || !is_same<inferred, int>()) return 1
    if (!is_same<first, page_id>() || !is_same<result, uintptr>()) return 2
    if (!is_same<underlying_type<page_id>, uintptr>() || !is_same<underlying_type<state>, int>()) return 3
    if (!is_same<element_type<int[8]>, int>() || !is_same<element_type<int[]>, int>()) return 4
    if (!is_same<element_type<page_id?>, page_id>()) return 5
    return 0
}
""")
    run("""
import std.type_traits
using a = make_unsigned<int32>
using b = remove_pointer<int*>
using c = conditional<true, int, bool>
using d = common_type<int8, int>
fun main(): int {
    if (!is_same<a, uint32>() || !is_same<b, int>() || !is_same<c, int>() || !is_same<d, int>()) return 1
    if (!is_same<make_signed<uint64>, int64>() || !is_same<make_unsigned<uint16>, uint16>()) return 2
    if (!is_same<make_signed<ubitint(13)>, bitint(13)>() || !is_same<make_unsigned<bitint(23)>, ubitint(23)>()) return 3
    if (!is_same<conditional<false, int, bool>, bool>()) return 4
    if (!is_same<common_type<int, double>, double>() || !is_same<common_type<bool, bool>, bool>()) return 5
    return 0
}
""")
    run("""
import std.type_traits
distinct tag = int
fun deduce<T>(value: add_pointer<T>): bool = is_same<T, int>()
fun select<T>(value: T, other: element_type<T>): element_type<T> = other
fun main(): int {
    if (!is_same<remove_pointer<view int*>, int>() || !is_same<remove_pointer<int>, int>()) return 1
    if (!is_same<remove_pointer<int**>, int*>() || !is_same<remove_pointer<tag?>, tag?>()) return 2
    if (!is_same<remove_optional<tag?>, tag>() || !is_same<remove_optional<int*>, int*>()) return 3
    if (!is_same<remove_optional<int>, int>() || !is_same<add_optional<tag>, tag?>()) return 4
    val p = null as int*
    if (!deduce(p) || select(p, 7) != 7) return 5
    return 0
}
""")
    run(["""
namespace device
distinct port<T> = uint16
using serial = port<uint8>
using word = typeof(serial).underlying_type
using choose<val Flag: bool, T, U> = U
using choose<true, T, U> = T
using storage<T> = choose<typeof(T).is_distinct, typeof(T).underlying_type, int>
""", """
import std.type_traits
import device
fun main(): int {
    if (!is_same<word, uint16>() || !is_same<storage<serial>, word>()) return 1
    return 0
}
"""])
    run("""
import std.type_traits
using identity<T> = typeof(T)
using nested<T> = conditional<false, int, conditional<true, T, typeof(T)>>
using bytes<T> = uint8[typeof(T).extent]
fun echo<T>(x: identity<T>): T = x
fun main(): int {
    if (echo(7) != 7 || !is_same<nested<bool>, bool>()) return 1
    if (!is_same<bytes<int[5]>, uint8[5]>()) return 2
    return 0
}
""")
    run("""
import std.type_traits
class Base(val n: int)
class Derived(n: int) : Base(n)
using Parent = typeof(Derived).base
distinct cell<T> = bitint(13)
using word<T> = make_unsigned<underlying_type<cell<T>>>
using raw<T> = make_unsigned<typeof(T).underlying_type>
using U = word<uint8>
using V = raw<cell<uint8>>
fun main(): int {
    if (!is_same<Parent, Base>()) return 1
    if (!is_same<U, ubitint(13)>() || !is_same<V, U>()) return 2
    return 0
}
""")
    for rhs in ["typeof(int).size", "typeof(int).kind", "typeof(int).copy_constructor", "typeof(int).element_type", "typeof(Bad)"]:
        reject("using Bad = " + rhs, "invalid reflection property or operation")
    for rhs in ["underlying_type<int>", "element_type<bool>", "make_signed<float>", "common_type<bool, int>"]:
        reject("import std.type_traits\nusing Bad = " + rhs, "unknown type")
    reject("using R = int[1..8]\nusing A = typeof(R)\nfun bad(): A = 9", "range R")
    reject("using A = typeof(view int*)\nfun bad(p: A): int* = p", "got view int*")
