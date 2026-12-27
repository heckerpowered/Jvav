#include <code_analysis/binding/allocation.h>
#include "growth.h"
#include "model.h"

#include <algorithm>
#include <limits>
#include <map>

namespace mamba::proof {
    std::string format_complexity(const complexity_bounds& bounds, detail_level level) {
        std::string result;
        auto line = [&](std::string_view label, const std::string& value) {
            if (level == detail_level::hover && value == "unknown") return;
            if (result.empty()) result = "Complexity";
            result += "\n    ";
            result += label;
            result.append(18 - label.size(), ' ');
            result += value;
        };
        line("Time:", bounds.time);
        line("Auxiliary space:", bounds.auxiliary_space);
        line("Output space:", bounds.output_space);
        line("Stack depth:", bounds.stack_depth);
        line("Peak heap:", bounds.peak_heap);
        line("Total allocation:", bounds.total_allocation);
        return result;
    }

    namespace {
        using enum token_kind;
        using cost::growth;
        using extent_value = std::uint64_t;

        // Storage is measured in fixed-size source values. The input storage
        // is borrowed. A frame is present even when it contains no locals.
        struct usage {
            growth time = growth::one();
            growth auxiliary = growth::one();
            growth output;
            growth stack = growth::one();
            growth peak;
            growth allocated;
            // Unreleased blocks may outlive an individual call. Keep this
            // distinct from transient heap traffic and caller-owned output.
            growth retained;

            void unknown_call() {
                time = auxiliary = stack = peak = allocated = growth::unknown();
            }

            void call(const usage& callee, const growth& times) {
                time = time + times * callee.time;
                stack = stack + callee.stack;
                auxiliary = auxiliary + callee.auxiliary;
                peak = peak + callee.peak;
                allocated = allocated + times * callee.allocated;
                const auto live = times * callee.retained;
                retained = retained + live;
                peak = peak + live;
                auxiliary = auxiliary + live.upper();
            }

            std::optional<complexity_bounds> describe() const {
                if (!time.known && !auxiliary.known && !output.known && !stack.known && !peak.known && !allocated.known) return {};
                return complexity_bounds{ time.display(), auxiliary.display(), output.display(), stack.display(),
                                          peak.upper().display(), allocated.upper().display() };
            }
        };

        // Size of an input, loop limit or sequence. A known upper endpoint
        // proves that the final update of a machine counter cannot wrap.
        struct extent {
            growth size = growth::unknown();
            std::optional<extent_value> literal;
            std::optional<extent_value> maximum;

            static extent fixed(extent_value value) {
                return { value ? growth::one() : growth{}, value, value };
            }
        };

        extent_value type_max(type_symbol type) {
            const auto width = integer_width(type);
            if (!is_integer(type) || !width || width > 64) throw incomplete::unsupported;
            const auto digits = width - !is_unsigned_integer(type);
            return digits == 64 ? std::numeric_limits<extent_value>::max() : (extent_value{1} << digits) - 1;
        }

        struct budget {
            unsigned remaining;
            std::vector<symbol_id> active;

            void step() {
                if (!remaining || active.size() > 16) throw incomplete::budget;
                --remaining;
            }
        };

        struct storage {
            growth capacity;
            growth reserved;
            growth instances;
            std::size_t depth;
            bool managed;
            bool released = false;
            bool returned = false;
            bool resized = false;
            std::optional<symbol_id> reserve_source;
            std::size_t reserve_writes = 0;
        };

        struct local {
            extent value;
            std::optional<storage> buffer;
            std::size_t writes = 0;
            bool exposed = false;
        };

        struct iteration {
            symbol_id counter;
            extent index;
            growth count;
            std::optional<symbol_id> limit;
            bool bounded_by_limit = false;
        };

        struct analysis {
            const function& fn;
            budget& work;
            const syntax_tree& tree = fn.file.syntax.tree;
            usage result;
            static constexpr auto by_symbol = [](symbol_id a, symbol_id b) {
                return std::tie(a.file_index, a.index) < std::tie(b.file_index, b.index);
            };
            std::map<symbol_id, local, decltype(by_symbol)> locals;
            std::vector<growth> loops;
            std::optional<symbol_id> traversal_limit;
            growth times = growth::one();
            unsigned conditional = 0;
            unsigned nesting = 0;
            bool early_exit = false;
            bool returned = false;

            template<class T>
            const T* get(node_id node) const { return std::get_if<T>(&tree[node].value); }

            node_id ungroup(node_id node) const {
                while (const auto* group = get<parenthesized_expression>(node)) node = group->expression;
                return node;
            }

