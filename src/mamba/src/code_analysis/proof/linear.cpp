#include "model.h"

#include <boost/multiprecision/cpp_int.hpp>

#include <algorithm>
#include <array>
#include <stdexcept>

namespace mamba::proof {
    namespace {
        using enum token_kind;
        using integer = boost::multiprecision::checked_int256_t;

        struct affine {
            integer offset{};
            std::array<integer, 12> coefficients{};

            static affine variable(std::size_t index) {
                affine result;
                if (index >= result.coefficients.size()) throw incomplete::budget;
                result.coefficients[index] = 1;
                return result;
            }

            affine operator*(const integer& scale) const {
                auto result = *this;
                result.offset *= scale;
                for (auto& c : result.coefficients) c *= scale;
                return result;
            }

            affine operator+(const affine& other) const {
                auto result = *this;
                result.offset += other.offset;
                for (std::size_t i = 0; i < coefficients.size(); ++i) result.coefficients[i] += other.coefficients[i];
                return result;
            }

            affine operator-(const affine& other) const { return *this + other * -1; }
            bool constant() const { return std::ranges::all_of(coefficients, [](const auto& c) { return c == 0; }); }
        };

        // Every row denotes a nonpositive affine form. Strict inequalities can
        // move by one because all inputs, intermediates and quotients are integers.
        affine inequality(const affine& a, token_kind op, const affine& b) {
            switch (op) {
                case less: return a - b + affine{ 1 };
                case less_equals: return a - b;
                case greater: return b - a + affine{ 1 };
                case greater_equals: return b - a;
                default: throw incomplete::unsupported;
            }
        }

        std::pair<integer, integer> limits(type_symbol type) {
            const auto width = integer_width(type);
            if (!width || width > 64) throw incomplete::unsupported;
            const auto limit = integer{ 1 } << (width - !is_unsigned_integer(type));
            return { is_unsigned_integer(type) ? integer{ 0 } : -limit, limit - 1 };
        }

        struct linear_proof {
            const function& root;
            std::vector<affine> facts;
            std::size_t variables = 0;
            unsigned remaining = 8192;
            arguments candidate;

            explicit linear_proof(const function& root) : root(root) {}

            void step() {
                if (!remaining) throw incomplete::budget;
                --remaining;
            }

            // Fourier-Motzkin elimination on the negated goal. Only a
            // contradiction in the relaxation certifies the integer property.
            bool implies(const affine& goal) {
                if (goal.constant()) return goal.offset <= 0;
                auto rows = facts;
                rows.push_back(affine{ 1 } - goal);
                for (auto i = variables; i-- > 0;) {
                    std::vector<affine> next;
                    for (const auto& a : rows) {
                        step();
                        const auto& x = a.coefficients[i];
                        if (x == 0) next.push_back(a);
                        if (x <= 0) continue;
                        for (const auto& b : rows) {
                            const auto& y = b.coefficients[i];
                            if (y >= 0) continue;
                            step();
                            const auto combined = a * -y + b * x;
                            if (!combined.constant()) next.push_back(combined);
                            else if (combined.offset > 0) return true;
                            if (next.size() > 128) throw incomplete::budget;
                        }
                    }
                    rows = std::move(next);
                }
                return std::ranges::any_of(rows, [](const affine& row) { return row.constant() && row.offset > 0; });
            }

            // On the diagonal x1 = ... = xk = t, the form is offset + slope*t.
            // Try the first positive t outside the representation. Only replay
            // can establish whether that input actually violates the contract.
            arguments crossing(const affine& value, const integer& low, const integer& high) const {
                if (value.offset < low || value.offset > high) return {};
                integer slope = 0;
                for (std::size_t i = 0; i < variables; ++i) {
                    if (i >= root.arity() && value.coefficients[i] != 0) return {};
                    slope += value.coefficients[i];
                }
                if (!slope) return {};
                const integer t = 1 + (slope > 0 ? (high - value.offset) / slope : (value.offset - low) / -slope);
                arguments inputs;
                for (std::size_t i = 0; i < root.arity(); ++i) {
                    const auto x = value.coefficients[i] == 0 ? integer{ 0 } : t;
                    if (x > limits(root.type(i)).second) return {};
                    inputs.push_back(constant(root.type(i), static_cast<std::uint64_t>(x)));
                }
                return inputs;
            }

