#include "induction.h"
#include "model.h"

#include <messages.h>

#include <algorithm>

namespace mamba::proof {
    namespace {
        bool same_signature(const function& a, const function& b) {
            if (a.file.scope.name != b.file.scope.name || a.name() != b.name() ||
                a.arity() != b.arity() || a.signature.return_type != b.signature.return_type ||
                a.syntax.contracts.file_private != b.syntax.contracts.file_private ||
                a.syntax.contracts.nodiscard != b.syntax.contracts.nodiscard ||
                a.syntax.extension != b.syntax.extension || a.syntax.is_static != b.syntax.is_static ||
                a.syntax.evaluation != b.syntax.evaluation) return false;
            for (std::size_t i = 0; i < a.arity(); ++i) {
                // Names are observable through named arguments.
                if (a.type(i) != b.type(i) || a.parameter(i).name != b.parameter(i).name) return false;
            }
            const auto* old_result = a.scalar(a.context[a.id]);
            const auto* new_result = b.scalar(b.context[b.id]);
            if (!old_result || !new_result) return !old_result && !new_result;
            return !old_result->distinct() && !new_result->distinct() && old_result->lower == new_result->lower &&
                   old_result->upper == new_result->upper;
        }

        // Use the same concrete evaluation for a symbolic witness and for
        // last-chance boundary cases. Only a reproduced difference is reported.
        std::optional<comparison> difference_at(const function& a, const function& b, const arguments& inputs) {
            const auto& language = b.language();
            integers math(200000);
            execution old(math, a), current(math, b);
            const auto admitted_before = old.domain(a, inputs);
            const auto admitted_after = current.domain(b, inputs);
            const auto model = math.witness(1);
            if (admitted_before != admitted_after) {
                auto describe = [&](bit domain) { return language(domain ? msg::proof_accepted : msg::proof_rejected); };
                return comparison{ verdict::different, language(msg::proof_domain),
                    counterexample{ inputs_for(a, inputs, model), describe(admitted_before), describe(admitted_after) } };
            }
            if (!admitted_before) return {};
            const auto x = old.run(inputs, 1);
            const auto y = current.run(inputs, 1);
            if (math.same(x, y)) return {};
            return comparison{ verdict::different, language(msg::proof_changed),
                counterexample{ inputs_for(a, inputs, model), display(x, model, a.signature.return_type),
                                display(y, model, b.signature.return_type) } };
        }

        std::optional<comparison> refute_at_boundaries(const function& a, const function& b) {
            for (const auto& inputs : boundary_inputs(a)) {
                try {
                    if (auto example = difference_at(a, b, inputs)) return example;
                } catch (incomplete) {
                    continue;
                }
            }
            return {};
        }
    }

    comparison compare(const compilation_context& before, symbol_id previous,
                       const compilation_context& after, symbol_id current) {
        const auto& language = after.files.at(current.file_index).syntax.language;
        try {
            const function a(before, previous), b(after, current);
            if (!a.well_formed() || !b.well_formed()) return { verdict::unknown, language(msg::proof_invalid) };
            if (!same_signature(a, b)) return { verdict::unknown, language(msg::proof_signature) };
            if (!a.effect_free() || !b.effect_free()) return { verdict::unknown, language(msg::proof_effects) };

            // Identical unconstrained parameter types already establish the
            // entire common domain. No bit variables are needed for identities.
            const bool unrestricted = a.unrestricted_integer_parameters() && b.unrestricted_integer_parameters();
            if (unrestricted && same_polynomial(a, b)) return { verdict::equivalent, language(msg::proof_same) };
            integers math(200000);
            execution first(math, a), second(math, b);
            const auto inputs = first.parameters();
            auto replay = [&](bit difference) {
                const auto example = difference_at(a, b, concrete_inputs(inputs, math.witness(difference)));
                if (!example) throw incomplete::invalid;
                return *example;
            };
            const auto old_domain = first.domain(a, inputs);
            const auto new_domain = second.domain(b, inputs);
            if (old_domain != new_domain) return replay(math.differ(old_domain, new_domain));
            if (!old_domain) return { verdict::unknown, language(msg::proof_empty) };
            if (!unrestricted && same_polynomial(a, b)) return { verdict::equivalent, language(msg::proof_same) };
            if (unrestricted) {
                if (const auto value = bit_reduction(a); value && value == bit_reduction(b))
                    return { verdict::equivalent, language(msg::proof_same) };
                if (const auto value = linear_sequence(a); value && value == linear_sequence(b))
                    return { verdict::equivalent, language(msg::proof_same) };
            }
            if (unrestricted && proved_gcd(a) && proved_gcd(b))
                return { verdict::equivalent, language(msg::proof_same) };
            if (equivalent_sum(a, b) || equivalent_sum(b, a))
                return { verdict::equivalent, language(msg::proof_same) };
            if (const auto left = summation(before, previous)) {
                if (const auto right = summation(after, current);
                    right && left->count == right->count && left->triangular == right->triangular)
                    return { verdict::equivalent, language(msg::proof_same) };
            }
            const auto x = first.run(inputs, old_domain);
            const auto y = second.run(inputs, new_domain);
            if (const auto changed = math.both(old_domain, invert(math.same(x, y)))) return replay(changed);
            return { verdict::equivalent, language(msg::proof_same) };
        } catch (incomplete cause) {
            if (cause == incomplete::budget) {
                if (auto witness = refute_at_boundaries(function(before, previous), function(after, current))) return *witness;
            }
            return { verdict::unknown, limitation(language, cause) };
        }
    }
} // namespace mamba::proof
