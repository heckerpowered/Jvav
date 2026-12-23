#include "polynomial.h"
#include "induction.h"

#include <messages.h>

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

        // Within a proved complete period, keep floor(i*y/x) symbolic.
        // Remainders use the very same symbol via r = i*y - x*q.
        struct period_basis {
            id dividend, divisor, quotient;
            integer max_quotient, max_remainder;
            bool used = false;
        };

        struct evaluator {
            expressions& pool;
            const function& fn;
            std::span<const interval> inputs;
            std::unordered_map<id, value> locals{};
            bool may_wrap = false;
            bool nonlinear = false;
            period_basis* period = nullptr;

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
                if (period && (op == slash || op == percent)) {
                    if (!exact || a < 0 || c < 1 || pool.expand(x.form) != pool.expand(period->dividend) ||
                        pool.expand(y.form) != pool.expand(period->divisor)) throw incomplete::unsupported;
                    period->used = true;
                    if (op == slash) return convert_to({ period->quotient, { 0, period->max_quotient } }, type);
                    const auto r = pool.subtract(x.form, pool.multiply(y.form, period->quotient));
                    return convert_to({ r, { 0, period->max_remainder } }, type);
                }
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
                if (!bound->operation || bound->operation->property || bound->operation->bit_projection()) throw incomplete::unsupported;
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

        std::string formula(const function& fn, const polynomial& p, std::string_view extra = {}) {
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
                    if (i < fn.arity()) result += fn.parameter(i).name;
                    else if (i == fn.arity() && !extra.empty()) result += extra;
                    else return {};
                    factor = true;
                }
                if (result.size() > display_limit) return {};
            }
            return result.empty() ? "0" : result;
        }

        // Retain a short factored expression when its expansion is too
        // large. Bound traversal as well as output for shared subtrees.
        std::string factored_formula(const function& fn, const expressions& pool, id root, bool source = false) {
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
                        if (source || !product || pool[child].op == kind::number) continue;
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

        // A univariate polynomial in ascending powers, divided once at the
        // end. Machine operations must be exact before we use this model.
        using coefficients = std::vector<integer>;

        struct series {
            std::size_t parameter;
            coefficients numerator;
            integer divisor = 1;
        };

        integer evaluate(const coefficients& p, const integer& x) {
            integer result = 0;
            for (auto i = p.rbegin(); i != p.rend(); ++i) result = result * x + *i;
            return result;
        }

        coefficients univariate(const polynomial& p, id parameter) {
            coefficients result(1);
            for (const auto& [term, c] : p) {
                if (term.size() > 9 || !std::ranges::all_of(term, [&](id i) { return i == parameter; }))
                    throw incomplete::unsupported;
                if (result.size() <= term.size()) result.resize(term.size() + 1);
                result[term.size()] = c;
            }
            return result;
        }

        // Nonnegative forward differences at L imply a nondecreasing
        // polynomial on all integers >= L, by the Newton series identity.
        // In particular n*(n-1) is nonnegative even at n == 0.
        std::optional<interval> monotone_bounds(const coefficients& p, interval range) {
            std::vector<integer> column;
            for (id i = 0; i < p.size(); ++i) column.push_back(evaluate(p, range.low + i));
            const auto low = column.front();
            while (column.size() > 1) {
                for (id i = 1; i < column.size(); ++i) column[i - 1] = column[i] - column[i - 1];
                column.pop_back();
                if (column.front() < 0) return {};
            }
            return interval{ low, evaluate(p, range.high) };
        }

        // Solve S(0)=0 and S(i+1)-S(i)=term(i) over the rationals.
        // (degree+1)! clears all denominators during elimination.
        series antidifference(id parameter, coefficients term) {
            series s{ parameter, coefficients(term.size() + 1) };
            for (id i = 2; i <= term.size(); ++i) s.divisor *= i;
            for (auto& c : term) c *= s.divisor;
            for (id i = term.size(); i; --i) {
                if (term[i - 1] % i) throw incomplete::unsupported;
                s.numerator[i] = term[i - 1] / i;
                integer binomial = 1;
                for (id j = 0; j < i; ++j) {
                    term[j] -= s.numerator[i] * binomial;
                    binomial = binomial * (i - j) / (j + 1);
                }
            }
            auto common = s.divisor;
            for (const auto& c : s.numerator) common = boost::multiprecision::gcd(common, c);
            for (auto& c : s.numerator) c /= common;
            s.divisor /= common;
            return s;
        }

        series loop_series(const function& fn) {
            const auto loop = additive_recurrence(fn);
            if (!loop || !loop->limit || loop->type != fn.signature.return_type) throw incomplete::unsupported;
            expressions pool;
            const auto inputs = input_ranges(fn);
            evaluator body{ pool, fn, inputs };
            // No other variable is available: a dependency on the accumulator
            // or a changing parameter is not an independent summand.
            const interval indices{ 0, loop->limit - 1 };
            body.locals.emplace(loop->index.index, value{ pool.parameter(loop->count), indices });
            const auto term = body.convert_to(body.read(loop->term), loop->type);
            if (!term.exact) throw incomplete::unsupported;
            auto p = univariate(pool.expand(term.form), loop->count);
            if (term.range.low < 0) {
                const auto range = monotone_bounds(p, indices);
                if (!range || range->low < 0) throw incomplete::unsupported;
            }
            auto s = antidifference(loop->count, std::move(p));
            const auto total = evaluate(s.numerator, loop->limit);
            if (total < 0 || total % s.divisor || total / s.divisor > limits(loop->type).high)
                throw incomplete::unsupported;
            return s;
        }

        series returned_series(const function& fn, std::optional<node_id> site = {}) {
            if (!fn.syntax.body() || fn.syntax.external() || !is_integer(fn.signature.return_type)) throw incomplete::unsupported;
            const auto& tree = fn.file.syntax.tree;
            const auto* block = std::get_if<block_statement>(&tree[*fn.syntax.body()].value);
            if (!block || block->statements.size() != 1 || block->requires_constant || block->architecture_scope)
                throw incomplete::unsupported;
            const auto* exit = std::get_if<return_statement>(&tree[block->statements[0]].value);
            if (!exit || !exit->expression || (site && site->index != exit->expression->index)) throw incomplete::unsupported;
            auto node = *exit->expression;
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
            expressions pool;
            const auto inputs = input_ranges(fn);
            evaluator body{ pool, fn, inputs };
            for (id i = 0; i < fn.arity(); ++i) {
                const auto& param = std::get<parameter_symbol>(fn.parameter(i).value);
                if (param.borrow != borrow_kind::none || param.view_type) throw incomplete::unsupported;
                body.locals.emplace(fn.signature.parameters[i].index, value{ pool.parameter(i), inputs[i] });
            }
            integer divisor = 1;
            if (const auto* division = std::get_if<binary_expression>(&tree[node].value); division && division->operation == slash) {
                const auto* op = fn.file.expression_for(node);
                if (!op || !op->operation || op->type != fn.signature.return_type || op->operation->operand_type != op->type ||
                    !fn.is_literal(division->right)) throw incomplete::unsupported;
                const auto d = body.read(division->right);
                if (!d.exact || d.range.low != d.range.high || d.range.low < 1) throw incomplete::unsupported;
                divisor = d.range.low;
                node = division->left;
            }
            const auto v = body.convert_to(body.read(node), fn.signature.return_type);
            if (!v.exact) throw incomplete::unsupported;
            const auto& p = pool.expand(v.form);
            id parameter = 0;
            for (const auto& [term, _] : p) if (!term.empty()) parameter = term.front();
            if (parameter >= fn.arity()) throw incomplete::unsupported;
            return { parameter, univariate(p, parameter), divisor };
        }

        bool quotient_bound(const function& fn, node_id site, const comparison_contract& clause) {
            if (!std::holds_alternative<result_operand>(clause.left) || clause.guard || clause.when_result_true) return false;
            const auto* bound = std::get_if<decimal_bound>(&clause.right);
            if (!bound) return false;
            const auto s = returned_series(fn, site);
            if (s.divisor == 1) return false;
            const auto range = monotone_bounds(s.numerator, input_ranges(fn)[s.parameter]);
            if (!range) return false;
            const auto n = decimal(*bound);
            switch (clause.operation) {
                case greater_equals: return range->low / s.divisor >= n;
                case greater: return range->low / s.divisor > n;
                case less_equals: return range->high / s.divisor <= n;
                case less: return range->high / s.divisor < n;
                default: return false;
            }
        }

        std::string closed_form(const function& fn, const series& s, bool for_source = true) {
            const auto& name = fn.parameter(s.parameter).name;
            const auto t = fn.signature.return_type;
            const auto x = !for_source || fn.type(s.parameter) == t ? name : "(" + name + " as " + fn.context.declarations.spelling(t) + ")";
            std::string text;
            bool grouped = false;
            for (auto i = s.numerator.rbegin(); i != s.numerator.rend(); ++i) {
                if (!text.empty()) {
                    if (grouped) text = "(" + text + ")";
                    text = text == "1" ? x : text + " * " + x;
                    grouped = false;
                }
                if (!*i) continue;
                if (text.empty()) text = i->str();
                else {
                    text += *i < 0 ? " - " : " + ";
                    const integer n = *i < 0 ? -*i : *i;
                    text += n.str();
                    grouped = true;
                }
            }
            if (text.empty()) text = "0";
            if (s.divisor != 1) {
                if (grouped) text = "(" + text + ")";
                text += " / " + s.divisor.str();
            }
            if (text.size() > display_limit) throw incomplete::budget;
            return text;
        }

        bool equal(expressions& pool, id left, id right) {
            return left == right || pool.expand(left) == pool.expand(right);
        }
        // Sum by linearity. Each entry is twice the sum of one basis
        // element. Keeping the factor of two through substitution avoids
        // introducing either fractions or an unsound integer division.
        id twice_linear(expressions& pool, id form, id weight, std::span<const id> moments) {
            auto total = pool.number(0);
            for (const auto& [factors, c] : pool.expand(form)) {
                auto coefficient = pool.number(c);
                auto sum = weight;
                bool varying = false;
                for (const auto factor : factors) {
                    if (factor < 2) coefficient = pool.multiply(coefficient, pool.parameter(factor));
                    else {
                        if (varying || factor - 2 >= moments.size()) throw incomplete::unsupported;
                        sum = moments[factor - 2];
                        varying = true;
                    }
                }
                total = pool.sum(total, pool.multiply(coefficient, sum));
            }
            return total;
        }

        periodic_result periodic_series(const function& fn, const periodic_loop& loop) {
            expressions pool;
            auto inputs = input_ranges(fn);
            evaluator body{ pool, fn, inputs };
            auto declarations = [&](std::span<const node_id> nodes) {
                for (const auto stmt : nodes) {
                    const auto* decl = std::get_if<variable_declaration>(&fn.file.syntax.tree[stmt].value);
                    if (!decl || decl->requires_constant || fn.file.symbols.at(body.slot(stmt)).scalar) throw incomplete::unsupported;
                    body.update(stmt);
                }
            };
            auto type = [&](symbol_id id) {
                const auto* variable = std::get_if<variable_symbol>(&fn.context[id].value);
                if (!variable || !variable->type || fn.context[id].scalar) throw incomplete::unsupported;
                return *variable->type;
            };
            for (id i = 0; i < 2; ++i) {
                inputs[i].low = 1;
                body.locals.emplace(fn.signature.parameters[i].index, value{ pool.parameter(i), inputs[i] });
            }
            declarations(loop.initializers);
            const auto first = body.convert_to(body.read(loop.begin), type(loop.index));
            const auto last = body.read(loop.end);
            if (body.may_wrap) throw incomplete::unsupported;
            const auto one = pool.number(1), two = pool.number(2);
            auto low = loop.descending ? last.form : first.form;
            auto high = loop.descending ? first.form : last.form;
            if (!loop.inclusive) {
                if (loop.descending) low = pool.sum(low, one);
                else high = pool.subtract(high, one);
            }
            // Normalize the iteration set, independently of order. Either
            // endpoint may be present: q(0)=0 and q(x)=y.
            const bool from_zero = equal(pool, low, pool.number(0));
            if (!from_zero && !equal(pool, low, one)) throw incomplete::unsupported;
            id count = 0;
            while (count < 2 && !equal(pool, high, pool.parameter(count)) &&
                   !equal(pool, high, pool.subtract(pool.parameter(count), one))) ++count;
            if (count == 2) throw incomplete::unsupported;
            const auto x = pool.parameter(count), y = pool.parameter(1 - count);
            const bool through_x = equal(pool, high, x);
            const auto x_max = inputs[count].high, y_max = inputs[1 - count].high;
            const auto index_max = x_max - !through_x;
            const auto counter = limits(type(loop.index));
            if (index_max + !loop.descending > counter.high || (loop.descending && from_zero && counter.low == 0))
                throw incomplete::unsupported;

            const auto index = pool.parameter(2), q = pool.parameter(3);
            period_basis period{ pool.multiply(index, y), x, q, y_max - !through_x, x_max - 1 };
            body.locals.emplace(loop.index.index, value{ index, { !from_zero, index_max } });
            body.period = &period;
            declarations(loop.temporaries);
            const auto term = body.convert_to(body.read(loop.term), type(loop.accumulator));
            body.period = nullptr;
            if (!period.used || !term.exact || body.may_wrap) throw incomplete::unsupported;
            body.locals.erase(loop.index.index);
            for (const auto stmt : loop.temporaries) body.locals.erase(body.slot(stmt));

            // Pair i and x-i for 1 <= i < x. Their floors sum to y-1,
            // plus one iff x divides i*y. For g = gcd(x,y) these indices
            // are exactly k*(x/g), 1 <= k < g. Summing counts every term
            // twice, including the fixed point i=x/2.
            const auto length = pool.sum(pool.subtract(high, low), one);
            const auto rectangle = pool.multiply(pool.subtract(x, one), pool.subtract(y, one));
            const auto g = pool.parameter(2); // The iteration index is now bound.
            auto floors = pool.sum(rectangle, pool.subtract(g, one));
            if (through_x) floors = pool.sum(floors, pool.multiply(two, y));
            const std::array moments{ pool.multiply(length, pool.sum(low, high)), floors };
            const auto sum = twice_linear(pool, term.form, pool.multiply(two, length), moments);

            // Independently bound every partial sum before using it at exit.
            const int extra = int(through_x) + int(from_zero) - 1;
            const auto iterations = x_max + extra;
            const interval range{ std::min(integer{0}, term.range.low) * iterations, std::max(integer{0}, term.range.high) * iterations };
            body.locals.emplace(loop.accumulator.index, body.convert_to({ pool.parameter(2), range }, type(loop.accumulator)));
            if (body.may_wrap) throw incomplete::unsupported;
            declarations(loop.finalizers);
            const auto result = body.convert_to(body.read(loop.result), fn.signature.return_type);
            const auto twice = twice_linear(pool, result.form, two, std::array{ sum });
            const auto name = "gcd(" + fn.parameter(0).name + ", " + fn.parameter(1).name + ")";
            // +/-/* and conversions preserve the low result bits, and the
            // evaluator rejects lossy operations narrower than the result.
            // g fits when the unsigned return type covers both inputs.
            if (equal(pool, twice, pool.multiply(two, g)) && limits(fn.signature.return_type).high >= std::min(x_max, y_max))
                return { count, extra, "result = " + name, true };
            if (!result.exact) throw incomplete::unsupported;
            auto p = pool.expand(twice);
            const bool even = std::ranges::all_of(p, [](const auto& item) { return item.second % 2 == 0; });
            if (even) for (auto& [term, coefficient] : p) coefficient /= 2;
            auto text = formula(fn, p, name);
            if (text.empty()) throw incomplete::budget;
            return { count, extra, (even ? "result = " : "2 * result = ") + text, false };
        }
    }

    std::optional<periodic_result> sum_period(const function& fn, const periodic_loop& loop) {
        return attempt(std::optional<periodic_result>{}, [&] { return std::optional{ periodic_series(fn, loop) }; });
    }

    namespace {
        struct affine_pair {
            std::uint64_t x = 0, y = 0, bias = 0;

            std::uint64_t operator()(std::uint64_t a, std::uint64_t b) const { return x * a + y * b + bias; }
        };

        affine_pair affine_form(const polynomial& p) {
            affine_pair row;
            for (const auto& [factors, c] : p) {
                const auto coefficient = c.convert_to<std::uint64_t>();
                if (factors.empty()) row.bias = coefficient;
                else if (factors.size() != 1 || factors.front() > 1) throw incomplete::unsupported;
                else if (factors.front() == 0) row.x = coefficient;
                else row.y = coefficient;
            }
            return row;
        }

        sequence project_sequence(const function& fn, const pair_iteration& loop) {
            const auto type = fn.signature.return_type;
            const auto range = limits(type);
            const auto mask = range.high.convert_to<std::uint64_t>();
            expressions pool(integer_width(type));
            evaluator body{ pool, fn, {} };
            // Only the two state variables are in scope. Reading or changing
            // the index, the limit or a third persistent value fails the proof.
            body.locals.emplace(loop.x.index, value{ pool.parameter(0), range });
            body.locals.emplace(loop.y.index, value{ pool.parameter(1), range });
            const auto result = affine_form(pool.expand(body.read(loop.result).form));
            if (!result.x && !result.y) throw incomplete::unsupported;
            for (auto stmt : loop.updates) {
                const auto& syntax = fn.file.syntax.tree[stmt].value;
                if (const auto* expr = std::get_if<expression_statement>(&syntax)) {
                    if (expr->requires_constant) throw incomplete::unsupported;
                    stmt = expr->expression;
                } else if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                    if (var->requires_constant || fn.file.symbols.at(body.slot(stmt)).scalar) throw incomplete::unsupported;
                } else throw incomplete::unsupported;
                body.update(stmt);
            }
            const auto x = affine_form(pool.expand(body.locals.at(loop.x.index).form));
            const auto y = affine_form(pool.expand(body.locals.at(loop.y.index).form));

            // For s' = M s + c the differences satisfy Δs' = M Δs.
            // Cayley-Hamilton gives M² = tr(M) M - det(M) I over the
            // machine ring too. Thus u(k+2) - tr(M) u(k+1) + det(M) u(k)
            // is constant for every affine projection u. Evaluate it at k=0.
            const auto recent = x.x + y.y;
            const auto previous = x.y * y.x - x.x * y.y;
            const auto x1 = x(loop.x0, loop.y0), y1 = y(loop.x0, loop.y0);
            const auto first = result(loop.x0, loop.y0);
            const auto second = result(x1, y1);
            const auto third = result(x(x1, y1), y(x1, y1));
            const auto bias = third - recent * second - previous * first;
            return { first & mask, second & mask, recent & mask, previous & mask, bias & mask };
        }

        void describe_sequence(const function& fn, const sequence& s, report& output) {
            const auto& n = fn.parameter(0).name;
            const auto width = integer_width(fn.signature.return_type);
            const auto modulus = " mod 2^" + std::to_string(width);
            std::string name;
            if (!s.bias && s.previous == 1) {
                if (s.recent == 1 && s.first == 0 && s.second == 1) name = "Fibonacci(" + n + ")";
                if (s.recent == 1 && s.first == 1 && s.second == 1) name = "Fibonacci(" + n + " + 1)";
                if (s.recent == 1 && s.first == 2 && s.second == 1) name = "Lucas(" + n + ")";
                if (s.recent == 2 && s.first == 0 && s.second == 1) name = "Pell(" + n + ")";
            }
            const auto result = "u(" + n + ")" + (name.empty() ? "" : " = " + name + modulus);
            std::string rhs;
            auto term = [&](std::uint64_t coefficient, std::string_view variable) {
                if (!coefficient) return;
                if (!rhs.empty()) rhs += " + ";
                if (variable.empty() || coefficient != 1) rhs += std::to_string(coefficient);
                if (!variable.empty() && coefficient != 1) rhs += " * ";
                rhs += variable;
            };
            term(s.recent, "u(k + 1)");
            term(s.previous, "u(k)");
            term(s.bias, "");
            if (rhs.empty()) rhs = "0";
            const auto facts = "result = " + result + "\n    u(0) = " + std::to_string(s.first) + ", u(1) = " + std::to_string(s.second) +
                "\n    u(k + 2) = (" + rhs + ")" + modulus + "\n    " + fn.language()(msg::proof_steps, n);
            output.mathematics = fn.language()(msg::proof_laws, facts);
            output.properties.push_back(fn.language()(msg::proof_defined));
        }
    }

    std::optional<sequence> linear_sequence(const function& fn, report* output) {
        return attempt(std::optional<sequence>{}, [&]() -> std::optional<sequence> {
            const auto loop = counted_pair(fn);
            if (!loop) return {};
            const auto law = project_sequence(fn, *loop);
            if (output) describe_sequence(fn, law, *output);
            return law;
        });
    }

    bool describe_series(const function& fn, report& output) {
        if (!fn.effect_free() || fn.arity() != 1 || !fn.syntax.body() || fn.syntax.external() || fn.syntax.contracts.constant_time ||
            !fn.syntax.patterns.empty() || fn.syntax.template_origin || fn.syntax.has_receiver() || fn.syntax.has_constant_parameters() ||
            !is_integer(fn.signature.return_type) || !is_integer(fn.type(0))) return false;
        return attempt(false, [&] {
            const auto loop = additive_recurrence(fn);
            const auto s = loop ? loop_series(fn) : returned_series(fn);
            if (!loop && (s.divisor == 1 || s.numerator.size() < 3)) return false;
            // A degree-d integer polynomial is divisible by the denominator
            // everywhere if it is at d+1 consecutive integers: all the
            // forward differences are then divisible as well.
            for (id i = 0; i < s.numerator.size(); ++i)
                if (evaluate(s.numerator, i) % s.divisor != 0) return false;
            const auto bounds = monotone_bounds(s.numerator, input_ranges(fn)[0]);
            if (!bounds || bounds->low < 0) return false;
            const auto expression = closed_form(fn, s, false);
            if (!is_unsigned_integer(fn.signature.return_type)) record_nonnegative(fn, output);
            output.ensures.push_back("result == " + expression);
            output.properties.emplace_back(fn.language()(msg::proof_defined));
            output.properties.emplace_back(fn.language()(msg::proof_no_wrap));
            output.properties.emplace_back(fn.language()(msg::proof_nondecreasing));
            if (loop) {
                const auto& index = fn.context[loop->index].name;
                const auto& count = fn.parameter(loop->count).name;
                output.properties.emplace_back(fn.language()(msg::proof_counter, index, count, count));
            }
            return true;
        });
    }

    bool equivalent_sum(const function& loop, const function& formula) {
        return attempt(false, [&] {
            const auto a = loop_series(loop);
            const auto b = returned_series(formula);
            if (a.parameter != b.parameter || a.numerator.size() != b.numerator.size()) return false;
            for (id i = 0; i < a.numerator.size(); ++i)
                if (a.numerator[i] * b.divisor != b.numerator[i] * a.divisor) return false;
            return true;
        });
    }

    std::optional<std::string> sum_formula(const function& fn) {
        return attempt(std::optional<std::string>{}, [&] {
            return std::optional{ closed_form(fn, loop_series(fn)) };
        });
    }

    std::vector<std::string> simplified_polynomials(const function& fn) {
        return attempt(std::vector<std::string>{}, [&] {
            expressions pool;
            const auto ranges = input_ranges(fn);
            const auto value = evaluator{ pool, fn, ranges }.result();
            std::vector<std::string> choices;
            auto keep = [&](std::string s) {
                if (!s.empty() && !std::ranges::contains(choices, s)) choices.push_back(std::move(s));
            };
            keep(factored_formula(fn, pool, value.form, true));
            keep(attempt(std::string{}, [&] { return formula(fn, pool.expand(value.form)); }));
            return choices;
        });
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
        if (!helper && attempt(false, [&] { return quotient_bound(fn, site, clause); })) return true;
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