            node_id expression(node_id node) const {
                if (const auto* stmt = get<expression_statement>(node)) node = stmt->expression;
                return ungroup(node);
            }

            type_symbol type(node_id node) const {
                const auto* bound = fn.file.expression_for(node);
                return bound ? bound->type : type_symbol::error;
            }

            bool vector_type(type_symbol t) const {
                // Cost summaries affect reports only. Calls still bind and execute
                // through the ordinary library declarations.
                if (!is_class_type(t)) return false;
                const auto& record = fn.context.declarations.native_definition(t);
                if (!record.name.starts_with("std.collections.vector<") || record.type_arguments.size() != 2) return false;
                const auto allocator = record.type_arguments[1].type;
                return detail::uses_default_storage(fn.context, allocator, record.type_arguments[0].type);
            }

            std::string_view sequence_method(node_id node, const call_expression& call) const {
                if (!call.method || call.arguments.empty() || !vector_type(type(call.arguments.front()))) return {};
                const auto id = fn.file.symbol_for(node);
                if (!id || !std::holds_alternative<function_symbol>(fn.context[*id].value)) return {};
                // Generic member linkage is Owner$method$signature$Tinstance.
                const std::string_view linkage = fn.context[*id].name;
                const auto separator = linkage.find('$');
                if (separator == linkage.npos) return {};
                const auto member = linkage.substr(separator + 1);
                return member.substr(0, member.find('$'));
            }

            bool sequence(type_symbol t) const {
                return is_text(t) || is_array_type(t) || vector_type(t) || fn.context.declarations.span_pointer(t) != type_symbol::error;
            }

            std::optional<symbol_id> name(node_id node) const {
                node = ungroup(node);
                if (!get<name_expression>(node)) return {};
                return fn.file.symbol_for(node);
            }

            std::optional<symbol_id> length_source(node_id node) const {
                node = ungroup(node);
                if (const auto* call = get<call_expression>(node); call && !call->arguments.empty() &&
                    (call->instruction == instruction_kind::text_size || call->instruction == instruction_kind::text_bytes ||
                     sequence_method(node, *call) == "size")) return name(call->arguments.front());
                if (const auto* access = get<unary_expression>(node); access && access->operation == dot &&
                    is_array_type(type(access->operand))) return name(access->operand);
                if (get<qualified_name_expression>(node)) {
                    const auto id = fn.file.symbol_for(node);
                    if (id && locals.contains(*id) && is_integer(type(node))) {
                        const auto& item = fn.context[*id];
                        if (const auto* p = std::get_if<parameter_symbol>(&item.value); p && is_array_type(p->type)) return id;
                        if (const auto* v = std::get_if<variable_symbol>(&item.value); v && v->type && is_array_type(*v->type)) return id;
                    }
                }
                return {};
            }

            std::optional<extent_value> natural(node_id node) const {
                const auto* value = fn.file.expression_for(ungroup(node));
                if (!value || !is_integer(value->type) || integer_width(value->type) > 64) return {};
                if (const auto* i = std::get_if<std::int32_t>(&value->constant); i && *i >= 0) return *i;
                if (const auto* n = std::get_if<sized_integer>(&value->constant); n && !n->decimal.starts_with('-')) return n->low_bits();
                return {};
            }

            extent parameter(std::size_t i) const {
                const auto t = fn.type(i);
                const auto& p = fn.parameter(i);
                if (sequence(t)) return { growth::variable(p.name + (is_array_type(t) ? ".length" : ".size()")) };
                if (!is_integer(t) || integer_width(t) > 64) return {};
                extent value{ growth::variable(p.name), {}, type_max(t) };
                if (const auto* scalar = fn.scalar(p); scalar && scalar->upper) {
                    value.maximum = scalar->upper->negative ? 0 : scalar->upper->magnitude;
                    if (scalar->lower == scalar->upper && !scalar->upper->negative) return extent::fixed(*value.maximum);
                }
                for (const auto& test : fn.syntax.contracts.conditions) {
                    if (test.postcondition || test.guard || test.safety || test.when_result_true) continue;
                    const auto* k = std::get_if<std::size_t>(&test.left);
                    const auto* bound = std::get_if<decimal_bound>(&test.right);
                    if (!k || *k != i || !bound) continue;
                    if (test.operation == double_equals && !bound->negative) return extent::fixed(bound->magnitude);
                    if (test.operation != less && test.operation != less_equals) continue;
                    const auto high = bound->negative ? 0 : bound->magnitude;
                    value.maximum = std::min(*value.maximum, high - (test.operation == less && high > 0));
                }
                return value;
            }

