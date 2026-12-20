#include "discovery.h"
#include "induction.h"
#include "loop_step.h"
#include "model.h"

#include <messages.h>

#include <algorithm>
#include <limits>

namespace mamba::proof {
    namespace {
        using enum token_kind;

        std::uint64_t maximum(type_symbol type) {
            const auto width = integer_width(type);
            if (!width || width > 64) throw incomplete::unsupported;
            const auto bits = width - !is_unsigned_integer(type);
            if (bits == 64) return std::numeric_limits<std::uint64_t>::max();
            return (std::uint64_t{1} << bits) - 1;
        }

        // Establish a nonnegative counter domain and maximize its high bits
        // under the entry constraints. No iteration bound is guessed.
        std::uint64_t count_limit(const function& fn, std::size_t count) {
            if (is_unsigned_integer(fn.type(count)) && (fn.syntax.unsafe_call ||
                (!fn.scalar(fn.parameter(count)) && fn.syntax.contracts.conditions.empty())))
                return maximum(fn.type(count));
            integers math(6000);
            execution query(math, fn);
            const auto inputs = query.parameters();
            auto possible = query.domain(fn, inputs, false);
            const auto& n = inputs[count];
            if (!possible || math.both(possible, n.sign())) throw incomplete::unsupported;
            return math.extremum(possible, n, true).magnitude;
        }

        struct counted_loop {
            symbol_id index;
            std::size_t count;
            std::uint64_t maximum;
            node_id body;
        };

        // Recognize complete statements by resolved symbol identity. Reject
        // alternative exits, additional writes and calls in the loop body.
        struct recurrence {
            const function& fn;
            const syntax_tree& tree;

            explicit recurrence(const function& fn) : fn(fn), tree(fn.file.syntax.tree) {}

            template<class T>
            const T* get(node_id node) const { return std::get_if<T>(&tree[node].value); }

            node_id ungroup(node_id node) const {
                while (const auto* group = get<parenthesized_expression>(node)) node = group->expression;
                return node;
            }

            node_id single(node_id node) const {
                while (const auto* block = get<block_statement>(node)) {
                    if (block->statements.size() != 1 || block->requires_constant || block->architecture_scope) break;
                    node = block->statements.front();
                }
                if (const auto* statement = get<expression_statement>(node); statement && !statement->requires_constant)
                    node = statement->expression;
                return ungroup(node);
            }

            std::span<const node_id> statements() const {
                if (!fn.syntax.body() || !fn.concrete() ||
                    fn.syntax.has_constant_parameters() || fn.syntax.contracts.constant_time || fn.syntax.has_receiver() ||
                    !fn.file.flow_for(fn.signature.declaration)) return {};
                const auto* body = get<block_statement>(*fn.syntax.body());
                if (!body || body->requires_constant || body->architecture_scope) return {};
                return body->statements;
            }

            bool names(node_id node, symbol_id id) const {
                node = ungroup(node);
                return get<name_expression>(node) && fn.file.symbol_for(node) == id;
            }

            std::optional<std::size_t> param(node_id node) const {
                for (std::size_t i = 0; i < fn.arity(); ++i) {
                    const auto id = fn.signature.parameters[i];
                    if (names(node, id) && std::get<parameter_symbol>(fn.context[id].value).borrow == borrow_kind::none) return i;
                }
                return {};
            }

            std::optional<std::uint64_t> natural(node_id node) const {
                node = ungroup(node);
                if (!fn.is_literal(node)) return {};
                const auto* expr = fn.file.expression_for(node);
                if (!expr || !is_integer(expr->converted_type()) || integer_width(expr->converted_type()) > 64) return {};
                const auto value = expr->converted_constant();
                if (const auto* n = std::get_if<std::int32_t>(&value); n && *n >= 0) return *n;
                if (const auto* n = std::get_if<sized_integer>(&value); n && !n->decimal.starts_with('-')) return n->low_bits();
                return {};
            }

            type_symbol local_type(symbol_id id) const {
                const auto* item = std::get_if<variable_symbol>(&fn.context[id].value);
                if (!item || !item->type || fn.context[id].scalar) throw incomplete::unsupported;
                return *item->type;
            }

