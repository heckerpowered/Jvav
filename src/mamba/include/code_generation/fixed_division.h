#pragma once

#include <code_analysis/binding/expressions.h>

namespace mamba::codegen {
    // Emit restoring division for a statically nonzero divisor. The backend
    // supplies unsigned word operations, including >= as a word containing
    // zero or one. Only the emitter branches on type and operation.
    template<class Word>
    Word fixed_division(bound_operator op, Word dividend, Word divisor, auto literal, auto binary) {
        using enum token_kind;
        const unsigned width = integer_width(op.operand_type);
        const bool signed_inputs = !is_unsigned_integer(op.operand_type);
        const bool remainder = op.operation == percent;
        const auto zero = literal(0);
        const auto one = literal(1);
        auto bit = [&](const Word& value, unsigned position) {
            return binary(ampersand, binary(shift_right, value, literal(position)), one);
        };
        auto apply_sign = [&](const Word& value, const Word& mask) {
            return binary(minus, binary(hat, value, mask), mask);
        };

        // Unsigned magnitudes also represent abs(MIN). Applying the final
        // sign in the same word gives the required wraparound for MIN / -1.
        auto sign = zero;
        if (signed_inputs) {
            const auto left_sign = binary(minus, zero, bit(dividend, width - 1));
            const auto right_sign = binary(minus, zero, bit(divisor, width - 1));
            dividend = apply_sign(dividend, left_sign);
            divisor = apply_sign(divisor, right_sign);
            sign = remainder ? left_sign : binary(hat, left_sign, right_sign);
        }

        auto rest = zero;
        auto quotient = zero;
        for (unsigned i = width; i > 0; --i) {
            // The partial dividend cannot exceed the prefix read so far,
            // so even the final shift fits in one unsigned word.
            const auto next = binary(token_kind::pipe, binary(shift_left, rest, one), bit(dividend, i - 1));
            const auto take = binary(greater_equals, next, divisor);
            const auto mask = binary(minus, zero, take);
            rest = binary(minus, next, binary(ampersand, divisor, mask));
            if (!remainder) quotient = binary(token_kind::pipe, binary(shift_left, quotient, one), take);
        }
        const auto& result = remainder ? rest : quotient;
        return signed_inputs ? apply_sign(result, sign) : result;
    }
} // namespace mamba::codegen
