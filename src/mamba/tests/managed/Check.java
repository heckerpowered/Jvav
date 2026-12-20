public class Check {
    private static int count;

    private static void check(boolean value) {
        if (!value) throw new AssertionError("Check " + (count + 1));
        ++count;
    }

    public static void main(String[] args) {
        double nan = Double.NaN;
        check(Calc.closure_sum(20, 21) == 42);
        check(Double.doubleToRawLongBits(Calc.closure_double(-0.0)) == Long.MIN_VALUE);
        check(Double.isNaN(Calc.closure_double(nan)));
        check(Calc.current() == 11);
        check(Calc.other() == 17);
        Calc.reset();
        check(!Calc.test(false, false) && Calc.current() == 0);
        check(Calc.test(true, false) && Calc.current() == 1);
        check(Calc.test(false, true) && Calc.current() == 1);
        check(Calc.next() == 2);
        check(Calc.sum(100) == 5050);
        check(Calc.range_digits() == 345 && Calc.current() == 4);
        check(Calc.range_count(4, 3) == 0);
        check(Calc.range_count(Integer.MAX_VALUE - 1, Integer.MAX_VALUE) == 2);
        check(Calc.wrap_byte(255) == 0);
        check(Calc.extend((byte) -128) == -128L);
        check(Calc.unsigned_half(-1L) == Long.MAX_VALUE);
        check(Calc.complement(4095) == -4096);
        check(Calc.shifted(-8, 14) == -4);
        check(Calc.shifted(-4096, -1) == -1);
        check(Calc.shifted_unsigned(4096, -1L) == 1024);
        check(Calc.rotate_part(-1L, -1) == 1);
        check(Calc.field(0xABC000000000L) == 0xBC);
        check(Calc.sign_extend(255) == -1L);
        check(Calc.quotient(Long.MIN_VALUE, -1) == Long.MIN_VALUE);
        check(Calc.residue(Long.MIN_VALUE, -1) == 0);
        check(Calc.residue(-17, 5) == -2);
        check(Calc.unsigned_residue(-1L, 7) == 1);
        check(Calc.update_bits(255, 9) == 1);
        try {
            Calc.residue(5, 0);
            throw new AssertionError("remainder by zero");
        } catch (ArithmeticException expected) {
            ++count;
        }
        check(Calc.scale(1.5, 4) == 4);
        check(Calc.affine(3) == 5);
        check(Calc.factorial(7) == 5040);
        check(Calc.bits(3) == 5);
        check(Calc.sized(4) == 49 && Calc.square(5) == 25);
        check(Calc.pick(0, 1) == 124 && Calc.pick(1, 2) == 150);
        check(Calc.mixed(-1, 0) == 4294967295L && Calc.mixed(0, 1) == -1);
        check(Calc.message("Jvav", 1).equals("Jvav!"));
        check(Calc.pick(0, 2) == -1 && Calc.pick(-1, 0) == -1 && Calc.pick(2, 0) == -1 && Calc.pick(1, -1) == -1);
        for (var method : Calc.class.getDeclaredMethods()) {
            if (method.getName().equals("power_of_two")) throw new AssertionError("consteval method was emitted");
        }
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