            void fits(const affine& value, type_symbol type) {
                const auto [low, high] = limits(type);
                if (implies(affine{ low } - value) && implies(value - affine{ high })) return;
                candidate = crossing(value, low, high);
                throw incomplete::unsupported;
            }

            affine divide(const affine& numerator, const integer& divisor) {
                if (divisor <= 0) throw incomplete::unsupported;
                const auto quotient = affine::variable(variables++);
                const auto remainder = numerator - quotient * divisor;
                // Truncation toward zero always gives |remainder| < divisor.
                // Retain the sign when known, otherwise use both possibilities.
                const auto low = implies(numerator * -1) ? integer{ 0 } : 1 - divisor;
                const auto high = implies(numerator) ? integer{ 0 } : divisor - 1;
                facts.push_back(affine{ low } - remainder);
                facts.push_back(remainder - affine{ high });
                return quotient;
            }

            affine read(const function& fn, node_id node, std::span<const affine> inputs, unsigned depth = 0) {
                step();
                if (depth >= 48) throw incomplete::budget;
                const auto* bound = fn.file.expression_for(node);
                if (!bound || !is_integer(bound->type)) throw incomplete::unsupported;
                const auto& syntax = fn.file.syntax.tree[node].value;
                auto child = [&](node_id id) { return read(fn, id, inputs, depth + 1); };
                auto finish = [&](const affine& value) {
                    // Even a temporary that is widened later must not wrap.
                    fits(value, bound->type);
                    if (bound->converted_type() != bound->type) fits(value, bound->converted_type());
                    return value;
                };
                if (fn.is_literal(node)) {
                    if (const auto* n = std::get_if<std::int32_t>(&bound->constant)) return finish(affine{ *n });
                    if (const auto* n = std::get_if<sized_integer>(&bound->constant)) {
                        if (integer_width(n->type) > 64) throw incomplete::unsupported;
                        return finish(affine{ integer(n->decimal) });
                    }
                }
                if (std::holds_alternative<name_expression>(syntax)) {
                    const auto id = fn.file.symbol_for(node);
                    for (std::size_t i = 0; i < inputs.size(); ++i) {
                        if (id != fn.signature.parameters[i]) continue;
                        if (bound->type != fn.type(i)) throw incomplete::unsupported;
                        if (bound->converted_type() != bound->type) fits(inputs[i], bound->converted_type());
                        return inputs[i];
                    }
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    const auto value = child(group->expression);
                    if (bound->converted_type() != bound->type) fits(value, bound->converted_type());
                    return value;
                }
                if (!bound->operation || bound->operation->property) throw incomplete::unsupported;
                if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    if (unary->operation == minus) return finish(child(unary->operand) * -1);
                    if (unary->operation == plus || (unary->operation == open_parenthesis && !unary->interval))
                        return finish(child(unary->operand));
                }
                if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                    if (binary->field_placement || binary->expanded_fold) throw incomplete::unsupported;
                    const auto a = child(binary->left);
                    const auto b = child(binary->right);
                    if (binary->operation == plus) return finish(a + b);
                    if (binary->operation == minus) return finish(a - b);
                    if (binary->operation == star && a.constant()) return finish(b * a.offset);
                    if (binary->operation == star && b.constant()) return finish(a * b.offset);
                    if (binary->operation == slash && b.constant()) return finish(divide(a, b.offset));
                }
                throw incomplete::unsupported;
            }

