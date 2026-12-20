#pragma once

#include <code_analysis/compilation.h>
#include <code_analysis/proof.h>

namespace mamba::proof {
    struct function;
    // A zero-initialized accumulator with a single additive update. The
    // summand still needs a proof of its domain and arithmetic widths.
    struct additive_loop {
        symbol_id index;
        symbol_id accumulator;
        std::size_t count;
        std::uint64_t limit;
        node_id term;
        node_id result;
        type_symbol type;
    };

    [[nodiscard]] std::optional<additive_loop> additive_recurrence(const function& fn);

    // Two initial values, a body executed exactly n times and an exit expression.
    // The algebra pass checks that the body is a closed affine transformation.
    struct pair_iteration {
        symbol_id x, y;
        std::uint64_t x0, y0;
        std::span<const node_id> updates;
        node_id result;
    };
    [[nodiscard]] std::optional<pair_iteration> counted_pair(const function& fn);

    // u(k+2) = recent * u(k+1) + previous * u(k) + bias, modulo the result width.
    struct sequence {
        std::uint64_t first, second, recent, previous, bias;
        bool operator==(const sequence&) const = default;
    };
    [[nodiscard]] std::optional<sequence> linear_sequence(const function& fn, report* output = nullptr);

    struct periodic_loop {
        symbol_id index, accumulator;
        node_id begin, end, term, result;
        bool descending, inclusive;
        std::span<const node_id> initializers, temporaries, finalizers;
    };

    // Reduce a full period of a quotient or remainder to a polynomial
    // in the inputs and their gcd. The caller checks the zero cases.
    struct periodic_result {
        std::size_t count;
        int extra_iterations;
        std::string identity;
        bool is_gcd;
    };
    [[nodiscard]] std::optional<periodic_result> sum_period(const function& fn, const periodic_loop& loop);
    [[nodiscard]] bool describe_series(const function& fn, report& output);

    enum class gcd_algorithm { remainder, subtraction, mixed, floor_sum };
    [[nodiscard]] std::optional<gcd_algorithm> proved_gcd(const function& fn);
    [[nodiscard]] std::optional<gcd_algorithm> prove_euclidean_transition(const function& fn, std::span<const node_id> code);

    enum class bit_function { population, parity, length, leading_zeros, trailing_zeros };
    [[nodiscard]] std::optional<bit_function> bit_reduction(const function& fn, report* output = nullptr);

    struct sum_loop {
        node_id result;
        std::uint64_t maximum;
        std::string index;
        std::string count;
        std::string accumulator;
        bool triangular;
    };

    // A bound is exposed to the contract checker only when initialization,
    // every update and the exit all fit the actual accumulator and index.
    [[nodiscard]] std::optional<sum_loop> summation(const compilation_context& context, symbol_id id);
    [[nodiscard]] bool induction(const compilation_context& context, symbol_id id, report& output);
} // namespace mamba::proof
