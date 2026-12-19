#include "model.h"

#include <messages.h>

#include <algorithm>

namespace mamba::proof {
    namespace {
        bool has_error(const compilation_context& context) {
            for (const auto& file : context.files)
                if (std::ranges::any_of(diagnostics_for(file), [](const auto& item) {
                    return item.severity == diagnostic_severity::error;
                })) return true;
            return false;
        }

        bool same_signature(const function& a, const function& b) {
            if (a.arity() != b.arity() || a.signature.return_type != b.signature.return_type ||
                a.syntax.contracts.file_private != b.syntax.contracts.file_private ||
                a.syntax.contracts.nodiscard != b.syntax.contracts.nodiscard ||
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
    }

    comparison compare(const compilation_context& before, symbol_id previous,
                       const compilation_context& after, symbol_id current) {
        const auto& language = after.files.at(current.file_index).syntax.language;
        if (has_error(before) || has_error(after)) return { verdict::unknown, language(msg::proof_invalid) };
        try {
            const function a(before, previous), b(after, current);
            if (!same_signature(a, b)) return { verdict::unknown, language(msg::proof_signature) };
            if (!a.effect_free() || !b.effect_free()) return { verdict::unknown, language(msg::proof_effects) };

            integers math(200000);
            execution first(math, a), second(math, b);
            const auto inputs = first.parameters();
            const auto old_domain = first.domain(a, inputs);
            const auto new_domain = second.domain(b, inputs);
            if (old_domain != new_domain) {
                const auto model = math.witness(math.differ(old_domain, new_domain));
                auto describe = [&](bit domain) { return language(model[domain] ? msg::proof_accepted : msg::proof_rejected); };
                return { verdict::different, language(msg::proof_domain),
                         counterexample{ inputs_for(a, inputs, model), describe(old_domain), describe(new_domain) } };
            }
            if (!old_domain) return { verdict::unknown, language(msg::proof_empty) };
            const auto x = first.run(inputs, old_domain);
            const auto y = second.run(inputs, new_domain);
            if (const auto changed = math.both(old_domain, invert(math.same(x, y)))) {
                const auto model = math.witness(changed);
                return { verdict::different, language(msg::proof_changed),
                         counterexample{ inputs_for(a, inputs, model), display(x, model, a.signature.return_type),
                                         display(y, model, b.signature.return_type) } };
            }
            return { verdict::equivalent, language(msg::proof_same) };
        } catch (incomplete cause) {
            return { verdict::unknown, limitation(language, cause) };
        }
    }
} // namespace mamba::proof
