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
Console.WriteLine($"CLR passed {count}");
