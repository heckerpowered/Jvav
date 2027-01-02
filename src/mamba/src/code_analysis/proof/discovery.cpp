#include "discovery.h"

#include <messages.h>

#include <algorithm>
#include <array>

namespace mamba::proof {
    std::string additive_cycle(const language_pack& language, const std::string& modulus, const std::string& generator) {
        const auto g = "gcd(" + modulus + ", " + generator + ")";
        const auto order = modulus + " / " + g;
        const auto element = "[" + generator + "]";
        std::string k = "k";
        while (k == generator || k == modulus) k += "'";
        const auto subgroup = "⟨" + element + "⟩ = { [" + k + " * " + g + "] | 0 <= " + k + " < " + order + " }";
        // k*b == 0 (mod a) iff k is a multiple of a/g, since a/g and
        // b/g are coprime. Hence the image consists of all multiples of g.
        return language(msg::proof_cyclic_additive, "ℤ/" + modulus + "ℤ") + "\n    " +
            language(msg::proof_element_order, "ord(" + element + ") = " + order) + "\n    " +
            language(msg::proof_generated_subgroup, subgroup) + "\n    " +
            language(msg::proof_period, generator, order, g, modulus);
    }
    namespace {
        using enum token_kind;

        void section(report& output, std::string text) {
            if (!output.mathematics.empty()) output.mathematics += "\n\n";
            output.mathematics += text;
        }

        // An action must accept every intermediate subtotal. Checking the
        // graph on an arbitrary subset (e.g. only x >= y) would not suffice.
        bool saturation(integers& math, const function& fn, const arguments& args, bit domain, const word& result, report& output) {
            if (args.size() != 2 || fn.type(0) != fn.type(1) || fn.type(0) != fn.signature.return_type ||
                !is_integer(fn.type(0)) || math.both(domain, math.either(args[0].sign(), args[1].sign()))) return false;
            const auto& x = args[0];
            const auto& y = args[1];
            const auto zero = constant(fn.type(0), 0);
            const auto expected = math.select(math.compare(greater, x, y), math.binary(minus, x, y).value, zero);
            if (math.both(domain, invert(math.same(result, expected)))) return false;
            bit box = 1;
            std::uint64_t limit = 0;
            for (const auto& input : args) {
                limit = math.extremum(domain, input, true).magnitude;
                if (!limit) return false;
                box = math.both(box, invert(input.sign()));
                box = math.both(box, math.compare(less_equals, input, constant(fn.type(0), limit)));
            }
            if (box != domain) return false;
            const auto& a = fn.parameter(0).name;
            const auto& b = fn.parameter(1).name;
            const auto& language = fn.language();
            const std::string name(fn.name());
            auto call = [&](const std::string& value, const std::string& amount) { return name + "(" + value + ", " + amount + ")"; };
            std::string u = "u", v = "v";
            while (u == a || u == b) u += "'";
            while (v == a || v == b) v += "'";
            const auto twice = call(call(a, u), v);
            // u+v here is a mathematical sum. Restrict the fused call to
            // representable totals, even when the two calls can be swapped.
            const auto laws = "result = max(0, " + a + " - " + b + ")\n    " +
                call(a, "0") + " == " + a + "\n    " + twice + " == " + call(call(a, v), u) + "\n    " +
                u + " + " + v + " <= " + std::to_string(limit) + "  =>  " + twice + " == " + call(a, u + " + " + v) +
                "\n    0 <= result <= " + a + "\n    " + language(msg::proof_monotone_up, a) + " " + language(msg::proof_monotone_down, b);
            section(output, language(msg::proof_laws, laws));
            section(output, language(msg::proof_structure, language(msg::proof_discount_action)));
            return true;
        }

        struct example {
            std::string call;
            std::vector<binding_note> trace;
        };