            extent read(node_id node) const {
                if (const auto n = natural(node)) return extent::fixed(*n);
                auto id = name(node);
                if (!id) id = length_source(node);
                if (!id) return {};
                const auto it = locals.find(*id);
                if (it == locals.end() || it->second.exposed) return {};
                auto x = it->second.value;
                if (!x.maximum && is_integer(type(node)) && integer_width(type(node)) <= 64) x.maximum = type_max(type(node));
                return x;
            }

            growth repetitions(std::size_t depth) const {
                auto product = growth::one();
                for (auto i = depth; i < loops.size(); ++i) product = product * loops[i];
                return conditional ? product.upper() : product;
            }

            // Only the growing quantity is multiplied by the trip count.
            // Peak live storage is multiplied only when past iterations
            // can still own their allocations.
            void allocate(const growth& size, const growth& count, bool retained, bool output) {
                const auto total = count * size;
                const auto peak = retained ? total : size;
                result.allocated = result.allocated + total;
                if (retained && !output) result.retained = result.retained + total;
                result.peak = result.peak + peak;
                if (!output) result.auxiliary = result.auxiliary + peak;
            }

            std::optional<iteration> counter(node_id condition, node_id update, bool closed_range) const {
                const auto* test = get<binary_expression>(ungroup(condition));
                const auto* step = get<assignment_expression>(expression(update));
                if (!test || !step) return {};
                const auto id = name(step->target);
                if (!id || !locals.contains(*id) || locals.at(*id).exposed) return {};
                node_id limit = test->right;
                auto op = test->operation;
                if (name(test->left) != id) {
                    if (name(test->right) != id) return {};
                    limit = test->left;
                    if (op == less) op = greater;
                    else if (op == greater) op = less;
                    else if (op == less_equals) op = greater_equals;
                    else if (op == greater_equals) op = less_equals;
                }
                auto change = step->operation;
                auto rhs = step->value;
                if (change == equals) {
                    const auto* expr = get<binary_expression>(ungroup(rhs));
                    if (!expr || name(expr->left) != id) return {};
                    change = expr->operation;
                    rhs = expr->right;
                }
                const auto amount = natural(rhs);
                if (!amount || !*amount) return {};
                const auto t = type(step->target);
                if (!is_integer(t) || integer_width(t) > 64) return {};
                const auto initial = read(step->target);
                const auto end = read(limit);
                auto source = name(limit);
                if (!source) source = length_source(limit);
                // A file constant can supply a literal bound without a local
                // slot. Only tracked locals have a write count to recheck.
                if (source && !locals.contains(*source)) source.reset();
                if (source == id || (!source && !end.literal)) return {};
                const auto cap = type_max(t);
                if (op == less || op == less_equals || (op == bang_equals && is_unsigned_integer(t) && initial.literal == 0)) {
                    if (!initial.literal || !end.maximum || *end.maximum > cap) return {};
                    const auto high = *end.maximum;
                    // A closed range stops at the upper endpoint before
                    // incrementing, even when the endpoint is the type maximum.
                    if (closed_range && op == less_equals && change == plus_equals && *amount == 1)
                        return iteration{ *id, end, end.size + growth::one(), source, *initial.literal > 0 };
                    if (op == less_equals && high == cap) return {};
                    const auto stop = high + (op == less_equals);
                    if (*initial.literal >= stop && op != bang_equals) return iteration{ *id, end, {}, source };
                    if (change == plus_equals || change == plus) {
                        if (op == bang_equals && *amount != 1) return {};
                        if (stop && *amount - 1 > cap - stop) return {};
                        const auto count = op == less_equals ? end.size + growth::one() : end.size;
                        return iteration{ *id, end, count, source, op != less_equals || *initial.literal > 0 };
                    }
                    if (!*initial.literal || op == bang_equals || !stop) return {};
                    auto factor = *amount;
                    if (change == shift_left || change == shift_left_equals) {
                        if (*amount >= integer_width(t)) return {};
                        factor = extent_value{1} << *amount;
                    } else if (change != star && change != star_equals) return {};
                    if (factor <= 1 || (stop - 1) > cap / factor) return {};
                    return iteration{ *id, end, end.size.logarithm(), source };
                }

                if (!end.literal) return {};
                const bool positive = op == greater || (op == greater_equals && *end.literal >= 1);
                if (!positive && !(op == bang_equals && *end.literal == 0 && is_unsigned_integer(t))) return {};
                if (change == minus || change == minus_equals) {
                    if (op == bang_equals && *amount != 1) return {};
                    if (is_unsigned_integer(t) && *amount - (op != greater_equals) > *end.literal) return {};
                    return iteration{ *id, initial, initial.size, {} };
                }
                if (change == slash || change == slash_equals) {
                    if (*amount < 2 || *amount > cap) return {};
                } else if (change == shift_right || change == shift_right_equals) {
                    if (*amount >= integer_width(t)) return {};
                } else return {};
                return iteration{ *id, initial, initial.size.logarithm(), {} };
            }

