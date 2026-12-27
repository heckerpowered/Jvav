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
        check(Calc.invert_byte(0) == 255 && Calc.invert_byte(128) == 127);
        check(Calc.shared_bytes(0) == 0 && Calc.shared_bytes(8) == 1);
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
        check(Calc.mix_f32(2.0f, (short) 39) == 42.0f);
        check(Calc.guarded_f32(39, 3.0f) == 42.0f && Calc.guarded_f32(-1, 42.0f) == 42.0f);
        check(Calc.exact_f64(9007199254740994L) == 9007199254740994.0);
        check(Calc.constant_exit() == 42);
        check(Calc.widen_f32(1.5f) == 1.75);
        check(!Calc.ordered_f32(Float.NaN, 1f));
        check(Calc.at_f32(42.25f) == 42.25f);
        check(Calc.to_int(Double.POSITIVE_INFINITY) == Integer.MAX_VALUE);
        check(Calc.to_int(Double.NEGATIVE_INFINITY) == Integer.MIN_VALUE);
        check(Calc.to_int(nan) == 0 && Calc.to_int(-3.75) == -3);
        check(Calc.to_u64(Double.POSITIVE_INFINITY) == -1L);
        check(Calc.to_u64(9223372036854775808.0) == Long.MIN_VALUE);
        check(Calc.to_u64(-1.0) == 0 && Calc.to_u64(nan) == 0);
        check(Calc.from_u64(-1L) == 18446744073709551616.0);
        check(Calc.from_i64(16777217L) == 16777216f);
        check(Calc.checked_int(42f)[0] == 42);
        check(Calc.checked_int(42.5f).length == 0 && Calc.checked_int(Float.NaN).length == 0);
        check(Calc.checked_float(16777217).length == 0 && Calc.checked_float(16777218)[0] == 16777218f);
        check(Float.isNaN(Calc.checked_real(nan)[0]) && Calc.checked_real(0.1).length == 0);
        check(Calc.checked_long(-1L).length == 0 && Calc.checked_long(Long.MIN_VALUE)[0] == 9223372036854775808.0);
        check(Calc.checked_byte(255) == 255 && Calc.checked_byte(256) == 0 && Calc.checked_byte(-1) == 0);
        check(Calc.checked_bits(-4096) == -4096 && Calc.checked_bits(-4097) == 0 && Calc.checked_bits(4096) == 0);
        check(Calc.present_int(Calc.make_int(1)) && !Calc.present_int(Calc.make_int(-1)));
        check(Calc.fallback(Calc.make_int(-1)) == 42 && Calc.fallback(Calc.make_int(4)) == 4);
        check(Calc.attempt_float(Calc.checked_float(16777217)) == 3.5f && Calc.attempt_float(Calc.checked_float(42)) == 42f);
        check(Calc.attempt_void(Calc.make_int(42)) == 42 && Calc.attempt_void(Calc.make_int(-1)) == -1);
        check(Calc.must_int(Calc.make_int(-1)) == 7 && Calc.must_int(Calc.make_int(41)) == 42);
        check(Calc.nested_optional(Calc.make_int(-1))[0].length == 0);
        check(Calc.find_value(2).length == 0 && Calc.find_value(8)[0] == 4);
        check(Calc.value_loop(41) == 42 && Calc.value_loop(-1) == 4);
        check(Calc.return_or_left(Calc.make_int(41)) == 42 && Calc.return_or_left(Calc.make_int(-1)) == 7);
        check(Calc.value_block(10) == 42 && Calc.value_block(-1) == 0);
        check(Calc.expression_exit(Calc.make_int(-1)) == 42 && Calc.expression_exit(Calc.make_int(7)) == 7);
        check(Calc.only_exits(true) == 42 && Calc.only_exits(false) == 17);
        check(Calc.nested_continue() == 9);
        check(Calc.value_or_return(true) == 42 && Calc.value_or_return(false) == 17);
        System.out.println("JVM passed " + count);
    }
}