        example replay(const function& fn, const arguments& inputs) {
            integers math(24000);
            example out{ std::string(fn.name()) + "(", {} };
            execution query(math, fn, {}, {}, &out.trace);
            if (!query.domain(fn, inputs, false)) throw incomplete::partial;
            const auto result = query.run(inputs, 1);
            const auto model = math.witness(1);
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                if (i) out.call += ", ";
                out.call += display(inputs[i], model, fn.type(i));
            }
            out.call += ") = " + display(result, model, fn.signature.return_type);
            return out;
        }

        // Prefer adjacent witnesses and the smallest changed argument. Both
        // calls are replayed before attaching their actual call-site traces.
        std::string change(integers& math, const function& fn, const arguments& x, const arguments& y, std::size_t k, bit cases, bool trace) {
            const auto low = math.extremum(cases, x[k], false);
            const auto value = constant(fn.type(k), low.negative ? 0 - low.magnitude : low.magnitude);
            cases = math.both(cases, math.same(x[k], value));
            for (std::size_t i = 0; i < x.size(); ++i) {
                if (i == k) continue;
                const auto min = math.extremum(cases, x[i], false);
                const auto v = constant(fn.type(i), min.negative ? 0 - min.magnitude : min.magnitude);
                cases = math.both(cases, math.same(x[i], v));
            }
            const auto witness = math.witness(cases);
            const auto left = replay(fn, concrete_inputs(x, witness));
            const auto right = replay(fn, concrete_inputs(y, witness));
            auto line = left.call + "  →  " + right.call;
            if (trace) {
                for (const auto& a : left.trace) {
                    for (const auto& b : right.trace) {
                        if (a.span.offset == b.span.offset && a.message != b.message)
                            return line + "\n        " + a.message + "  →  " + b.message;
                    }
                }
            }
            return line;
        }

        bool order(const function& fn, std::size_t k, detail_level level, report& output, bool explain = false) {
            integers math(level == detail_level::full ? 110000 : 70000);
            execution first(math, fn), second(math, fn);
            const auto x = first.parameters(2, 0);
            auto y = x;
            // For a Cartesian product of intervals, adjacent comparisons
            // imply the general order by transitivity. With other contracts
            // quantify over *all* admitted pairs, including gaps.
            const bool intervals = !fn.syntax.contracts.constrains_inputs() &&
                std::ranges::none_of(fn.signature.inferred.conditions, [](const auto& c) { return !c.postcondition; });
            if (intervals) y[k] = math.binary(plus, x[k], constant(fn.type(k), 1)).value;
            else y[k] = second.parameters(2, 1)[k];
            const auto dx = first.domain(fn, x, false), dy = second.domain(fn, y, false);
            const auto pairs = math.both(math.both(dx, dy), math.compare(less, x[k], y[k]));
            if (!pairs) return false;
            const auto a = first.run(x, dx), b = second.run(y, dy);
            const auto rises = math.both(pairs, math.compare(less, a, b));
            const auto drops = math.both(pairs, math.compare(greater, a, b));
            const auto& language = fn.language();
            const auto& arg = fn.parameter(k).name;
            if (!drops || !rises) {
                if (fn.arity() == 1) output.properties.emplace_back(language(drops ? msg::proof_nonincreasing : msg::proof_nondecreasing));
                else output.properties.emplace_back(language(drops ? msg::proof_monotone_down : msg::proof_monotone_up, arg));
                if (explain) {
                    const auto relation = drops ? "f(x) < f(y)" : "f(x) > f(y)";
                    output.properties.back() += " " + language(intervals ? msg::sayswho_adjacent : msg::sayswho_pairs, arg, relation);
                }
                return true;
            }
            const auto down = change(math, fn, x, y, k, drops, true);
            const auto up = change(math, fn, x, y, k, rises, true);
            section(output, language(msg::proof_nonmonotone, arg) + "\n    " + down + "\n    " + up);
            return false;
        }

        // On the full domain the decision diagram has canonical edges.
        // A satisfiable equality predicate alone would only prove existence.
        bool identical(const word& a, const word& b) {
            return a.signed_type == b.signed_type && a.digits == b.digits;
        }

