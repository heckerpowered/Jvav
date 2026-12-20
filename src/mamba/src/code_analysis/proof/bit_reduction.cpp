#include "induction.h"
#include "loop_step.h"

#include <messages.h>

#include <algorithm>
#include <bit>

namespace mamba::proof {
    namespace {
        using enum token_kind;
        using enum bit_function;

        // A summary consists of a value invariant and a separate ranking
        // function. Two implementations can agree on the former and still
        // require different numbers of iterations.
        struct reduction {
            bit_function value;
            bit_function steps;
            std::size_t remaining, accumulated;
        };

        std::string formula(bit_function kind, const std::string& value) {
            switch (kind) {
                case population: return "popcount(" + value + ")";
                case parity: return "popcount(" + value + ") % 2";
                case length: return "bit_length(" + value + ")";
                case leading_zeros: return "count_leading_zeros(" + value + ")";
                case trailing_zeros: return "count_trailing_zeros(" + value + ")";
            }
            throw incomplete::unsupported;
        }

        bool fits(type_symbol type, std::size_t upper) {
            return is_integer(type) && integer_width(type) <= 64 &&
                integer_width(type) >= std::bit_width(upper) + !is_unsigned_integer(type);
        }

        struct reduction_proof : loop_step {
            explicit reduction_proof(const function& fn) : loop_step(fn, 2) {}
            const word& x = inputs.front();

            bool one_cleared(bit active, const word& rest) {
                // The position need not be the lowest set bit. Exactly one
                // original one disappears, and no new one is introduced.
                bit lost = 0;
                for (std::size_t j = 0; j < x.width(); ++j) {
                    if (math.both(active, math.both(rest.digits[j], invert(x.digits[j])))) return false;
                    const auto removed = math.differ(rest.digits[j], x.digits[j]);
                    if (math.both(active, math.both(lost, removed))) return false;
                    lost = math.either(lost, removed);
                }
                return always(active, lost);
            }

            std::optional<reduction> transition(std::size_t slot, std::size_t total, bool zero_width, const while_statement& loop, node_id exit, const word& initial) {
                const auto& symbol = fn.file.symbols.at(total);
                const auto* local = std::get_if<variable_symbol>(&symbol.value);
                if (!local || !local->type || symbol.scalar || !fits(*local->type, x.width())) return {};
                const auto type = *local->type;
                const auto zero = constant(type, 0), one = constant(type, 1), width = constant(type, x.width());
                const bool from_zero = initial.digits == zero.digits;
                const bool from_width = initial.digits == width.digits;
                if (!from_zero && !from_width) return {};

                // Give the accumulator independent bits. The transition
                // must work for every possible history, including carries.
                word acc = zero;
                for (std::size_t j = 0; j < acc.width(); ++j) acc.digits[j] = math.input(2 * j + 1);
                const auto nonzero = invert(math.zero(x));
                path entry{ {}, zero_width ? nonzero : bit{1}, { { slot, x }, { total, acc } } };
                const auto guard = test(entry, loop.condition);
                if (guard != (zero_width ? invert(x.digits.front()) : nonzero)) return {};
                auto done = entry;
                done.active = math.both(done.active, invert(guard));
                const auto* ret = get<return_statement>(exit);
                if (!ret || !ret->expression) return {};
                const auto value = convert(evaluate(done, *ret->expression), fn.signature.return_type);
                if (!matches(done.active, value, convert(acc, fn.signature.return_type))) return {};

                entry.active = math.both(entry.active, guard);
                if (!entry.active) return {};
                std::vector<path> paths{ std::move(entry) };
                execute(paths, loop.body);
                auto shifted = x;
                std::ranges::rotate(shifted.digits, shifted.digits.begin() + 1);
                shifted.digits.back() = 0;
                auto last = zero;
                last.digits.front() = x.digits.front();
                const auto increased = math.binary(plus, acc, one).value;
                const auto decreased = math.binary(minus, acc, one).value;
                const auto counted = math.binary(plus, acc, last).value;
                const auto toggled = math.binary(hat, acc, one).value;
                const auto folded = math.binary(hat, acc, last).value;
                bool shift = true, clear = true, increment = true, decrement = true;
                bool count = true, toggle = true, fold = true;
                for (const auto& p : paths) {
                    const auto& rest = p.locals.at(slot);
                    const auto& next = p.locals.at(total);
                    if (rest.width() != x.width() || rest.signed_type) return {};
                    shift &= matches(p.active, rest, shifted);
                    if (clear) clear = one_cleared(p.active, rest);
                    increment &= matches(p.active, next, increased);
                    decrement &= matches(p.active, next, decreased);
                    count &= matches(p.active, next, counted);
                    toggle &= matches(p.active, next, toggled);
                    fold &= matches(p.active, next, folded);
                }
                // A shift discards the low bit, while an arbitrary clear
                // discards one set bit. Either decreases a natural rank.
                if (zero_width) {
                    if (!shift || !increment || !from_zero) return {};
                    return reduction{ trailing_zeros, trailing_zeros, slot, total };
                }
                if (from_width && shift && decrement) return reduction{ leading_zeros, length, slot, total };
                if (!from_zero) return {};
                if (clear && increment) return reduction{ population, population, slot, total };
                if (clear && toggle) return reduction{ parity, population, slot, total };
                if (shift && count) return reduction{ population, length, slot, total };
                if (shift && fold) return reduction{ parity, length, slot, total };
                if (shift && increment) return reduction{ length, length, slot, total };
                return {};
            }

