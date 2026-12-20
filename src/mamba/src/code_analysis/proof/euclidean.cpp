#include "induction.h"
#include "loop_step.h"

#include <algorithm>
#include <array>

namespace mamba::proof {
    // Prove one arbitrary iteration. The loop can compute its two new
    // values in any order, with temporaries, branches and pure helpers.
    // Only the two chosen slots survive the induction step.
    struct euclidean_proof : loop_step {
        arguments remainders = query.parameters(3, 1);
        arguments quotients = query.parameters(3, 2);
        const word& x = inputs[0];
        const word& y = inputs[1];

        explicit euclidean_proof(const function& fn) : loop_step(fn, 3) {}

        bool terminal(path state, node_id node) {
            if (!state.active) return true;
            if (const auto* block = get<block_statement>(node); block && block->statements.size() == 1 && !block->requires_constant)
                node = block->statements.front();
            const auto* exit = get<return_statement>(node);
            if (!exit || !exit->expression) return false;
            const auto value = convert(query.evaluate(scope, state, *exit->expression, 0), fn.signature.return_type);
            auto base = math.both(math.zero(x), math.same(value, y));
            base = math.either(base, math.both(math.either(math.zero(y), math.same(x, y)), math.same(value, x)));
            return always(state.active, base);
        }

        std::optional<gcd_algorithm> transition(std::size_t a, std::size_t b, bit invariant, const while_statement& loop, node_id exit) {
            path state{ {}, invariant, { { a, x }, { b, y } } };
            const auto guard = test(state, loop.condition);
            auto done = state;
            done.active = math.both(invariant, invert(guard));
            if (!terminal(done, exit)) return {};
            state.active = math.both(invariant, guard);
            if (!state.active) return {};
            std::vector<path> paths{ std::move(state) };
            execute(paths, loop.body);
            const auto nonzero_x = invert(math.zero(x)), nonzero_y = invert(math.zero(y));
            const auto reduce_x = math.both(nonzero_y, math.compare(token_kind::greater_equals, x, y));
            const auto reduce_y = math.both(nonzero_x, math.compare(token_kind::greater_equals, y, x));
            const auto dx = math.binary(token_kind::minus, x, y).value;
            const auto dy = math.binary(token_kind::minus, y, x).value;
            bool forward = invariant == 1, reverse = forward, subtraction = true, decreasing_sum = true;
            for (const auto& path : paths) {
                const auto& u = path.locals.at(a);
                const auto& v = path.locals.at(b);
                auto pair = [&](const word& first, const word& second) {
                    return matches(path.active, u, first) && matches(path.active, v, second);
                };
                auto unordered = [&](const word& first, const word& second) {
                    return pair(first, second) || pair(second, first);
                };
                // The remainder law applies only when the divisor is nonzero.
                forward &= always(path.active, nonzero_y) && pair(y, remainders[0]);
                reverse &= always(path.active, nonzero_x) && pair(remainders[1], x);
                if (invariant != 1 && !always(path.active, math.both(invert(math.zero(u)), invert(math.zero(v))))) return {};
                // Subtract only the smaller positive value. The final swap
                // is immaterial, but a swap alone makes no progress.
                const bool left = always(path.active, reduce_x);
                const bool right = always(path.active, reduce_y);
                const bool subtract = (left && unordered(dx, y)) || (right && unordered(x, dy));
                subtraction &= subtract;
                decreasing_sum &= subtract || (left && unordered(remainders[0], y)) || (right && unordered(x, remainders[1]));
            }
            if (forward || reverse) return gcd_algorithm::remainder;
            if (subtraction) return gcd_algorithm::subtraction;
            if (decreasing_sum) return gcd_algorithm::mixed;
            return {};
        }

        std::optional<gcd_algorithm> solve(std::span<const node_id> code, const while_statement& loop) {
            const std::array identities{
                execution::abstract_division{ x, y, quotients[0], remainders[0] },
                execution::abstract_division{ y, x, quotients[1], remainders[1] }
            };
            query.divisions = identities;
            path initial{ {}, 1, { { fn.signature.parameters[0].index, x }, { fn.signature.parameters[1].index, y } } };
            for (auto node : code.first(code.size() - 2)) {
                if (const auto* guard = get<if_statement>(node)) {
                    if (guard->else_branch || guard->constant_begin) return {};
                    const auto condition = test(initial, guard->condition);
                    auto done = initial;
                    done.active = math.both(initial.active, condition);
                    if (!terminal(done, guard->then_branch)) return {};
                    initial.active = math.both(initial.active, invert(condition));
                } else if (const auto* decl = get<variable_declaration>(node); decl && !decl->requires_constant)
                    query.evaluate(scope, initial, node, 0);
                else return {};
            }
            if (!initial.active) return {};
            const auto positive = math.both(invert(math.zero(x)), invert(math.zero(y)));
            for (const auto& [a, left] : initial.locals) {
                if (left.width() != x.width() || left.signed_type || !always(initial.active, math.same(left, x))) continue;
                for (const auto& [b, right] : initial.locals) {
                    if (b == a || right.width() != y.width() || right.signed_type || !always(initial.active, math.same(right, y))) continue;
                    for (const auto invariant : { bit{1}, positive }) {
                        if (!always(initial.active, invariant)) break;
                        try {
                            if (auto step = transition(a, b, invariant, loop, code.back())) return step;
                        } catch (incomplete reason) {
                            if (reason == incomplete::budget) throw;
                        }
                    }
                }
            }
            return {};
        }
    };

    std::optional<gcd_algorithm> prove_euclidean_transition(const function& fn, std::span<const node_id> code) {
        if (code.size() < 2 || code.size() > 10 || fn.arity() != 2 || fn.type(0) != fn.type(1) ||
            fn.signature.return_type != fn.type(0) || !is_unsigned_integer(fn.type(0)) ||
            !fn.unrestricted_integer_parameters() || fn.context[fn.id].scalar) return {};
        const auto* loop = std::get_if<while_statement>(&fn.file.syntax.tree[code[code.size() - 2]].value);
        if (!loop) return {};
        try {
            return euclidean_proof{ fn }.solve(code, *loop);
        } catch (incomplete) {
            return {};
        }
    }
} // namespace mamba::proof