        bool associative(const function& fn, detail_level level) {
            integers math(level == detail_level::full ? 135000 : 23000);
            execution q(math, fn);
            const auto xy = q.parameters(2, 0);
            const auto z = q.parameters(2, 1)[0];
            const auto l = q.run({ q.run(xy, 1), z }, 1);
            const auto r = q.run({ xy[0], q.run({ xy[1], z }, 1) }, 1);
            return identical(l, r);
        }

        // Search same-file pure maps, including encodings with a different
        // carrier. Every candidate must preserve the operation on all pairs.
        std::string homomorphism(const function& fn) {
            const auto& symbols = fn.file.symbols;
            std::vector<symbol_id> maps, operations;
            for (std::size_t i = 0; i < symbols.size() && i < 512; ++i) {
                const auto* sig = std::get_if<function_symbol>(&symbols[i].value);
                if (!sig || i == fn.id.index || sig->parameters.empty() || sig->parameters.size() > 2) continue;
                if (!std::holds_alternative<function_declaration>(fn.file.syntax.tree[sig->declaration].value)) continue;
                const auto id = symbol_id{ fn.id.file_index, i };
                const function peer(fn.context, id);
                if (!peer.effect_free() || !peer.syntax.body() || peer.syntax.external() || peer.syntax.is_lambda ||
                    (!is_integer(sig->return_type) && sig->return_type != type_symbol::boolean)) continue;
                if (peer.arity() == 1 && peer.type(0) == fn.type(0) && maps.size() < 4) maps.push_back(id);
                if (peer.arity() == 2 && peer.type(0) == peer.type(1) && peer.type(0) == sig->return_type && operations.size() < 6)
                    operations.push_back(id);
            }
            if (maps.empty() || operations.empty()) return {};
            integers math(45000);
            execution base(math, fn);
            const auto pair = base.parameters();
            const auto result = base.run(pair, 1);
            for (auto map : maps) {
                const function phi(fn.context, map);
                execution convert(math, phi);
                if (convert.domain(phi, { pair[0] }, false) != 1) continue;
                const auto x = convert.run({ pair[0] }, 1);
                if (std::ranges::all_of(x.digits, [](bit digit) { return digit < 2; }) ||
                    (phi.signature.return_type == fn.type(0) && identical(x, pair[0]))) continue;
                const auto y = convert.run({ pair[1] }, 1), lhs = convert.run({ result }, 1);
                for (auto op : operations) {
                    const function other(fn.context, op);
                    if (other.type(0) != phi.signature.return_type) continue;
                    execution combine(math, other);
                    if (combine.domain(other, { x, y }, false) != 1) continue;
                    const auto rhs = combine.run({ x, y }, 1);
                    if (!identical(lhs, rhs)) continue;
                    const std::string p(phi.name());
                    return p + "(" + std::string(fn.name()) + "(x, y)) == " + std::string(other.name()) + "(" + p + "(x), " + p + "(y))";
                }
            }
            return {};
        }

