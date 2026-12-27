using System;
using System.Reflection;
using System.Runtime.CompilerServices;

foreach (var method in typeof(Calc).GetMethods(BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic)) {
    RuntimeHelpers.PrepareMethod(method.MethodHandle);
}

int count = 0;
void Check(bool value) {
    if (!value) throw new Exception($"Check {count + 1}");
    ++count;
}

double nan = double.NaN;
Check(Calc.closure_sum(20, 21) == 42);
Check(BitConverter.DoubleToInt64Bits(Calc.closure_double(-0.0)) == long.MinValue);
Check(double.IsNaN(Calc.closure_double(nan)));
Check(Calc.current() == 11);
Check(Calc.other() == 17);
Calc.reset();
Check(!Calc.test(false, false) && Calc.current() == 0);
Check(Calc.test(true, false) && Calc.current() == 1);
Check(Calc.test(false, true) && Calc.current() == 1);
Check(Calc.next() == 2);
Check(Calc.sum(100) == 5050);
Check(Calc.range_digits() == 345 && Calc.current() == 4);
Check(Calc.range_count(4, 3) == 0);
Check(Calc.range_count(int.MaxValue - 1, int.MaxValue) == 2);
Check(Calc.wrap_byte(255) == 0);
Check(Calc.invert_byte(0) == 255 && Calc.invert_byte(128) == 127);
Check(Calc.shared_bytes(0) == 0 && Calc.shared_bytes(8) == 1);
Check(Calc.extend(-128) == -128L);
Check(Calc.unsigned_half(ulong.MaxValue) == long.MaxValue);
Check(Calc.complement(4095) == -4096);
Check(Calc.shifted(-8, 14) == -4);
Check(Calc.shifted(-4096, -1) == -1);
Check(Calc.shifted_unsigned(4096, ulong.MaxValue) == 1024);
Check(Calc.rotate_part(ulong.MaxValue, -1) == 1);
Check(Calc.field(0xABC000000000L) == 0xBC);
Check(Calc.sign_extend(255) == -1L);
Check(Calc.quotient(long.MinValue, -1) == long.MinValue);
Check(Calc.residue(long.MinValue, -1) == 0);
Check(Calc.residue(-17, 5) == -2);
Check(Calc.unsigned_residue(ulong.MaxValue, 7) == 1);
Check(Calc.update_bits(255, 9) == 1);
try {
    Calc.residue(5, 0);
    throw new Exception("remainder by zero");
} catch (DivideByZeroException) {
    ++count;
}
Check(Calc.scale(1.5, 4) == 4);
Check(Calc.affine(3) == 5);
Check(Calc.factorial(7) == 5040);
Check(Calc.bits(3) == 5);
Check(Calc.sized(4) == 49 && Calc.square(5) == 25);
Check(Calc.pick(0, 1) == 124 && Calc.pick(1, 2) == 150);
Check(Calc.mixed(uint.MaxValue, 0) == 4294967295L && Calc.mixed(0, 1) == -1);
Check(Calc.message("Jvav", 1).Equals("Jvav!"));
Check(Calc.pick(0, 2) == -1 && Calc.pick(-1, 0) == -1 && Calc.pick(2, 0) == -1 && Calc.pick(1, -1) == -1);
Check(typeof(Calc).GetMethod("power_of_two", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic) == null);
Check(Calc.ordered(1, 2) && Calc.different(1, 2));
Check(!Calc.ordered(nan, 2) && Calc.different(nan, 2));
Check(Calc.same("abc") && !Calc.same("xyz"));
Check(Calc.label("!").Equals("Hi 🐍!"));
Check(Calc.std_int_to_string(-2147483648).Equals("-2147483648"));
Check(Calc.std_int_to_string(2147483647).Equals("2147483647"));
Check(Calc.std_int_to_string(0).Equals("0"));
Check(Calc.wide(1) == 275);
Check(Calc.far(1) == 2501 && Calc.far(0) == 0);
Check(Calc.chars().Equals("Hello\0世界𐐀"));
Check(Calc.mix_f32(2.0f, (short) 39) == 42.0f);
Check(Calc.guarded_f32(39, 3.0f) == 42.0f && Calc.guarded_f32(-1, 42.0f) == 42.0f);
Check(Calc.exact_f64(9007199254740994L) == 9007199254740994.0);
Check(Calc.constant_exit() == 42);
Check(Calc.widen_f32(1.5f) == 1.75);
Check(!Calc.ordered_f32(float.NaN, 1f));
Check(Calc.at_f32(42.25f) == 42.25f);
Check(Calc.to_int(double.PositiveInfinity) == int.MaxValue);
Check(Calc.to_int(double.NegativeInfinity) == int.MinValue);
Check(Calc.to_int(nan) == 0 && Calc.to_int(-3.75) == -3);
Check(Calc.to_u64(double.PositiveInfinity) == ulong.MaxValue);
Check(Calc.to_u64(9223372036854775808.0) == 1UL << 63);
Check(Calc.to_u64(-1.0) == 0 && Calc.to_u64(nan) == 0);
Check(Calc.from_u64(ulong.MaxValue) == 18446744073709551616.0);
Check(Calc.from_i64(16777217L) == 16777216f);
Check(Calc.checked_int(42f)[0] == 42);
Check(Calc.checked_int(42.5f).Length == 0 && Calc.checked_int(float.NaN).Length == 0);
Check(Calc.checked_float(16777217).Length == 0 && Calc.checked_float(16777218)[0] == 16777218f);
Check(float.IsNaN(Calc.checked_real(nan)[0]) && Calc.checked_real(0.1).Length == 0);
Check(Calc.checked_long(ulong.MaxValue).Length == 0 && Calc.checked_long(1UL << 63)[0] == 9223372036854775808.0);
Check(Calc.checked_byte(255) == 255 && Calc.checked_byte(256) == 0 && Calc.checked_byte(-1) == 0);
Check(Calc.checked_bits(-4096) == -4096 && Calc.checked_bits(-4097) == 0 && Calc.checked_bits(4096) == 0);
Check(Calc.present_int(Calc.make_int(1)) && !Calc.present_int(Calc.make_int(-1)));
Check(Calc.fallback(Calc.make_int(-1)) == 42 && Calc.fallback(Calc.make_int(4)) == 4);
Check(Calc.attempt_float(Calc.checked_float(16777217)) == 3.5f && Calc.attempt_float(Calc.checked_float(42)) == 42f);
Check(Calc.attempt_void(Calc.make_int(42)) == 42 && Calc.attempt_void(Calc.make_int(-1)) == -1);
Check(Calc.must_int(Calc.make_int(-1)) == 7 && Calc.must_int(Calc.make_int(41)) == 42);
Check(Calc.nested_optional(Calc.make_int(-1))[0].Length == 0);
Check(Calc.find_value(2).Length == 0 && Calc.find_value(8)[0] == 4);
Check(Calc.value_loop(41) == 42 && Calc.value_loop(-1) == 4);
Check(Calc.return_or_left(Calc.make_int(41)) == 42 && Calc.return_or_left(Calc.make_int(-1)) == 7);
Check(Calc.value_block(10) == 42 && Calc.value_block(-1) == 0);
Check(Calc.expression_exit(Calc.make_int(-1)) == 42 && Calc.expression_exit(Calc.make_int(7)) == 7);
Check(Calc.only_exits(true) == 42 && Calc.only_exits(false) == 17);
Check(Calc.nested_continue() == 9);
Check(Calc.value_or_return(true) == 42 && Calc.value_or_return(false) == 17);
Console.WriteLine($"CLR passed {count}");