            std::optional<symbol_id> zero_slot(node_id node) const {
                const auto* var = get<variable_declaration>(node);
                if (!var || var->requires_constant || var->iteration_parameter || natural(var->initializer) != 0) return {};
                return fn.file.symbol_for(node);
            }

            std::optional<node_id> increment(const assignment_expression& assignment, symbol_id id) const {
                if (!names(assignment.target, id)) return {};
                if (assignment.operation == plus_equals) return ungroup(assignment.value);
                if (assignment.operation != equals) return {};
                const auto* op = get<binary_expression>(ungroup(assignment.value));
                if (!op || op->operation != plus || !names(op->left, id)) return {};
                return ungroup(op->right);
            }

            std::optional<counted_loop> counted(std::span<const node_id> code) const {
                node_id init, condition, update, work;
                const range_initializer* range = nullptr;
                std::optional<symbol_id> element;
                if (code.size() == 1) {
                    const auto* loop = get<for_statement>(code.front());
                    if (!loop) return {};
                    init = loop->initializer;
                    condition = loop->condition;
                    update = loop->update;
                    work = loop->body;
                    range = get<range_initializer>(init);
                    if (range) {
                        // Only a half-open zero-based range has n iterations.
                        if (loop->last_iteration) return {};
                        const auto* block = get<block_statement>(work);
                        if (!block || block->statements.size() != 2 || block->requires_constant || block->architecture_scope) return {};
                        const auto& visit = block->statements;
                        init = range->counter;
                        element = fn.file.symbol_for(visit.front());
                        if (!element) return {};
                        work = visit.back();
                    }
                } else if (code.size() == 2) {
                    const auto* loop = get<while_statement>(code.back());
                    if (!loop) return {};
                    const auto* body = get<block_statement>(loop->body);
                    if (!body || body->statements.size() != 2 || body->requires_constant) return {};
                    init = code.front();
                    condition = loop->condition;
                    work = body->statements.front();
                    update = body->statements.back();
                } else return {};
                const auto i = zero_slot(init);
                const auto* test = get<binary_expression>(ungroup(condition));
                const auto* step = get<assignment_expression>(single(update));
                if (!i || !test || !step || test->operation != less || !names(test->left, *i)) return {};
                const auto count = param(range ? get<variable_declaration>(range->limit)->initializer : test->right);
                const auto amount = increment(*step, *i);
                if (!count || !amount || natural(*amount) != 1 || !is_integer(fn.type(*count))) return {};
                const auto limit = count_limit(fn, *count);
                if (limit > maximum(local_type(*i))) return {};
                return counted_loop{ element.value_or(*i), *count, limit, work };
            }

            std::optional<additive_loop> additive() const {
                const auto code = statements();
                if ((code.size() != 3 && code.size() != 4) || !is_integer(fn.signature.return_type)) return {};
                const auto accumulator = zero_slot(code.front());
                const auto* exit = get<return_statement>(code.back());
                if (!accumulator || !exit || !exit->expression || !names(*exit->expression, *accumulator)) return {};
                const auto loop = counted(code.subspan(1, code.size() - 2));
                const auto* step = loop ? get<assignment_expression>(single(loop->body)) : nullptr;
                if (!step) return {};
                const auto term = increment(*step, *accumulator);
                if (!term) return {};
                const auto type = local_type(*accumulator);
                if (!is_integer(type)) return {};
                return additive_loop{ loop->index, *accumulator, loop->count, loop->maximum, *term, *exit->expression, type };
            }

            std::optional<sum_loop> sum() const {
                const auto loop = additive();
                if (!loop) return {};
                const auto cap = std::min(maximum(loop->type), maximum(fn.signature.return_type));
                bool triangular = names(loop->term, loop->index);
                if (const auto* cast = get<unary_expression>(loop->term); cast && cast->operation == open_parenthesis) {
                    const auto* expr = fn.file.expression_for(loop->term);
                    triangular = expr && expr->type == loop->type && names(cast->operand, loop->index) &&
                                 (!loop->limit || loop->limit - 1 <= maximum(loop->type));
                }
                if (!triangular && natural(loop->term) != 1) return {};

                // At the header S(0) = 0 and S(i+1) = S(i) + i (or +1).
                // The sequence is nondecreasing, so bounding S(n) bounds
                // every intermediate update. Divide before multiplying.
                const auto n = loop->limit;
                auto upper = n;
                if (triangular && n) {
                    const auto a = n % 2 ? n : n / 2;
                    const auto b = n % 2 ? (n - 1) / 2 : n - 1;
                    if (b && a > cap / b) return {};
                    upper = a * b;
                }
                if (upper > cap) return {};
                return sum_loop{ loop->result, upper, fn.context[loop->index].name,
                                 fn.parameter(loop->count).name, fn.context[loop->accumulator].name, triangular };
            }