            bool can_exit(node_id node, bool skip_inner = false) {
                work.step();
                if (get<return_statement>(node) || get<throw_statement>(node)) return true;
                if (get<break_statement>(node) || get<continue_statement>(node)) return !skip_inner;
                if (const auto* block = get<block_statement>(node))
                    return std::ranges::any_of(block->statements, [&](node_id child) { return can_exit(child, skip_inner); });
                if (const auto* test = get<if_statement>(node))
                    return can_exit(test->then_branch, skip_inner) || (test->else_branch && can_exit(*test->else_branch, skip_inner));
                if (const auto* loop = get<for_statement>(node)) return can_exit(loop->body, true);
                if (const auto* loop = get<while_statement>(node)) return can_exit(loop->body, true);
                return get<do_while_statement>(node) || get<try_expression>(node) || get<match_statement>(node);
            }

            enum class loop_test { pre, post, closed_range };

            void loop(node_id test, node_id body, std::optional<node_id> update, loop_test kind = loop_test::pre) {
                const auto* block = get<block_statement>(body);
                const auto last = block && !block->statements.empty() ? block->statements.back() : body;
                const bool post_test = kind == loop_test::post;
                const auto info = counter(test, update.value_or(last), kind == loop_test::closed_range);
                auto count = info ? info->count : growth::unknown();
                if (count.zero() && !post_test) {
                    visit(test);
                    return;
                }
                if (post_test && count.zero()) count = growth::unknown();
                if (can_exit(body)) {
                    // A continue can skip the last statement of a while loop.
                    count = update ? count.upper() : growth::unknown();
                }
                std::size_t writes = 0;
                std::size_t limit_writes = 0;
                if (info) {
                    auto& x = locals.at(info->counter);
                    x.value = info->index;
                    x.value.literal.reset();
                    writes = x.writes;
                    if (info->limit) limit_writes = locals.at(*info->limit).writes;
                }
                const auto outer = times;
                times = times * count;
                const auto parent_limit = traversal_limit;
                traversal_limit = info && info->bounded_by_limit && !post_test ? info->limit : std::nullopt;
                loops.push_back(count);
                visit(test);
                visit(body);
                if (update) visit(*update);
                loops.pop_back();
                traversal_limit = parent_limit;
                times = outer;

                if (info) {
                    auto& x = locals.at(info->counter);
                    const bool changed = x.exposed || x.writes != writes + 1 ||
                        (info->limit && (locals.at(*info->limit).exposed || locals.at(*info->limit).writes != limit_writes));
                    if (changed) {
                        result.time = growth::unknown();
                        if (!result.allocated.zero()) result.peak = result.allocated = result.auxiliary = growth::unknown();
                        for (auto& [_, entry] : locals) {
                            if (!entry.buffer) continue;
                            entry.value.size = entry.buffer->capacity = growth::unknown();
                            entry.buffer->resized = true;
                        }
                    }
                    x.value = {};
                }
            }

