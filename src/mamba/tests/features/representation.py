"""Representation traits, bit-preserving conversions and native unaligned access."""


def verify(run, reject):
    run("""
import std.type_traits
import std.concurrency.atomic
using small = int[1..9]
distinct Id = uint32
enum State { ready, running }
struct Pair(val x: uint16, val y: uint16)
struct Packet { var x: uint8 var y: uint32 }
struct BoolPair(val a: bool, val b: bool)
struct Custom { var n: int Custom(x: int) { n = x + 1 } }
struct Private { private var n: int }
struct Initialized(var n: int) { init { this.n = 42 } }
struct Managed(val name: string)
struct Borrow(mut ref n: int)
struct Drop { var n: int ~Drop() {} }
struct MoveOnly { var n: int MoveOnly(view other: MoveOnly) = delete }
fun main(): int {
    if (!is_trivially_relocatable<Packet>() || !is_trivially_relocatable<Id[2]>()) return 1
    if (is_trivially_relocatable<Drop>() || is_trivially_relocatable<Borrow>() || is_trivially_relocatable<Managed>()) return 2
    if (!is_trivially_relocatable<MoveOnly>() || is_trivially_copyable<MoveOnly>()) return 3
    if (!is_zero_initializable<int*>() || !is_zero_initializable<State>() || !is_zero_initializable<int?>()) return 4
    if (!is_zero_initializable<Packet>() || !is_zero_initializable<Pair[2]>() || !is_zero_initializable<BoolPair>()) return 5
    if (is_zero_initializable<Managed>() || is_zero_initializable<Custom>() || is_zero_initializable<Borrow>()) return 6
    if (!is_bit_castable<Pair, float>() || !is_bit_castable<uint32, Pair>()) return 7
    if (!is_bit_castable<bool, uint8>() || is_bit_castable<uint8, bool>()) return 8
    if (!is_bit_castable<State, int>() || is_bit_castable<int, State>()) return 9
    if (is_bit_castable<uint16, BoolPair>() || is_bit_castable<Packet, uint64>()) return 10
    if (is_bit_castable<int, Custom>() || is_bit_castable<Private, int>()) return 11
    if (is_bit_castable<uintptr, int*>() || is_bit_castable<int*, uintptr>()) return 12
    if (is_bit_castable<void, void>() || is_bit_castable<double, int>() || is_bit_castable<Managed, uint64>()) return 13
    if (is_bit_castable<int, small>() || is_zero_initializable<small>() || is_trivially_relocatable<small>()) return 14
    if (is_bit_castable<(int) -> int, (int) -> int>()) return 15
    if (is_always_lock_free<small>()) return 16
    if (!typeof(Pair).has_fieldwise_constructor || typeof(Initialized).has_fieldwise_constructor) return 17
    if (is_bit_castable<int, Initialized>() || is_zero_initializable<Initialized>()) return 18
    return 0
}
""")
    run("""
import std.memory

distinct Word = uint32
enum State { off, on }
struct Pair(val x: uint16, val y: uint16)
struct Record<T>(val a: T, val b: T)
noalloc fun decode(bits: uint64): double = bit_cast<double>(bits)
noalloc fun encode(number: double): uint64 = bit_cast<uint64>(number)
fun main(): int {
    if (encode(1.0) != 0x3ff0000000000000 || decode(encode(3.14)) != 3.14) return 1
    if (encode(-0.0) == encode(0.0)) return 2
    val nan: uint64 = 0x7ff8000000000042
    if (encode(decode(nan)) != nan) return 3
    val p = Pair(123, 456)
    val n = bit_cast<uint32>(p)
    val q = bit_cast<Pair>(n)
    if (q.x != 123 || q.y != 456) return 4
    if (bit_cast<Word>(n) != Word(n) || bit_cast<uint32>(Word(n)) != n) return 5
    if (bit_cast<int>(State.on) != 1 || bit_cast<uint8>(true) != 1) return 6
    val r = bit_cast<Record<uint16>>(n)
    if (r.a != p.x || r.b != p.y) return 7
    unsafe {
        val bits = bit_cast<uint8>(true)
        if (!bit_cast_unchecked<bool>(bits)) return 8
    }
    return 0
}
""")
    run("""
import std.memory
struct Triple(val x: uint32, val y: uint32, val z: uint32)
noalloc unsafe fun load(src: view uint8*): uint64 {
    unsafe { return read_unaligned<uint64>(src) }
}
noalloc unsafe fun store(dst: uint8*, value: uint64) {
    unsafe { write_unaligned(dst, value) }
}
fun main(): int {
    var bytes: uint8[17] = {}
    unsafe {
        val n: uint64 = 0x8070605040302010
        for constexpr (i in 0..<8) {
            bytes[i] = 42
            bytes[i+9] = 99
            store(&bytes[i+1], n)
            if (load(&bytes[i+1]) != n || bytes[i] != 42 || bytes[i+9] != 99) return 1
        }
        write_unaligned(&bytes[1], Triple(1,2,3))
        val t = read_unaligned<Triple>(&bytes[1])
        if (t.x != 1 || t.y != 2 || t.z != 3) return 2
        val v = read_unaligned<uint32>(&bytes[5])
        if (v != 2) return 3
        write_unaligned(&bytes[3], 1.0)
        if (read_unaligned<double>(&bytes[3]) != 1.0) return 4
    }
    return 0
}
""")
    prefix = "import std.memory\n"
    for source, target in (("double", "uint32"), ("uint8", "bool"), ("int", "State"), ("uint64", "Gap"),
                           ("uint64", "Owner"), ("uintptr", "int*"), ("int", "small"), ("int", "Checked")):
        reject(prefix + """
enum State { a, b }
struct Gap(val x: uint8, val y: uint32)
struct Owner(val value: string)
struct Checked { val x: int Checked(n: int) { x = n + 1 } }
using small = int[1..9]
""" + f"fun bad(value: {source}): {target} = bit_cast<{target}>(value)", "is_bit_castable")
    reject(prefix + "fun bad(n: uint8): bool = bit_cast_unchecked<bool>(n)", "unsafe")
    reject(prefix + "fun bad(n: uint64): int = unsafe bit_cast_unchecked<int>(n)", "sizeof")
    reject(prefix + "fun bad(p: view uint8*): uint32 = read_unaligned<uint32>(p)", "unsafe")
    reject(prefix + "fun bad(p: uint8*) { write_unaligned(p, 1) }", "unsafe")
    reject(prefix + "fun bad(p: view uint8*): string = unsafe read_unaligned<string>(p)", "byte_value")
    reject(prefix + "fun bad(p: uint8*, v: string) { unsafe { write_unaligned(p, v) } }", "byte_value")