            bool permission(std::size_t pointer, instruction_kind access, std::size_t count) const {
                if (!is_pointer(fn.type(pointer)) || points_to_volatile(fn.type(pointer))) return false;
                const memory_requirement requirement{ pointer, access, count };
                return std::ranges::contains(fn.signature.inferred.memory, requirement);
            }

            void loop_header(report& output, const std::string& index, const std::string& count) const {
                output.properties.push_back(fn.language()(msg::proof_counter, index, count, count));
                output.properties.emplace_back(fn.language()(msg::proof_defined));
            }

            bool store(report& output) const {
                if (!fn.syntax.unsafe_call || fn.signature.return_type != type_symbol::void_type) return false;
                const auto loop = counted(statements());
                const auto* step = loop ? get<assignment_expression>(single(loop->body)) : nullptr;
                if (!step || step->operation != equals) return false;
                const auto* dst = get<subscript_expression>(ungroup(step->target));
                if (!dst || !names(dst->index, loop->index)) return false;
                const auto target = param(dst->array);
                if (!target || !permission(*target, instruction_kind::writable, loop->count)) return false;
                const auto type = pointee(fn.type(*target));
                if (!is_integer(type)) return false;
                const auto& index = fn.context[loop->index].name;
                const auto& count = fn.parameter(loop->count).name;
                const auto& name = fn.parameter(*target).name;
                const auto range = "[0, " + count + ")";
                const auto rhs = ungroup(step->value);
                std::string value;
                if (const auto n = natural(rhs); n && *n <= maximum(type)) {
                    value = std::to_string(*n);
                } else if (const auto source = param(rhs); source && fn.type(*source) == type) {
                    value = fn.parameter(*source).name;
                } else if (const auto* read = get<subscript_expression>(rhs); read && names(read->index, loop->index)) {
                    const auto source = param(read->array);
                    if (!source || !permission(*source, instruction_kind::readable, loop->count) ||
                        pointee(fn.type(*source)) != type) return false;
                    const auto& from = fn.parameter(*source).name;
                    output.properties.push_back(fn.language()(msg::proof_read, from + range));
                    // Distinct writable and readable contract ranges must not
                    // overlap. A self-copy also preserves every entry value.
                    value = "old(" + from + "[" + index + "])";
                } else return false;

                loop_header(output, index, count);
                output.properties.push_back(fn.language()(msg::proof_write, name + range));
                output.properties.push_back(fn.language()(msg::proof_fill, index, count, name + "[" + index + "] == " + value));
                return true;
            }

            bool remainder(node_id node, symbol_id a, symbol_id b) const {
                const auto* binary = get<binary_expression>(ungroup(node));
                return binary && binary->operation == percent && names(binary->left, a) && names(binary->right, b);
            }

            bool zero_test(node_id node, token_kind op, symbol_id id) const {
                const auto* binary = get<binary_expression>(ungroup(node));
                return binary && binary->operation == op && names(binary->left, id) && natural(binary->right) == 0;
            }

            bool same_integer(symbol_id a, symbol_id b, type_symbol type) const {
                return is_integer(type) && integer_width(type) <= 64 && !fn.context[a].scalar && !fn.context[b].scalar &&
                       !fn.context[fn.id].scalar;
            }

            bool recursive_remainder(std::span<const node_id> code) const {
                if (fn.arity() != 2 || code.size() != 2 || fn.type(0) != fn.type(1) || fn.type(0) != fn.signature.return_type ||
                    !fn.signature.inferred.conditions.empty() || !fn.syntax.contracts.conditions.empty()) return false;
                const auto a = fn.signature.parameters[0], b = fn.signature.parameters[1];
                if (!same_integer(a, b, fn.type(0))) return false;
                const auto* test = get<if_statement>(code[0]);
                if (!test || test->else_branch || test->constant_begin || !zero_test(test->condition, double_equals, b)) return false;
                const auto* base = get<return_statement>(single(test->then_branch));
                const auto* step = get<return_statement>(code[1]);
                if (!base || !base->expression || !names(*base->expression, a) || !step || !step->expression) return false;
                const auto node = ungroup(*step->expression);
                const auto* call = get<call_expression>(node);
                return call && fn.file.symbol_for(node) == fn.id && call->arguments.size() == 2 &&
                       names(call->arguments[0], b) && remainder(call->arguments[1], a, b);
            }


