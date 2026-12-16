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
Check(Calc.current() == 11);
Check(Calc.other() == 17);
Calc.reset();
Check(!Calc.test(false, false) && Calc.current() == 0);
Check(Calc.test(true, false) && Calc.current() == 1);
Check(Calc.test(false, true) && Calc.current() == 1);
Check(Calc.next() == 2);
Check(Calc.sum(100) == 5050);
Check(Calc.scale(1.5, 4) == 4);
Check(Calc.factorial(7) == 5040);
Check(Calc.bits(3) == 5);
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