            // A recursive edge must be guarded by a scalar base case and
            // strictly decrease the same parameter at every recursive site.
            // Do not infer a recurrence from the spelling of a function name.
            std::optional<usage> recursion(std::span<const node_id> code) {
                if (code.size() != 2 || !fn.effect_free() || !is_integer(fn.signature.return_type)) return {};
                const auto* condition = get<if_statement>(code.front());
                const auto* exit = get<return_statement>(code.back());
                if (!condition || condition->else_branch || !exit || !exit->expression) return {};
                auto base = condition->then_branch;
                if (const auto* block = get<block_statement>(base); block && block->statements.size() == 1)
                    base = block->statements.front();
                const auto* stop = get<return_statement>(base);
                const auto* test = get<binary_expression>(ungroup(condition->condition));
                if (!stop || !stop->expression || !test || (!name(*stop->expression) && !natural(*stop->expression))) return {};
                const auto parameter = name(test->left);
                const auto threshold = natural(test->right);
                if (!parameter || !threshold) return {};
                const auto pos = std::ranges::find(fn.signature.parameters, *parameter);
                if (pos == fn.signature.parameters.end()) return {};
                const auto k = static_cast<std::size_t>(pos - fn.signature.parameters.begin());
                if (!is_integer(fn.type(k)) || integer_width(fn.type(k)) > 64) return {};
                const bool until_zero = test->operation == double_equals && !*threshold;
                if (until_zero && !is_unsigned_integer(fn.type(k))) {
                    const auto* range = fn.scalar(fn.parameter(k));
                    auto nonnegative = [&](const comparison_contract& c) {
                        const auto* n = std::get_if<decimal_bound>(&c.right);
                        return !c.postcondition && !c.guard && c.left == contract_operand{k} && n && !n->negative &&
                               (c.operation == greater || c.operation == greater_equals);
                    };
                    if (!(range && range->lower && !range->lower->negative) &&
                        !std::ranges::any_of(fn.syntax.contracts.conditions, nonnegative)) return {};
                }
                if (!until_zero && test->operation != less && test->operation != less_equals) return {};
                if (test->operation == less && !*threshold) return {};
                const auto first = *threshold + (test->operation != less);
                if (!first) return {};
                unsigned calls = 0;
                bool by_half = false;
                bool unit = true;
                auto walk = [&](this auto& self, node_id node, unsigned depth) -> bool {
                    work.step();
                    if (depth > 64) return false;
                    node = ungroup(node);
                    if (name(node) || get<literal_expression>(node)) return true;
                    if (const auto* b = get<binary_expression>(node))
                        return (b->operation == plus || b->operation == minus || b->operation == star) &&
                            self(b->left, depth + 1) && self(b->right, depth + 1);
                    const auto* call = get<call_expression>(node);
                    if (!call || fn.file.symbol_for(node) != fn.id || call->arguments.size() != fn.arity()) return false;
                    for (std::size_t i = 0; i < fn.arity(); ++i)
                        if (i != k && name(call->arguments[i]) != fn.signature.parameters[i]) return false;
                    const auto* step = get<binary_expression>(ungroup(call->arguments[k]));
                    if (!step || name(step->left) != parameter) return false;
                    const auto d = natural(step->right);
                    if (!d || !*d) return false;
                    const bool half = (step->operation == slash && *d == 2) ||
                                      (step->operation == shift_right && *d == 1 && integer_width(fn.type(k)) > 1);
                    if (calls && half != by_half) return false;
                    if (!half && (step->operation != minus || *d > first)) return false;
                    unit &= *d == 1;
                    by_half = half;
                    ++calls;
                    return true;
                };
                if (!walk(*exit->expression, 0) || !calls) return {};
                auto size = locals.at(*parameter).value.size;
                usage summary;
                summary.output = growth::one();
                summary.stack = summary.auxiliary = growth::one() + (by_half ? size.logarithm() : size);
                if (calls == 1) summary.time = summary.stack;
                else if (size.constant()) summary.time = growth::one();
                else if (by_half && calls == 2) summary.time = size;
                else if (!by_half && size == growth::variable(fn.parameter(k).name)) {
                    summary.time = { { cost::term{ { fn.parameter(k).name, { 0, 0, calls } } } }, unit };
                } else summary.time = growth::unknown();
                return summary;
            }

            extent vector_operation(std::string_view method, const call_expression& call, std::span<const extent> inputs) {
                const auto owner = name(call.arguments.front());
                if (!owner || !locals.contains(*owner)) {
                    result.unknown_call();
                    return {};
                }
                auto& slot = locals.at(*owner);
                if (method == "size") return slot.value;
                if (method == "version" || method == "capacity" || method == "empty") return {};
                ++slot.writes;
                if (!slot.buffer || slot.exposed) {
                    result.unknown_call();
                    slot.value = {};
                    return {};
                }
                auto& buffer = *slot.buffer;
                if (method == "reserve" && inputs.size() == 2) {
                    const auto request = inputs[1].size;
                    // Multiple user-directed reserves need not grow geometrically.
                    if (buffer.depth != loops.size() || !buffer.reserved.zero() || !slot.value.size.zero() || conditional) {
                        result.time = result.allocated = result.peak = result.auxiliary = growth::unknown();
                        buffer.capacity = growth::unknown();
                    } else {
                        buffer.reserved = request;
                        buffer.reserve_source = name(call.arguments.at(1));
                        if (buffer.reserve_source && locals.contains(*buffer.reserve_source))
                            buffer.reserve_writes = locals.at(*buffer.reserve_source).writes;
                        else buffer.reserve_source.reset();
                        buffer.capacity = buffer.capacity + request;
                    }
                } else if (method == "push_back") {
                    const auto additions = repetitions(buffer.depth);
                    // Equal growth rates do not imply sufficient capacity
                    // (e.g. reserve(n / 2) followed by n pushes).
                    if (buffer.reserve_source && buffer.reserve_source == traversal_limit &&
                        locals.at(*buffer.reserve_source).writes == buffer.reserve_writes &&
                        loops.size() == buffer.depth + 1 && slot.value.size.zero() && !conditional) {
                        buffer.reserved = {};
                    } else buffer.resized = true;
                    slot.value = { slot.value.size + additions };
                    buffer.capacity = buffer.capacity + slot.value.size;
                } else {
                    slot.value = {};
                }
                return {};
            }