            struct reduction {
                symbol_id divisor;
                bool magnitudes;
            };

            std::optional<reduction> iterative_remainder(std::span<const node_id> code) const {
                const bool direct = code.size() == 2;
                if (direct ? fn.arity() != 2 : code.size() != 4) return {};
                const auto* loop = get<while_statement>(code[code.size() - 2]);
                const auto* exit = get<return_statement>(code.back());
                if (!loop || !exit || !exit->expression) return {};
                const auto a = direct ? std::optional{ fn.signature.parameters[0] } : fn.file.symbol_for(code[0]);
                const auto b = direct ? std::optional{ fn.signature.parameters[1] } : fn.file.symbol_for(code[1]);
                if (!a || !b || !names(*exit->expression, *a) || !zero_test(loop->condition, bang_equals, *b)) return {};
                const auto type = direct ? fn.type(0) : local_type(*a);
                if (type != (direct ? fn.type(1) : local_type(*b)) || !same_integer(*a, *b, type)) return {};
                const auto* block = get<block_statement>(loop->body);
                if (!block || block->statements.size() != 3 || block->requires_constant) return {};
                const auto& body = block->statements;
                const auto* tmp = get<variable_declaration>(body[0]);
                const auto t = fn.file.symbol_for(body[0]);
                const auto* first = get<assignment_expression>(single(body[1]));
                const auto* second = get<assignment_expression>(single(body[2]));
                if (!tmp || !t || local_type(*t) != type || !remainder(tmp->initializer, *a, *b) ||
                    !first || first->operation != equals || !names(first->target, *a) || !names(first->value, *b) ||
                    !second || second->operation != equals || !names(second->target, *b) || !names(second->value, *t)) return {};
                const bool preserved = type == fn.signature.return_type;
                if (direct) return reduction{ *b, preserved && is_unsigned_integer(type) };
                const auto* left = get<variable_declaration>(code[0]);
                const auto* right = get<variable_declaration>(code[1]);
                if (!left || !right || left->requires_constant || right->requires_constant) return {};
                // Evaluate both initializers in source order. The second may
                // read the first or a parameter changed by the first.
                loop_step entry(fn, 1);
                loop_step::path state{ {}, 1, {} };
                for (std::size_t i = 0; i < fn.arity(); ++i)
                    state.locals.emplace(fn.signature.parameters[i].index, entry.inputs[i]);
                entry.evaluate(state, code[0]);
                entry.evaluate(state, code[1]);
                auto magnitude = [&](symbol_id id, std::size_t i) {
                    const auto x = entry.inputs[i].cast(65, true);
                    const auto expected = entry.math.select(x.sign(), entry.math.negate(x).value, x);
                    return entry.math.same(state.locals.at(id.index).cast(65, true), expected) == 1;
                };
                return reduction{ *b, preserved && fn.arity() == 2 && magnitude(*a, 0) && magnitude(*b, 1) };
            }

            struct period_proof {
                periodic_result result;
                bool covers_zero;
                bool gcd_at_zero;
            };

