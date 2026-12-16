public class Check {
    private static int count;

    private static void check(boolean value) {
        if (!value) throw new AssertionError("Check " + (count + 1));
        ++count;
    }

    public static void main(String[] args) {
        double nan = Double.NaN;
        check(Calc.current() == 11);
        check(Calc.other() == 17);
        Calc.reset();
        check(!Calc.test(false, false) && Calc.current() == 0);
        check(Calc.test(true, false) && Calc.current() == 1);
        check(Calc.test(false, true) && Calc.current() == 1);
        check(Calc.next() == 2);
        check(Calc.sum(100) == 5050);
        check(Calc.scale(1.5, 4) == 4);
        check(Calc.factorial(7) == 5040);
        check(Calc.bits(3) == 5);
        check(Calc.ordered(1, 2) && Calc.different(1, 2));
        check(!Calc.ordered(nan, 2) && Calc.different(nan, 2));
        check(Calc.same("abc") && !Calc.same("xyz"));
        check(Calc.label("!").equals("Hi 🐍!"));
        check(Calc.std_int_to_string(-2147483648).equals("-2147483648"));
        check(Calc.std_int_to_string(2147483647).equals("2147483647"));
        check(Calc.std_int_to_string(0).equals("0"));
        check(Calc.wide(1) == 275);
        check(Calc.far(1) == 2501 && Calc.far(0) == 0);
        check(Calc.chars().equals("Hello\0世界𐐀"));
        System.out.println("JVM passed " + count);
    }
}