            std::optional<reduction> solve(std::span<const node_id> code, const while_statement& loop) {
                path initial{ {}, 1, { { fn.signature.parameters[0].index, x } } };
                bool zero_width = false;
                for (auto node : code.first(code.size() - 2)) {
                    if (const auto* branch = get<if_statement>(node)) {
                        if (zero_width || branch->else_branch || branch->constant_begin || test(initial, branch->condition) != math.zero(x)) return {};
                        const auto* exit = get<return_statement>(branch->then_branch);
                        if (!exit || !exit->expression) return {};
                        auto done = initial;
                        done.active = math.zero(x);
                        const auto type = fn.signature.return_type;
                        if (!matches(done.active, convert(evaluate(done, *exit->expression), type), constant(type, x.width()))) return {};
                        initial.active = invert(done.active);
                        zero_width = true;
                    } else if (const auto* decl = get<variable_declaration>(node); decl && !decl->requires_constant)
                        evaluate(initial, node);
                    else return {};
                }
                for (const auto& [slot, current] : initial.locals) {
                    if (current.signed_type || current.digits != x.digits || fn.file.symbols.at(slot).scalar) continue;
                    for (const auto& [total, initial_value] : initial.locals) {
                        if (slot == total) continue;
                        try {
                            if (auto result = transition(slot, total, zero_width, loop, code.back(), initial_value)) return result;
                        } catch (incomplete cause) {
                            if (cause == incomplete::budget) throw;
                        }
                    }
                }
                return {};
            }
        };

        void describe(const function& fn, const reduction& proof, report& output) {
            const auto& arg = fn.parameter(0).name;
            const auto& rest = fn.file.symbols.at(proof.remaining).name;
            const auto& acc = fn.file.symbols.at(proof.accumulated).name;
            const auto& language = fn.language();
            const auto value = formula(proof.value, arg);
            auto steps = formula(proof.steps, arg);
            if (proof.steps == trailing_zeros) steps = "(" + arg + " == 0 ? 0 : " + steps + ")";
            const auto rank = formula(proof.steps, rest);
            const auto invariant = acc + (proof.value == parity ? " ^ (" + formula(parity, rest) + ")" :
                proof.value == leading_zeros ? " - " + formula(length, rest) : " + " + formula(proof.value, rest));
            auto laws = "result = " + value + "\n    " + language(msg::proof_reduction, invariant) + "\n    " +
                language(msg::proof_decreases_to_zero, rank) + "\n    " + language(msg::proof_steps, steps);
            if (proof.value == population || proof.value == parity || proof.value == length) {
                const auto label = proof.value == population ? msg::proof_bit_count : proof.value == parity ? msg::proof_bit_parity : msg::proof_bit_width;
                laws += "\n    " + language(label, arg);
            }
            output.mathematics = language(msg::proof_laws, laws);
            output.properties.emplace_back(language(msg::proof_defined));
            if (!is_unsigned_integer(fn.signature.return_type)) output.ensures.emplace_back("result >= 0");
            output.ensures.push_back("result <= " + std::to_string(proof.value == parity ? 1u : integer_width(fn.type(0))));
            output.complexity = complexity_bounds{ "Θ(1 + " + steps + ")", "Θ(1)", "Θ(1)", "Θ(1)", "0", "0" };
        }
    }

    std::optional<bit_function> bit_reduction(const function& fn, report* output) {
        if (fn.arity() != 1 || !is_unsigned_integer(fn.type(0)) || !fn.unrestricted_integer_parameters() ||
            !fn.effect_free() || fn.syntax.external() || !fn.syntax.body() || fn.syntax.contracts.constant_time ||
            fn.context[fn.id].scalar || !fits(fn.signature.return_type, integer_width(fn.type(0)))) return {};
        const auto& tree = fn.file.syntax.tree;
        const auto* code = std::get_if<block_statement>(&tree[*fn.syntax.body()].value);
        if (!code || code->requires_constant || code->architecture_scope || code->statements.size() < 3 || code->statements.size() > 10) return {};
        const auto* loop = std::get_if<while_statement>(&tree[code->statements[code->statements.size() - 2]].value);
        if (!loop) return {};
        try {
            const auto proof = reduction_proof(fn).solve(code->statements, *loop);
            if (proof && output) describe(fn, *proof, *output);
            if (proof) return proof->value;
        } catch (incomplete) {
            // A missing slot may be a loop-carried dependency we did not model.
        }
        return {};
    }
} // namespace mamba::proof