            std::optional<period_proof> periodic(std::span<const node_id> code) const {
                if (code.size() < 3 || code.size() > 48 || fn.arity() != 2 || !fn.effect_free() ||
                    !fn.unrestricted_integer_parameters() || !is_unsigned_integer(fn.type(0)) || !is_unsigned_integer(fn.type(1)) ||
                    !is_integer(fn.signature.return_type) || fn.context[fn.id].scalar) return {};
                const auto* exit = get<return_statement>(code.back());
                if (!exit || !exit->expression) return {};
                std::size_t guards = 0;
                unsigned handled = 0;
                bool gcd_at_zero = true;
                while (guards < 2) {
                    const auto* branch = get<if_statement>(code[guards]);
                    if (!branch) break;
                    if (branch->else_branch || branch->constant_begin) return {};
                    const auto* done = get<return_statement>(single(branch->then_branch));
                    if (!done || !done->expression) return {};
                    const auto* test = get<binary_expression>(ungroup(branch->condition));
                    if (!test || test->operation != double_equals) return {};
                    const auto input = natural(test->right) == 0 ? param(test->left) :
                        natural(test->left) == 0 ? param(test->right) : std::optional<std::size_t>{};
                    if (!input || (handled & (1u << *input))) return {};
                    handled |= 1u << *input;
                    const auto other = 1 - *input;
                    if (param(*done->expression) != other || maximum(fn.signature.return_type) < maximum(fn.type(other))) {
                        if (natural(*done->expression) != 0) return {};
                        gcd_at_zero = false;
                    }
                    ++guards;
                }

                std::size_t pos = guards + 1;
                while (pos + 1 < code.size() && !get<for_statement>(code[pos])) ++pos;
                if (pos + 1 >= code.size()) return {};
                const auto* loop = get<for_statement>(code[pos]);
                if (loop->discard_update) return {};
                const auto acc = zero_slot(code[pos - 1]);
                const auto* range = get<range_initializer>(loop->initializer);
                const auto counter = range ? range->counter : loop->initializer;
                const auto* begin = get<variable_declaration>(counter);
                const auto i = fn.file.symbol_for(counter);
                const auto* test = get<binary_expression>(ungroup(loop->condition));
                const auto* step = get<assignment_expression>(single(loop->update));
                if (!acc || !begin || begin->requires_constant || begin->iteration_parameter || !i || !test || !step ||
                    !names(test->left, *i) || !names(step->target, *i) || !is_integer(local_type(*i)) || !is_integer(local_type(*acc))) return {};
                const bool down = step->operation == minus_equals && natural(step->value) == 1;
                if (!down) {
                    const auto amount = increment(*step, *i);
                    if (!amount || natural(*amount) != 1) return {};
                }
                const bool inclusive = test->operation == (down ? greater_equals : less_equals);
                if (!inclusive && test->operation != (down ? greater : less)) return {};
                const auto* bound = fn.file.expression_for(loop->condition);
                if (!bound || !bound->operation || bound->operation->operand_type != local_type(*i)) return {};

                std::span<const node_id> temporaries;
                auto update = loop->body;
                auto limit = test->right;
                auto index = *i;
                if (range) {
                    // A range loop uses a private counter and a fresh
                    // read-only copy of that counter for the body.
                    const auto* visit = get<block_statement>(update);
                    const auto* end = get<variable_declaration>(range->limit);
                    if (!visit || visit->statements.size() != 2 || !end) return {};
                    const auto copy = fn.file.symbol_for(visit->statements.front());
                    if (!copy || local_type(*copy) != local_type(*i)) return {};
                    index = *copy;
                    limit = end->initializer;
                    update = visit->statements.back();
                }
                if (const auto* body = get<block_statement>(update)) {
                    if (body->statements.empty() || body->requires_constant || body->architecture_scope) return {};
                    temporaries = std::span(body->statements).first(body->statements.size() - 1);
                    update = body->statements.back();
                }
                const auto* add = get<assignment_expression>(single(update));
                if (!add) return {};
                auto term = increment(*add, *acc);
                if (!term && add->operation == equals && names(add->target, *acc)) {
                    const auto* expr = get<binary_expression>(ungroup(add->value));
                    if (expr && expr->operation == plus && names(expr->right, *acc)) term = expr->left;
                }
                if (!term) return {};
                const auto initializers = code.subspan(guards, pos - guards - 1);
                const auto finalizers = code.subspan(pos + 1, code.size() - pos - 2);
                const auto answer = sum_period(fn, { index, *acc, begin->initializer, limit, *term, *exit->expression, down, inclusive, initializers, temporaries, finalizers });
                if (!answer) return {};
                return period_proof{ *answer, handled == 3, handled == 3 && gcd_at_zero };
            }