            extent call(node_id node, const call_expression& callee, local* target, bool output) {
                using enum instruction_kind;
                std::vector<extent> inputs(callee.arguments.size());
                for (std::size_t step = 0; step < callee.arguments.size(); ++step) {
                    const auto i = callee.parameter_at(step);
                    inputs[i] = visit(callee.arguments[i]);
                }
                if (target && vector_type(type(node)) && !callee.method && !callee.invoke_value) {
                    const auto id = fn.file.symbol_for(node);
                    if (id && std::holds_alternative<function_symbol>(fn.context[*id].value) &&
                        fn.context.function_syntax(*id).constructor != constructor_kind::none) {
                        target->buffer = storage{ growth::one(), {}, times, loops.size(), true };
                        return extent::fixed(0);
                    }
                }
                if (fn.file.indirect_calls.contains(node.index) || callee.invoke_value ||
                    fn.file.instruction_calls.contains(node.index) || callee.defaults_used) {
                    result.unknown_call();
                    return {};
                }
                const auto method = sequence_method(node, callee);
                if (method == "size" || method == "capacity" || method == "empty" || method == "version" ||
                    method == "push_back" || method == "pop_back" || method == "reserve" || method == "clear")
                    return vector_operation(method, callee, inputs);
                if (text_instruction(callee.instruction)) {
                    if (inputs.empty()) return {};
                    if (callee.instruction == text_construct && !is_string_view(type(node)) &&
                        is_string_view(type(callee.arguments.front()))) {
                        result.time = result.time + times * inputs[0].size;
                        allocate(inputs[0].size, times, false, output);
                    }
                    if (callee.instruction == text_slice) return { inputs[0].size.upper() };
                    if (callee.instruction == text_size || callee.instruction == text_bytes || callee.instruction == text_construct ||
                        callee.instruction == text_units) return inputs[0];
                    return {};
                }
                if (callee.instruction == span_array || callee.instruction == span_subspan)
                    return inputs.empty() ? extent{} : extent{ inputs.front().size.upper() };
                if (callee.instruction != none) {
                    if (callee.instruction != assume && callee.instruction != assume_bounds &&
                        callee.instruction != constant_assertion && !memory_predicate(callee.instruction)) result.unknown_call();
                    return {};
                }
                const auto id = fn.file.symbol_for(node);
                if (!id) {
                    if (is_class_type(type(node))) allocate(growth::one(), times, true, output);
                    else if (!is_struct_type(type(node)) && !is_integer(type(node))) result.unknown_call();
                    return {};
                }
                const function other(fn.context, *id);
                const auto& allocation = detail::allocation_for(fn.context, *id);
                if (const auto count = allocation.elements ? allocation.elements : allocation.bytes; allocation.single_request && count && *count < inputs.size()) {
                    const auto& extent = inputs[*count];
                    if (target) target->buffer = storage{ extent.size, {}, times, loops.size(), false };
                    else allocate(extent.size, times, true, output);
                    return extent;
                }
                if (allocation.release && allocation.release->first < callee.arguments.size()) {
                    if (auto address = name(callee.arguments[allocation.release->first]); address && locals.contains(*address)) {
                        auto& buffer = locals.at(*address).buffer;
                        if (buffer && !conditional && buffer->depth == loops.size() && !early_exit) buffer->released = true;
                    }
                    return {};
                }
                // The editor's effect summary has no body cost or bound expressions.
                if (other.signature.indexed_effects || other.syntax.external() || !other.well_formed() || !other.syntax.body() || other.arity() != inputs.size() ||
                    std::ranges::contains(work.active, *id)) {
                    result.unknown_call();
                    return {};
                }
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                    const auto& p = std::get<parameter_symbol>(other.parameter(i).value);
                    if (p.borrow == borrow_kind::mut || vector_type(p.type)) {
                        if (const auto alias = name(callee.arguments[i]); alias && locals.contains(*alias))
                            locals.at(*alias).exposed = true;
                    }
                }
                const auto stats = analysis{ other, work }.run(inputs);
                result.call(stats, times);
                if (!stats.allocated.zero() && !output) {
                    // The callee's output is temporary storage in this caller.
                    if (is_reference_type(type(node))) result.auxiliary = result.auxiliary + stats.output;
                    if (is_pointer(type(node))) {
                        result.peak = result.peak + (times * stats.allocated);
                        result.auxiliary = result.auxiliary + (times * stats.allocated);
                    }
                }
                if (sequence(type(node))) return { stats.output };
                return {};
            }

