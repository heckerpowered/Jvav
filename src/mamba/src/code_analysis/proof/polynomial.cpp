#include "polynomial.h"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace mamba::proof {
    namespace {
        using enum token_kind;
        using namespace algebra;

        template<typename T, typename F>
        T attempt(T fallback, F evaluate) {
            try {
                return evaluate();
            } catch (incomplete) {
                return fallback;
            } catch (const std::overflow_error&) {
                return fallback;
            } catch (const std::range_error&) {
                return fallback;
            }
        }

        struct interval {
            integer low, high;
        };

        interval limits(type_symbol type) {
            const auto width = integer_width(type);
            if (!is_integer(type) || !width || width > 64) throw incomplete::unsupported;
            const auto limit = integer{1} << (width - !is_unsigned_integer(type));
            return { is_unsigned_integer(type) ? integer{0} : -limit, limit - 1 };
        }

        integer decimal(decimal_bound n) {
            return n.negative ? -integer(n.magnitude) : integer(n.magnitude);
        }

        std::vector<interval> input_ranges(const function& fn) {
            if (fn.arity() > 64) throw incomplete::budget;
            std::vector<interval> ranges;
            for (id i = 0; i < fn.arity(); ++i) {
                auto bounds = limits(fn.type(i));
                if (const auto* range = fn.scalar(fn.parameter(i))) {
                    if (range->lower) bounds.low = std::max(bounds.low, decimal(*range->lower));
                    if (range->upper) bounds.high = std::min(bounds.high, decimal(*range->upper));
                }
                ranges.push_back(bounds);
            }
            for (const auto& clause : fn.syntax.contracts.conditions) {
                if (clause.postcondition || clause.guard || clause.safety || clause.when_result_true) continue;
                const auto* index = std::get_if<id>(&clause.left);
                const auto* n = std::get_if<decimal_bound>(&clause.right);
                if (!index || *index >= ranges.size() || !n) continue;
                auto& [low, high] = ranges[*index];
                const auto value = decimal(*n);
                switch (clause.operation) {
                    case greater: low = std::max(low, value + 1); break;
                    case greater_equals: low = std::max(low, value); break;
                    case less: high = std::min(high, value - 1); break;
                    case less_equals: high = std::min(high, value); break;
                    case double_equals:
                        low = std::max(low, value);
                        high = std::min(high, value);
                        break;
                    default: break;
                }
            }
            for (const auto& range : ranges)
                if (range.low > range.high) throw incomplete::unsupported;
            return ranges;
        }

        struct value {
            id form;
            interval range;
            bool exact = true;
        };

        struct evaluator {
            expressions& pool;
            const function& fn;
            std::span<const interval> inputs;
            std::unordered_map<id, value> locals{};
            bool may_wrap = false;
            bool nonlinear = false;

            // The form always agrees modulo the output width. Never lift
            // a possibly wrapped narrow operation into a wider ring.
            value convert_to(value x, type_symbol type) {
                const auto bounds = limits(type);
                if (x.range.low >= bounds.low && x.range.high <= bounds.high) return x;
                if (integer_width(type) < integer_width(fn.signature.return_type)) throw incomplete::unsupported;
                may_wrap = true;
                return { x.form, bounds, false };
            }

            value literal(integer n) { return { pool.number(n), { n, n } }; }

            value combine(token_kind op, const value& x, const value& y, type_symbol type) {
                const auto& [a, b] = x.range;
                const auto& [c, d] = y.range;
                const bool exact = x.exact && y.exact;
                if (op == plus) return convert_to({ pool.sum(x.form, y.form), { a + c, b + d }, exact }, type);
                if (op == minus) return convert_to({ pool.subtract(x.form, y.form), { a - d, b - c }, exact }, type);
                if (op != star) throw incomplete::unsupported;
                nonlinear |= a != b && c != d;
                const std::array products{ a * c, a * d, b * c, b * d };
                auto [low, high] = std::ranges::minmax(products);
                if (exact && x.form == y.form) low = a <= 0 && b >= 0 ? integer{0} : std::min(a * a, b * b);
                return convert_to({ pool.multiply(x.form, y.form), { low, high }, exact }, type);
            }

            id slot(node_id node) const {
                const auto symbol = fn.file.symbol_for(node);
                if (!symbol || symbol->file_index != fn.id.file_index) throw incomplete::unsupported;
                return symbol->index;
            }

            value read(node_id node, unsigned depth = 0) {
                pool.step();
                if (depth >= 96) throw incomplete::budget;
                const auto* bound = fn.file.expression_for(node);
                if (!bound || !is_integer(bound->type)) throw incomplete::unsupported;
                const auto& syntax = fn.file.syntax.tree[node].value;
                auto child = [&](node_id n) { return read(n, depth + 1); };
                auto finish = [&](value v) { return convert_to(convert_to(v, bound->type), bound->converted_type()); };
                if (fn.is_literal(node)) {
                    if (const auto* n = std::get_if<std::int32_t>(&bound->constant)) return finish(literal(*n));
                    if (const auto* n = std::get_if<sized_integer>(&bound->constant)) {
                        if (integer_width(n->type) > 64) throw incomplete::unsupported;
                        return finish(literal(integer(n->decimal)));
                    }
                    throw incomplete::unsupported;
                }
                if (std::holds_alternative<name_expression>(syntax)) {
                    const auto found = locals.find(slot(node));
                    if (found == locals.end()) throw incomplete::unsupported;
                    return finish(found->second);
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return finish(child(group->expression));
                if (!bound->operation || bound->operation->property || bound->operation->bit_offset) throw incomplete::unsupported;
                if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    const auto v = child(unary->operand);
                    if (unary->operation == plus || (unary->operation == open_parenthesis && !unary->interval)) return finish(v);
                    if (unary->operation == minus) return finish(combine(minus, literal(0), v, bound->operation->operand_type));
                }
                if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                    if (binary->expanded_fold || binary->field_placement) throw incomplete::unsupported;
                    const auto left = child(binary->left);
                    const auto right = child(binary->right);
                    return finish(combine(binary->operation, left, right, bound->operation->operand_type));
                }
                throw incomplete::unsupported;
            }

            void update(node_id node) {
                const auto& syntax = fn.file.syntax.tree[node].value;
                if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                    const auto i = slot(node);
                    const auto* item = std::get_if<variable_symbol>(&fn.file.symbols.at(i).value);
                    if (!item || !item->type || var->iteration_parameter) throw incomplete::unsupported;
                    locals[i] = convert_to(read(var->initializer), *item->type);
                    return;
                }
                const auto* assign = std::get_if<assignment_expression>(&syntax);
                const auto* bound = fn.file.expression_for(node);
                if (!assign || !bound || !std::holds_alternative<name_expression>(fn.file.syntax.tree[assign->target].value))
                    throw incomplete::unsupported;
                const auto found = locals.find(slot(assign->target));
                if (found == locals.end()) throw incomplete::unsupported;
                auto v = read(assign->value);
                if (assign->operation != equals) {
                    if (!bound->operation || bound->operation->property || bound->operation->operand_type != bound->type)
                        throw incomplete::unsupported;
                    v = combine(bound->operation->operation, found->second, v, bound->type);
                }
                found->second = convert_to(v, bound->type);
            }

            value result(std::optional<node_id> site = {}) {
                limits(fn.signature.return_type);
                const auto* graph = fn.file.flow_for(fn.signature.declaration);
                if (!graph || !fn.syntax.body() || fn.signature.noreturn || fn.syntax.contracts.constant_time ||
                    fn.signature.variadic || fn.syntax.has_receiver() || fn.syntax.has_constant_parameters() ||
                    !fn.syntax.patterns.empty() || fn.syntax.template_origin || !fn.syntax.machine_target.empty() ||
                    !fn.syntax.contracts.ownership.empty() || !fn.syntax.contracts.memory.empty()) throw incomplete::unsupported;
                const auto& entry = graph->blocks.at(graph->entry.index);
                const auto* exit = std::get_if<return_terminator>(&entry.terminator);
                if (!exit || !entry.handlers.empty() || !entry.release_on_entry.empty()) throw incomplete::unsupported;
                const auto& statement = std::get<return_statement>(fn.file.syntax.tree[exit->statement].value);
                if (!statement.expression || (site && site->index != statement.expression->index)) throw incomplete::unsupported;
                for (id i = 0; i < fn.arity(); ++i) {
                    const auto& param = std::get<parameter_symbol>(fn.parameter(i).value);
                    if (param.borrow != borrow_kind::none || param.view_type || param.default_function) throw incomplete::unsupported;
                    locals.emplace(fn.signature.parameters[i].index, value{ pool.parameter(i), inputs[i] });
                }
                for (const auto op : entry.operations) update(op);
                return convert_to(read(*statement.expression), fn.signature.return_type);
            }
        };

        constexpr std::size_t display_limit = 120;

        std::string formula(const function& fn, const polynomial& p) {
            if (p.size() > 12) return {};
            std::string result;
            for (const auto& [term, c] : p) {
                if (result.empty()) {
                    if (c < 0) result += "-";
                } else result += c < 0 ? " - " : " + ";
                const integer magnitude = c < 0 ? -c : c;
                bool factor = term.empty() || magnitude != 1;
                if (factor) result += magnitude.str();
                for (const auto i : term) {
                    if (factor) result += " * ";
                    result += fn.parameter(i).name;
                    factor = true;
                }
                if (result.size() > display_limit) return {};
            }
            return result.empty() ? "0" : result;
        }

        // Retain a short factored expression when its expansion is too
        // large. Bound traversal as well as output for shared subtrees.
        std::string factored_formula(const function& fn, const expressions& pool, id root) {
            std::string text;
            auto append = [&](this auto& self, id i, bool factor, unsigned depth) -> bool {
                if (depth >= 96 || text.size() > display_limit) return false;
                const auto& node = pool[i];
                if (node.op == kind::number) text += node.value.str();
                else if (node.op == kind::parameter) text += fn.parameter(node.value.convert_to<id>()).name;
                else {
                    const bool product = node.op == kind::product;
                    if (factor && !product) text += "(";
                    for (std::size_t j = 0; j < node.children.size();) {
                        if (j) text += product ? " * " : " + ";
                        const auto child = node.children[j];
                        if (!self(child, product, depth + 1)) return false;
                        const auto begin = j++;
                        if (!product || pool[child].op == kind::number) continue;
                        while (j < node.children.size() && node.children[j] == child) ++j;
                        if (j - begin > 1) {
                            static constexpr std::string_view digits[] = { "⁰", "¹", "²", "³", "⁴", "⁵", "⁶", "⁷", "⁸", "⁹" };
                            for (const auto digit : std::to_string(j - begin)) text += digits[digit - '0'];
                        }
                    }
                    if (factor && !product) text += ")";
                }
                return text.size() <= display_limit;
            };
            return append(root, false, 0) ? text : std::string{};
        }

        void record_nonnegative(const function& fn, report& output) {
            auto lower_bound = [](const comparison_contract& test) -> std::optional<integer> {
                if (!test.postcondition || test.guard || test.when_result_true ||
                    !std::holds_alternative<result_operand>(test.left)) return {};
                const auto* n = std::get_if<decimal_bound>(&test.right);
                if (!n) return {};
                if (test.operation == greater) return decimal(*n) + 1;
                if (test.operation == greater_equals || test.operation == double_equals) return decimal(*n);
                return {};
            };
            auto covered = [&](const comparison_contract& test) {
                const auto low = lower_bound(test);
                return low && *low >= 0;
            };
            std::erase_if(output.conditions, [&](const comparison_contract& test) {
                const auto low = lower_bound(test);
                return low && *low < 0 && test.operation != double_equals;
            });
            if (!std::ranges::any_of(output.conditions, covered) && !std::ranges::any_of(fn.syntax.contracts.conditions, covered))
                output.conditions.push_back({ true, result_operand{}, greater_equals, decimal_bound{} });
        }

        bool equal(expressions& pool, id left, id right) {
            return left == right || pool.expand(left) == pool.expand(right);
        }
    }

    bool same_polynomial(const function& before, const function& after) {
        const auto width = integer_width(before.signature.return_type);
        if (!width || width > 64 || before.signature.return_type != after.signature.return_type) return false;
        return attempt(false, [&] {
            expressions pool(width);
            const auto a = evaluator{ pool, before, input_ranges(before) }.result();
            const auto b = evaluator{ pool, after, input_ranges(after) }.result();
            return equal(pool, a.form, b.form);
        });
    }

    bool polynomial_bound(const function& fn, node_id site, const comparison_contract& clause, const function* helper) {
        return attempt(false, [&] {
            const bool first = std::holds_alternative<result_operand>(clause.left);
            const auto& other = first ? clause.right : clause.left;
            const auto ranges = input_ranges(fn);
            expressions pool;
            evaluator body{ pool, fn, ranges };
            auto left = body.result(site);
            auto operand = [&]() -> value {
                if (helper) return evaluator{ pool, *helper, ranges }.result();
                if (const auto* n = std::get_if<decimal_bound>(&other)) return body.literal(decimal(*n));
                if (const auto* i = std::get_if<id>(&other); i && *i < ranges.size()) return { pool.parameter(*i), ranges[*i] };
                throw incomplete::unsupported;
            };
            auto right = operand();
            if (!left.exact || !right.exact) return false;
            const auto op = clause.operation;
            if (op == double_equals) return equal(pool, left.form, right.form);
            if (op != less && op != less_equals && op != greater && op != greater_equals) return false;
            if (first == (op == less || op == less_equals)) std::swap(left, right);
            const bool strict = op == less || op == greater;
            if (left.range.low >= right.range.high + strict) return true;
            auto delta = pool.subtract(left.form, right.form);
            if (strict) delta = pool.subtract(delta, pool.number(1));
            return sum_of_squares(pool.expand(delta), fn.arity());
        });
    }

    polynomial_result infer_polynomial(const function& fn, report& output) {
        if (!fn.effect_free()) return polynomial_result::unavailable;
        return attempt(polynomial_result::unavailable, [&] {
            expressions pool;
            const auto ranges = input_ranges(fn);
            evaluator body{ pool, fn, ranges };
            const auto result = body.result();
            if (!body.nonlinear) return polynomial_result::unavailable;
            const auto* p = attempt(static_cast<const polynomial*>(nullptr), [&] { return &pool.expand(result.form); });
            auto text = p ? formula(fn, *p) : std::string{};
            if (text.empty()) text = factored_formula(fn, pool, result.form);
            if (!text.empty()) {
                if (result.exact) output.ensures.push_back("result == " + text);
                else output.ensures.push_back("result ≡ " + text + " (mod 2^" + std::to_string(integer_width(fn.signature.return_type)) + ")");
            }
            if (result.exact && !is_unsigned_integer(fn.signature.return_type)) {
                if (result.range.low >= 0 || (p && attempt(false, [&] { return sum_of_squares(*p, fn.arity()); })))
                    record_nonnegative(fn, output);
            }
            return body.may_wrap ? polynomial_result::may_wrap : polynomial_result::exact;
        });
    }
} // namespace mamba::proof