            void characterize_gcd(report& output, bool recursive, const std::string& decreasing, gcd_algorithm step = gcd_algorithm::remainder, const std::string& derivation = {}) const {
                const auto& a = fn.parameter(0).name;
                const auto& b = fn.parameter(1).name;
                const auto& language = fn.language();
                const auto x = is_unsigned_integer(fn.type(0)) ? a : "|" + a + "|";
                const auto y = is_unsigned_integer(fn.type(1)) ? b : "|" + b + "|";
                const auto gcd = "gcd(" + a + ", " + b + ")";
                std::string d = "d";
                while (d == a || d == b) d += "'";
                // y != 0: x = q*y + r. Every common divisor of x,y divides
                // y,r and conversely. At (x,0) the greatest one is x. This
                // includes (0,0) under divisibility on the nonnegative integers.
                const auto laws = gcd + " == gcd(" + b + ", " + a + ")\n    " +
                    "gcd(" + a + ", 0) == " + x + "\n    gcd(" + a + ", " + a + ") == " + x + "\n    " +
                    language(msg::proof_divides, a) + "\n    " + language(msg::proof_divides, b) + "\n    " +
                    language(msg::proof_common_divisor, d, a, b, d);
                const auto formula = "result = " + gcd + (derivation.empty() ? "" : "\n    " + derivation);
                output.mathematics = language(msg::proof_mathematics, formula, laws, decreasing, language(msg::proof_divisibility_meet));
                if (step == gcd_algorithm::floor_sum) return;
                // Every two steps at least halve the smaller magnitude.
                // Consecutive Fibonacci numbers attain a logarithmic depth.
                const auto time = step == gcd_algorithm::remainder ? "Θ(log(min(" + x + ", " + y + ") + 1))" :
                    (step == gcd_algorithm::subtraction ? "Θ(" : "O(") + x + " + " + y + ")";
                const auto stack = recursive ? time : "Θ(1)";
                output.complexity = complexity_bounds{ time, stack, "Θ(1)", stack, "0", "0" };
                if (step == gcd_algorithm::remainder) output.observations.emplace_back(language(msg::proof_gcd_cost));
            }

            bool describe_period(report& output, const period_proof& proof) const {
                const auto& answer = proof.result;
                const auto& x = fn.parameter(answer.count).name;
                const auto& y = fn.parameter(1 - answer.count).name;
                const auto& language = fn.language();
                const auto iterations = x + (answer.extra_iterations < 0 ? " - 1" : answer.extra_iterations > 0 ? " + 1" : "");
                const auto gcd = "gcd(" + fn.parameter(0).name + ", " + fn.parameter(1).name + ")";
                const auto explanation = language(msg::proof_floor_count, x, y, x, y) + "\n    " +
                    language(msg::proof_floor_hits, x, gcd) + "\n    2 * Σ floor(i * " + y + " / " + x + ") = (" + x +
                    " - 1) * (" + y + " - 1) + " + gcd + " - 1    (1 <= i < " + x + ")";
                if (answer.is_gcd && proof.gcd_at_zero) {
                    characterize_gcd(output, false, language(msg::proof_floor_steps, iterations), gcd_algorithm::floor_sum, explanation);
                } else {
                    output.mathematics = language(msg::proof_laws, x + " > 0 && " + y + " > 0  =>  " + answer.identity + "\n    " + explanation);
                }
                output.mathematics += "\n\n" + language(msg::proof_positive_modulus, x) + "\n    " + additive_cycle(language, x, y);
                if (proof.covers_zero) {
                    output.complexity = complexity_bounds{ "Θ(" + x + ")", "Θ(1)", "Θ(1)", "Θ(1)", "0", "0" };
                    output.properties.emplace_back(language(msg::proof_defined));
                }
                return true;
            }

            bool euclidean(report& output) const {
                if (!fn.effect_free() || fn.syntax.external()) return false;
                const auto code = statements();
                if (const auto proof = periodic(code)) return describe_period(output, *proof);
                const bool recursive = recursive_remainder(code);
                const auto step = recursive ? std::optional{ reduction{ fn.signature.parameters[1], is_unsigned_integer(fn.type(0)) } }
                                            : iterative_remainder(code);
                if (!step) {
                    const auto reduction = prove_euclidean_transition(fn, code);
                    if (!reduction) return false;
                    const auto measure = *reduction == gcd_algorithm::remainder ? msg::proof_euclid_modulo : msg::proof_euclid_sum;
                    characterize_gcd(output, false, fn.language()(measure), *reduction);
                    output.properties.emplace_back(fn.language()(msg::proof_defined));
                    return true;
                }
                // Truncation toward zero ensures |a % b| < |b| for b != 0,
                // including the signed minimum with divisor -1.
                const auto decreasing = fn.language()(msg::proof_decreasing, "|" + fn.context[step->divisor].name + "|");
                if (step->magnitudes && fn.arity() == 2 && fn.type(0) == fn.type(1) && fn.unrestricted_integer_parameters())
                    characterize_gcd(output, recursive, decreasing);
                else output.properties.push_back(decreasing);
                output.properties.emplace_back(fn.language()(msg::proof_defined));
                return true;
            }
        };