            extent assign(const assignment_expression& assignment) {
                const auto id = name(assignment.target);
                if (!id || !locals.contains(*id)) {
                    if (assignment.conditional_write) visit(assignment.target);
                    visit(assignment.value);
                    if (!assignment.conditional_write) visit(assignment.target);
                    return {};
                }
                const auto value = visit(assignment.value);
                auto& dest = locals.at(*id);
                ++dest.writes;
                if (is_text(type(assignment.target)) && assignment.operation == plus_equals) {
                    const auto size = dest.value.size + repetitions(0) * value.size;
                    result.time = result.time + times * size;
                    allocate(size, times, false, false);
                    dest.value = { size };
                } else if (assignment.operation == equals && !conditional && loops.empty()) dest.value = value;
                else dest.value = {};
                return dest.value;
            }

            extent binary(node_id node, const binary_expression& b, bool output) {
                const auto left = visit(b.left);
                const bool guarded = b.operation == double_ampersand || b.operation == double_pipe;
                if (guarded) ++conditional;
                auto right = visit(b.right);
                if (guarded) --conditional;
                if (is_text(type(b.left)) && is_text(type(b.right))) {
                    const auto size = left.size + right.size;
                    if (b.operation == plus) {
                        result.time = result.time + times * size;
                        allocate(size, times, false, output);
                        return { size };
                    }
                    result.time = result.time + (times * size).upper();
                }
                if (const auto n = natural(node)) return extent::fixed(*n);
                if (b.operation == slash && right.literal && *right.literal) {
                    if (left.maximum) return { left.size, {}, *left.maximum / *right.literal };
                    return { left.size };
                }
                if (b.operation == plus || b.operation == minus) return { (left.size + right.size).upper() };
                if (b.operation == star) return { (left.size * right.size).upper() };
                return {};
            }

            void returned_value(const return_statement& exit) {
                if (conditional || !loops.empty()) early_exit = true;
                if (!exit.expression) return;
                const auto expr = *exit.expression;
                if (fn.signature.return_type == type_symbol::void_type) {
                    // An expression-bodied void function still evaluates its call.
                    visit(expr);
                    return;
                }
                auto output = growth::one();
                const auto value = visit(expr, nullptr, true);
                if (sequence(fn.signature.return_type)) output = value.size + growth::one();
                const auto id = name(expr);
                if (id && locals.contains(*id) && locals.at(*id).buffer) {
                    auto& buffer = *locals.at(*id).buffer;
                    buffer.returned = !conditional && !returned;
                    if (is_pointer(fn.signature.return_type)) output = buffer.capacity;
                } else if (is_pointer(fn.signature.return_type) && get<call_expression>(ungroup(expr))) output = value.size;
                if (returned && result.output != output) result.output = (result.output + output).upper();
                else result.output = output;
                returned = true;
            }

            extent visit(node_id node, local* target = nullptr, bool output = false) {
                if (++nesting > 128) throw incomplete::budget;
                work.step();
                result.time = result.time + (conditional || early_exit ? times.upper() : times);
                const auto value = inspect(ungroup(node), target, output);
                --nesting;
                return value;
            }