            // Split the actual helper body on its comparisons. A function
            // named min or max has no special meaning to the proof.
            bool check(const function& helper, const control_flow_graph& graph, block_id id, std::span<const affine> args,
                       const affine& result, token_kind op, bool result_first, unsigned depth = 0) {
                step();
                if (depth >= 12) throw incomplete::budget;
                const auto& block = graph.blocks.at(id.index);
                if (!block.operations.empty() || !block.handlers.empty() || !block.release_on_entry.empty()) return false;
                const auto& tree = helper.file.syntax.tree;
                if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                    const auto expr = std::get<return_statement>(tree[exit->statement].value).expression;
                    if (!expr) return false;
                    const auto value = read(helper, *expr, args);
                    fits(value, helper.signature.return_type);
                    return implies(result_first ? inequality(result, op, value) : inequality(value, op, result));
                }
                const auto* branch = std::get_if<conditional_jump>(&block.terminator);
                if (!branch) return false;
                auto condition = branch->condition;
                while (const auto* group = std::get_if<parenthesized_expression>(&tree[condition].value)) condition = group->expression;
                const auto* cmp = std::get_if<binary_expression>(&tree[condition].value);
                const auto* bound = helper.file.expression_for(condition);
                if (!cmp || !bound || !bound->operation || bound->operation->property ||
                    cmp->field_placement || cmp->expanded_fold) return false;
                const auto a = read(helper, cmp->left, args);
                const auto b = read(helper, cmp->right, args);
                const auto test = inequality(a, cmp->operation, b);
                const auto count = facts.size();
                const auto slots = variables;
                facts.push_back(test);
                if (!check(helper, graph, branch->if_true, args, result, op, result_first, depth + 1)) return false;
                facts.resize(count);
                variables = slots;
                facts.push_back(affine{ 1 } - test);
                return check(helper, graph, branch->if_false, args, result, op, result_first, depth + 1);
            }

            bool prove(node_id site, const comparison_contract& clause) {
                const auto& fn = root;
                const bool first = std::holds_alternative<result_operand>(clause.left);
                if (!first && !std::holds_alternative<result_operand>(clause.right)) return false;
                if (!fn.effect_free() || clause.operation == double_equals || clause.operation == bang_equals) return false;
                const auto& tree = fn.file.syntax.tree;
                const auto* body = fn.file.flow_for(fn.signature.declaration);
                if (!body) return false;
                const auto& block = body->blocks.at(body->entry.index);
                const auto* exit = std::get_if<return_terminator>(&block.terminator);
                if (!exit || !block.operations.empty() || !block.handlers.empty() || !block.release_on_entry.empty()) return false;
                const auto expr = std::get<return_statement>(tree[exit->statement].value).expression;
                if (!expr || expr->index != site.index) return false;
                std::vector<affine> inputs;
                for (std::size_t i = 0; i < fn.arity(); ++i) {
                    const auto [low, high] = limits(fn.type(i));
                    const auto x = affine::variable(variables++);
                    inputs.push_back(x);
                    facts.push_back(affine{ low } - x);
                    facts.push_back(x - affine{ high });
                }
                auto atom = [&](const contract_operand& term) {
                    if (const auto* i = std::get_if<std::size_t>(&term)) return inputs.at(*i);
                    if (const auto* n = std::get_if<decimal_bound>(&term))
                        return affine{ n->negative ? -integer(n->magnitude) : integer(n->magnitude) };
                    throw incomplete::unsupported;
                };
                for (const auto& requirement : fn.syntax.contracts.conditions) {
                    if (requirement.postcondition || requirement.guard || requirement.safety) continue;
                    facts.push_back(inequality(atom(requirement.left), requirement.operation, atom(requirement.right)));
                }
                const auto result = read(fn, site, inputs);
                fits(result, fn.signature.return_type);
                const auto& other = first ? clause.right : clause.left;
                const auto* term = std::get_if<contract_call>(&other);
                if (!term) return implies(first ? inequality(result, clause.operation, atom(other)) :
                                                 inequality(atom(other), clause.operation, result));
                const auto* call = std::get_if<call_expression>(&tree[term->expression].value);
                const auto id = fn.file.symbol_for(term->expression);
                if (!call || !id || call->defaults_used) return false;
                const function helper(fn.context, *id);
                if (helper.syntax.evaluation != evaluation_policy::constant_capable || !helper.effect_free() ||
                    !helper.unrestricted_integer_parameters() || !helper.well_formed() || helper.arity() != call->arguments.size()) return false;
                const auto* graph = helper.file.flow_for(helper.signature.declaration);
                if (!graph || !helper.syntax.body() || helper.signature.noreturn) return false;
                std::vector<affine> args;
                for (auto arg : call->arguments) {
                    args.push_back(read(fn, arg, inputs));
                    fits(args.back(), helper.type(args.size() - 1));
                }
                return check(helper, *graph, graph->entry, args, result, clause.operation, first);
            }
        };
    }

    linear_check linear_postcondition(const function& fn, node_id site, const comparison_contract& clause) {
        linear_proof proof(fn);
        try {
            return { proof.prove(site, clause), {} };
        } catch (incomplete) {
            return { false, std::move(proof.candidate) };
        } catch (const std::overflow_error&) {
            return {};
        } catch (const std::range_error&) {
            return {};
        }
    }
} // namespace mamba::proof