        void operation(integers& math, const function& fn, const arguments& inputs, bit domain, const word& result, detail_level level, report& output) {
            const auto& language = fn.language();
            execution q(math, fn);
            const arguments reversed{ inputs[1], inputs[0] };
            if (q.domain(fn, reversed, false) != domain) return;
            const auto swapped = q.run(reversed, domain);
            const bool commutes = !math.both(domain, invert(math.same(result, swapped)));
            if (commutes) output.properties.emplace_back(language(msg::proof_commutative));
            // For unrestricted carriers every nesting below is admissible.
            if (domain != 1 || fn.type(0) != fn.signature.return_type) return;
            const auto& x = inputs[0];
            const bool idempotent = identical(q.run({ x, x }, 1), x);
            const bool associates = associative(fn, level);
            if (associates) output.properties.emplace_back(language(msg::proof_associative));
            const std::string name(fn.name());
            std::string laws;
            auto add = [&](const std::string& text) {
                if (!laws.empty()) laws += "\n    ";
                laws += text;
            };
            if (idempotent) add(name + "(x, x) == x");
            std::string identity;
            const auto high_bit = std::uint64_t{ 1 } << (x.width() - 1);
            const std::array<std::uint64_t, 5> candidates{ 0, 1, ~std::uint64_t{}, high_bit, high_bit - 1 };
            std::vector<std::vector<bit>> seen;
            for (auto bits : candidates) {
                const auto e = constant(fn.type(0), bits);
                if (std::ranges::contains(seen, e.digits)) continue;
                seen.push_back(e.digits);
                const auto right = q.run({ x, e }, 1);
                if (!commutes && !identical(right, q.run({ e, x }, 1))) continue;
                const auto text = display(e, math.witness(1), fn.type(0));
                if (identical(right, x)) identity = text;
                else if (identical(right, e)) add(name + "(x, " + text + ") == " + name + "(" + text + ", x) == " + text);
            }
            if (!identity.empty()) add(name + "(x, " + identity + ") == " + name + "(" + identity + ", x) == x");
            if (!laws.empty()) section(output, language(msg::proof_laws, laws));
            if (associates && commutes && identity == "0" && is_integer(fn.type(0)) &&
                identical(result, math.binary(plus, inputs[0], inputs[1]).value))
                section(output, language(msg::proof_structure, additive_cycle(language, "2^" + std::to_string(x.width()), fn.parameter(1).name)));
            else if (associates && commutes && idempotent)
                section(output, language(msg::proof_structure, language(msg::proof_semilattice)));
            else if (associates && !identity.empty())
                section(output, language(msg::proof_structure, language(commutes ? msg::proof_commutative_monoid : msg::proof_monoid, identity)));
            if (level == detail_level::full) {
                if (const auto map = homomorphism(fn); !map.empty()) section(output, language(msg::proof_homomorphism, map));
            }
        }
    }

    proof_result explain_order(const function& fn, std::vector<symbol_id>& dependencies) {
        if (!fn.effect_free() || !fn.signature.dispatch_targets.empty() || !fn.arity() || fn.arity() > 2 || !is_integer(fn.signature.return_type)) throw incomplete::unsupported;
        if (!fn.well_formed()) throw incomplete::invalid;
        // As in discover(), do not silently narrow the advertised domain to
        // a stricter inferred precondition.
        integers math(150000);
        execution query(math, fn);
        query.record_dependencies(dependencies);
        const auto inputs = query.parameters();
        const auto domain = query.domain(fn, inputs);
        if (!domain) return {false, fn.language()(msg::proof_empty)};
        if (query.domain(fn, inputs, false) != domain) throw incomplete::partial;
        query.run(inputs, domain);
        bool established = true;
        std::string result;
        for (std::size_t k = 0; k < inputs.size(); ++k) {
            if (!is_integer(fn.type(k))) continue;
            report output;
            if (!order(fn, k, detail_level::full, output, true)) established = false;
            if (!result.empty()) result += "\n";
            if (!output.properties.empty()) result += output.properties.front();
            else if (!output.mathematics.empty()) result += output.mathematics;
            else result += fn.language()(msg::sayswho_no_pairs, fn.parameter(k).name);
        }
        if (result.empty()) throw incomplete::unsupported;
        return {established, std::move(result)};
    }

    void discover(integers& math, const function& fn, const arguments& inputs, bit domain, const word& result, detail_level level, report& output) {
        if (!result.width() || inputs.empty() || inputs.size() > 2 || !fn.effect_free()) return;
        try {
            execution check(math, fn);
            if (check.domain(fn, inputs, false) != domain) return;
            if (saturation(math, fn, inputs, domain, result, output)) return;
            if (inputs.size() == 2 && fn.type(0) == fn.type(1))
                operation(math, fn, inputs, domain, result, level, output);
        } catch (incomplete) {
            // Optional laws have their own budgets, independent of ordering.
        }
        if (!is_integer(fn.signature.return_type) || !output.mathematics.empty()) return;
        for (std::size_t k = 0; k < inputs.size(); ++k) {
            if (!is_integer(fn.type(k))) continue;
            try {
                order(fn, k, level, output);
            } catch (incomplete) {
                continue;
            }
        }
    }
} // namespace mamba::proof