            extent inspect(node_id node, local* target, bool output) {
                if (const auto* block = get<block_statement>(node)) {
                    if (!block->requires_constant) for (auto child : block->statements) visit(child);
                } else if (const auto* v = get<variable_declaration>(node)) {
                    const auto id = fn.file.symbol_for(node);
                    if (!id) throw incomplete::unsupported;
                    auto& slot = locals[*id];
                    slot.value = visit(v->initializer, &slot);
                    if (const auto origin = name(v->initializer); origin && locals.contains(*origin) && vector_type(type(v->initializer))) {
                        locals.at(*origin).exposed = slot.exposed = true;
                        slot.value = {};
                    }
                } else if (const auto* stmt = get<expression_statement>(node)) {
                    if (!stmt->requires_constant) return visit(stmt->expression);
                } else if (const auto* exit = get<return_statement>(node)) {
                    returned_value(*exit);
                } else if (const auto* branch = get<if_statement>(node)) {
                    visit(branch->condition);
                    ++conditional;
                    visit(branch->then_branch);
                    if (branch->else_branch) visit(*branch->else_branch);
                    --conditional;
                } else if (const auto* range = get<range_initializer>(node)) {
                    visit(range->counter);
                    visit(range->limit);
                } else if (const auto* pre = get<for_statement>(node)) {
                    visit(pre->initializer);
                    loop(pre->condition, pre->body, pre->update, pre->last_iteration ? loop_test::closed_range : loop_test::pre);
                } else if (const auto* pre = get<while_statement>(node)) {
                    loop(pre->condition, pre->body, {});
                } else if (const auto* post = get<do_while_statement>(node)) {
                    loop(post->condition, post->body, {}, loop_test::post);
                } else if (const auto* b = get<binary_expression>(node)) {
                    return binary(node, *b, output);
                } else if (const auto* unary = get<unary_expression>(node)) {
                    const auto value = visit(unary->operand);
                    if (unary->operation == ampersand) {
                        if (const auto id = name(unary->operand); id && locals.contains(*id)) locals.at(*id).exposed = true;
                    }
                    if (unary->operation == open_parenthesis && is_integer(type(node)) &&
                        is_integer(type(unary->operand)) && integer_width(type(node)) >= integer_width(type(unary->operand))) return value;
                    return read(node);
                } else if (const auto* index = get<subscript_expression>(node)) {
                    visit(index->array);
                    visit(index->index);
                } else if (const auto* a = get<array_expression>(node)) {
                    for (auto element : a->elements) visit(element);
                    if (!is_fixed_array(type(node))) allocate(growth::one(), times, false, output);
                    return extent::fixed(a->elements.size());
                } else if (const auto* invocation = get<call_expression>(node)) {
                    return call(node, *invocation, target, output);
                } else if (const auto* assignment = get<assignment_expression>(node)) {
                    return assign(*assignment);
                } else if (const auto* selection = get<match_statement>(node)) {
                    ++conditional;
                    selection->for_each_child([&](node_id child) { visit(child); });
                    --conditional;
                } else if (get<literal_expression>(node)) {
                    if (is_text(type(node))) return { growth::one() };
                    return read(node);
                } else if (get<name_expression>(node) || get<qualified_name_expression>(node)) {
                    return read(node);
                } else if (!get<break_statement>(node) && !get<continue_statement>(node) &&
                           !get<null_expression>(node) && !get<layout_expression>(node) && !get<noexcept_expression>(node)) {
                    result.unknown_call();
                }
                return {};
            }

            usage run(std::span<const extent> inputs = {}) {
                work.step();
                if (work.active.size() >= 16 || !fn.syntax.body() || fn.arity() > 128 || fn.syntax.external()) throw incomplete::budget;
                for (std::size_t i = 0; i < fn.arity(); ++i)
                    locals[fn.signature.parameters[i]].value = inputs.empty() ? parameter(i) : inputs[i];
                if (const auto* body = get<block_statement>(*fn.syntax.body()))
                    if (auto summary = recursion(body->statements)) return *summary;
                work.active.push_back(fn.id);
                visit(*fn.syntax.body());
                work.active.pop_back();
                for (const auto& [_, slot] : locals) {
                    if (!slot.buffer) continue;
                    const auto& b = *slot.buffer;
                    const bool retain = !b.managed && !b.released && !b.returned;
                    allocate(b.capacity, b.instances, retain, b.returned);
                    if (b.returned && b.resized) result.auxiliary = result.auxiliary + b.capacity.upper();
                }
                if (!returned && fn.signature.return_type != type_symbol::void_type) result.output = growth::unknown();
                return result;
            }
        };

        std::optional<usage> estimate(const function& fn, detail_level level) {
            try {
                budget work{ level == detail_level::hover ? 4096u : 16384u };
                return analysis{ fn, work }.run();
            } catch (incomplete) {
                return {};
            }
        }
    }

    std::optional<complexity_bounds> analyze_complexity(const function& fn, detail_level level) {
        const auto costs = estimate(fn, level);
        return costs ? costs->describe() : std::nullopt;
    }

    bool constant_cost_without_heap(const function& fn) {
        const auto costs = estimate(fn, detail_level::hover);
        return costs && costs->time.constant() && costs->peak.zero();
    }
} // namespace mamba::proof