        std::string series(const std::string& count, bool triangular) {
            return triangular ? count + " * (" + count + " - 1) / 2" : count;
        }
    }

    std::optional<gcd_algorithm> proved_gcd(const function& fn) {
        if (fn.arity() != 2 || !fn.effect_free() || fn.syntax.external() || !fn.unrestricted_integer_parameters() ||
            fn.type(0) != fn.type(1) || !is_unsigned_integer(fn.type(0)) || fn.signature.return_type != fn.type(0) ||
            fn.context[fn.id].scalar) return {};
        try {
            const recurrence body(fn);
            const auto code = body.statements();
            if (const auto proof = body.periodic(code); proof && proof->result.is_gcd && proof->gcd_at_zero)
                return gcd_algorithm::floor_sum;
            if (body.recursive_remainder(code)) return gcd_algorithm::remainder;
            if (const auto it = body.iterative_remainder(code); it && it->magnitudes) return gcd_algorithm::remainder;
            return prove_euclidean_transition(fn, code);
        } catch (incomplete) {
            return {};
        }
    }

    std::optional<additive_loop> additive_recurrence(const function& fn) {
        return recurrence(fn).additive();
    }

    std::optional<pair_iteration> counted_pair(const function& fn) {
        const auto type = fn.signature.return_type;
        if (fn.arity() != 1 || !is_unsigned_integer(type) || integer_width(type) > 64 || fn.context[fn.id].scalar ||
            !fn.effect_free() || fn.syntax.external() || fn.signature.noreturn || !fn.unrestricted_integer_parameters()) return {};
        const recurrence body(fn);
        const auto code = body.statements();
        if (code.size() != 4) return {};
        const auto* exit = body.get<return_statement>(code.back());
        if (!exit || !exit->expression) return {};
        auto seed = [&](node_id node) -> std::optional<std::pair<symbol_id, std::uint64_t>> {
            const auto* var = body.get<variable_declaration>(node);
            if (!var || var->requires_constant || var->iteration_parameter) return {};
            const auto id = fn.file.symbol_for(node);
            const auto initial = body.natural(var->initializer);
            if (!id || !initial || body.local_type(*id) != type) return {};
            return std::pair{ *id, *initial };
        };
        const auto x = seed(code[0]);
        const auto y = seed(code[1]);
        if (!x || !y) return {};
        const auto loop = body.counted(code.subspan(2, 1));
        if (!loop) return {};
        const auto* block = body.get<block_statement>(loop->body);
        if (!block || block->requires_constant || block->architecture_scope || block->statements.empty() || block->statements.size() > 32) return {};
        return pair_iteration{ x->first, y->first, x->second, y->second, block->statements, *exit->expression };
    }

    std::optional<sum_loop> summation(const compilation_context& context, symbol_id id) {
        try {
            const function fn(context, id);
            return recurrence(fn).sum();
        } catch (incomplete) {
            return {};
        }
    }

    bool induction(const compilation_context& context, symbol_id id, report& output) {
        const function fn(context, id);
        const recurrence body(fn);
        if (const auto sum = body.sum()) {
            body.loop_header(output, sum->index, sum->count);
            output.properties.push_back(fn.language()(msg::proof_invariant, sum->accumulator + " == " + series(sum->index, sum->triangular)));
            output.properties.emplace_back(fn.language()(msg::proof_no_wrap));
            output.properties.emplace_back(fn.language()(msg::proof_measured));
            output.ensures.push_back("result == " + series(sum->count, sum->triangular));
            return true;
        }
        return body.store(output) || bit_reduction(fn, &output) || linear_sequence(fn, &output) || describe_series(fn, output) || body.euclidean(output);
    }
} // namespace mamba::proof
