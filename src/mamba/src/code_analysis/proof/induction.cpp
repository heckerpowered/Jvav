#include "induction.h"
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
            const assignment_expression* step;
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
                if (!fn.syntax.body() || !fn.syntax.patterns.empty() || fn.syntax.template_origin ||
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
                if (code.size() == 1) {
                    const auto* loop = get<for_statement>(code.front());
                    if (!loop) return {};
                    init = loop->initializer;
                    condition = loop->condition;
                    update = loop->update;
                    work = loop->body;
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
                const auto* body = get<assignment_expression>(single(work));
                if (!i || !test || !step || !body || test->operation != less || !names(test->left, *i)) return {};
                const auto count = param(test->right);
                const auto amount = increment(*step, *i);
                if (!count || !amount || natural(*amount) != 1 || !is_integer(fn.type(*count))) return {};
                const auto limit = count_limit(fn, *count);
                if (limit > maximum(local_type(*i))) return {};
                return counted_loop{ *i, *count, limit, body };
            }

            std::optional<sum_loop> sum() const {
                const auto code = statements();
                if ((code.size() != 3 && code.size() != 4) || !is_integer(fn.signature.return_type)) return {};
                const auto accumulator = zero_slot(code.front());
                const auto* exit = get<return_statement>(code.back());
                if (!accumulator || !exit || !exit->expression || !names(*exit->expression, *accumulator)) return {};
                const auto loop = counted(code.subspan(1, code.size() - 2));
                if (!loop) return {};
                const auto term = increment(*loop->step, *accumulator);
                if (!term) return {};
                const auto type = local_type(*accumulator);
                const auto cap = std::min(maximum(type), maximum(fn.signature.return_type));
                bool triangular = names(*term, loop->index);
                if (const auto* cast = get<unary_expression>(*term); cast && cast->operation == open_parenthesis) {
                    const auto* expr = fn.file.expression_for(*term);
                    triangular = expr && expr->type == type && names(cast->operand, loop->index) &&
                                 (!loop->maximum || loop->maximum - 1 <= maximum(type));
                }
                if (!triangular && natural(*term) != 1) return {};

                // At the header S(0) = 0 and S(i+1) = S(i) + i (or +1).
                // The sequence is nondecreasing, so bounding S(n) bounds
                // every intermediate update. Divide before multiplying.
                const auto n = loop->maximum;
                auto upper = n;
                if (triangular && n) {
                    const auto a = n % 2 ? n : n / 2;
                    const auto b = n % 2 ? (n - 1) / 2 : n - 1;
                    if (b && a > cap / b) return {};
                    upper = a * b;
                }
                if (upper > cap) return {};
                return sum_loop{ *exit->expression, upper, fn.context[loop->index].name,
                                 fn.parameter(loop->count).name, fn.context[*accumulator].name, triangular };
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
                if (!loop || loop->step->operation != equals) return false;
                const auto* dst = get<subscript_expression>(ungroup(loop->step->target));
                if (!dst || !names(dst->index, loop->index)) return false;
                const auto target = param(dst->array);
                if (!target || !permission(*target, instruction_kind::writable, loop->count)) return false;
                const auto type = pointee(fn.type(*target));
                if (!is_integer(type)) return false;
                const auto& index = fn.context[loop->index].name;
                const auto& count = fn.parameter(loop->count).name;
                const auto& name = fn.parameter(*target).name;
                const auto range = "[0, " + count + ")";
                const auto rhs = ungroup(loop->step->value);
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

            bool finite_initializer(node_id node) const {
                if (param(node) || natural(node)) return true;
                node = ungroup(node);
                const auto* call = get<call_expression>(node);
                const auto target = fn.file.symbol_for(node);
                if (!target || !call || call->arguments.size() != 1 || !param(call->arguments.front()) ||
                    call->instruction != instruction_kind::none || call->invoke_value || call->defaults_used) return false;
                // An initializer such as abs(x) must itself finish for every
                // input. A function name alone is not a proof of termination.
                const function callee(fn.context, *target);
                if (!callee.well_formed() || !callee.effect_free() || !is_integer(callee.signature.return_type)) return false;
                integers math(12000);
                execution query(math, callee);
                const auto inputs = query.parameters();
                if (query.domain(callee, inputs) != 1) return false;
                query.run(inputs, 1);
                return true;
            }

            std::optional<symbol_id> iterative_remainder(std::span<const node_id> code) const {
                if (code.size() != 4) return {};
                const auto* left = get<variable_declaration>(code[0]);
                const auto* right = get<variable_declaration>(code[1]);
                const auto* loop = get<while_statement>(code[2]);
                const auto* exit = get<return_statement>(code[3]);
                if (!left || !right || !loop || !exit || !exit->expression) return {};
                const auto a = fn.file.symbol_for(code[0]), b = fn.file.symbol_for(code[1]);
                if (!a || !b || !names(*exit->expression, *a) || !zero_test(loop->condition, bang_equals, *b)) return {};
                if (local_type(*a) != local_type(*b) || !same_integer(*a, *b, local_type(*a))) return {};
                const auto* block = get<block_statement>(loop->body);
                if (!block || block->statements.size() != 3 || block->requires_constant) return {};
                const auto& body = block->statements;
                const auto* tmp = get<variable_declaration>(body[0]);
                const auto t = fn.file.symbol_for(body[0]);
                const auto* first = get<assignment_expression>(single(body[1]));
                const auto* second = get<assignment_expression>(single(body[2]));
                if (!tmp || !t || local_type(*t) != local_type(*a) || !remainder(tmp->initializer, *a, *b) ||
                    !first || first->operation != equals || !names(first->target, *a) || !names(first->value, *b) ||
                    !second || second->operation != equals || !names(second->target, *b) || !names(second->value, *t)) return {};
                if (!finite_initializer(left->initializer) || !finite_initializer(right->initializer)) return {};
                return b;
            }

            bool euclidean(report& output) const {
                if (!fn.effect_free()) return false;
                const auto code = statements();
                const auto divisor = recursive_remainder(code) ? std::optional{ fn.signature.parameters[1] } : iterative_remainder(code);
                if (!divisor) return false;
                // Truncation toward zero ensures |a % b| < |b| for b != 0,
                // including the signed minimum with divisor -1.
                output.properties.push_back(fn.language()(msg::proof_decreasing, "|" + fn.context[*divisor].name + "|"));
                output.properties.emplace_back(fn.language()(msg::proof_defined));
                return true;
            }
        };

        std::string series(const std::string& count, bool triangular) {
            return triangular ? count + " * (" + count + " - 1) / 2" : count;
        }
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
        return body.store(output) || body.euclidean(output);
    }
} // namespace mamba::proof
