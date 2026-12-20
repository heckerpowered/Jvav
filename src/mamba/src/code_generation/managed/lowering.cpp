#include <code_generation/managed/module.h>
#include <code_generation/managed/instructions.h>
#include <code_generation/source_error.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/flow/closures.h>
#include <code_generation/managed/binary.h>
#include <messages.h>

#include <algorithm>
#include <bit>
#include <iterator>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <boost/nowide/utf/utf.hpp>

namespace mamba::managed {
    namespace {
        using enum type_symbol;
        using enum token_kind;

        constexpr auto capture_word = integer_type(64);

        // Single-field closures travel as the field itself. Larger environments
        // are private immutable arrays. Sharing the array preserves snapshot
        // semantics because all captured values have already been flattened.
        type_symbol host_type(const compilation_context& context, type_symbol type) {
            if (!is_struct_type(type)) return type;
            const auto& record = context.declarations.native_definition(type);
            if (!record.closure_environment) return type;
            return record.fields.size() == 1 ? record.fields.front().second : array_of(capture_word);
        }

        opcode binary_operation(token_kind token) {
            switch (token) {
                case plus:           return opcode::add;
                case minus:          return opcode::subtract;
                case star:           return opcode::multiply;
                case slash:          return opcode::divide;
                case percent:        return opcode::modulo;
                case shift_left:     return opcode::left_shift;
                case shift_right:    return opcode::right_shift;
                case ampersand:      return opcode::bit_and;
                case token_kind::pipe: return opcode::bit_or;
                case hat:            return opcode::bit_xor;
                case double_equals:  return opcode::equal;
                case bang_equals:    return opcode::unequal;
                case less:           return opcode::less;
                case less_equals:    return opcode::less_equal;
                case greater:        return opcode::greater;
                case greater_equals: return opcode::greater_equal;
                default: throw std::logic_error("invalid binary operator");
            }
        }

        using indices = std::unordered_map<std::size_t, std::size_t>;

        struct file_layout {
            indices globals;
            std::optional<std::size_t> initializer;
            vm::local_scopes scopes;
        };

        class lowering {
        public:
            lowering(const compilation_context& context, function_body file, file_layout& layout, const std::map<std::string, std::size_t>& functions, method& body, managed_target target) :
                context(context), file(file), globals(layout.globals), scopes(layout.scopes), functions(functions), body(body), target(target) {}

            void emit(const control_flow_graph& graph, std::span<const symbol_id> parameters = {}) {
                // Slot indices are logical. Only the JVM expands double to two slots.
                for (const auto id : parameters) slots.emplace(id.index, slots.size());
                if (body.parameters.size() > parameters.size()) {
                    output = parameters.size();
                    body.max_stack = 3;
                    emit(opcode::load, status_type, *output);
                    emit(opcode::small_integer, integer, 0);
                    emit(opcode::small_integer, integer, 0);
                    emit(opcode::store_element, integer);
                }
                for (const auto& block : graph.blocks) {
                    if (!block.reachable) continue;
                    for (const auto node : block.operations) {
                        if (!std::holds_alternative<variable_declaration>(file.syntax.tree[node].value)) continue;
                        const auto id = file.symbol_for(node).value();
                        if (globals.contains(id.index)) continue;
                        slots.emplace(id.index, body.parameters.size() + body.locals.size());
                        body.locals.push_back(host_type(context, std::get<variable_symbol>(context[id].value).type.value()));
                    }
                }

                body.labels = graph.blocks.size();
                emit(opcode::jump, void_type, graph.entry.index);
                for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
                    const auto& block = graph.blocks[i];
                    if (!block.reachable) continue;
                    handlers.clear();
                    for (const auto& target : block.handlers) handlers.push_back({ target.pattern, target.target.index, 0 });
                    // A transfer to the very next block is simple fallthrough.
                    if (body.code.back().op == opcode::jump && body.code.back().index == i) body.code.pop_back();
                    emit(opcode::label, void_type, i);
                    for (const auto node : block.operations) statement(node);
                    if (!block.operations.empty() && std::holds_alternative<unreachable_terminator>(block.terminator)) {
                        const auto& last = file.syntax.tree[block.operations.back()].value;
                        if (const auto* sequence = std::get_if<assembly_expression>(&last); sequence && sequence->terminates) continue;
                    }
                    terminate(block.terminator);
                }
                if (scratch) {
                    // Reuse one caller-owned status cell across loop iterations.
                    body.code.insert(body.code.begin(), {
                        { opcode::small_integer, integer, 1 }, { opcode::new_array, integer }, { opcode::store, status_type, *scratch }
                    });
                }
            }

        private:
            const compilation_context& context;
            function_body file;
            const indices& globals;
            vm::local_scopes& scopes;
            const std::map<std::string, std::size_t>& functions;
            method& body;
            managed_target target;
            indices slots;
            static constexpr auto status_type = array_of(integer);
            std::optional<std::size_t> output, scratch, exception;
            struct handler {
                std::optional<node_id> pattern;
                std::size_t label;
                std::size_t keep;
            };
            std::vector<handler> handlers;
            // Types below the expression currently being evaluated. An
            // exceptional edge must drop exactly the abandoned operands.
            std::vector<type_symbol> operands;

            std::size_t local(type_symbol type) {
                const auto slot = body.parameters.size() + body.locals.size();
                body.locals.push_back(host_type(context, type));
                return slot;
            }

            std::size_t exception_slot() {
                if (!exception) exception = local(integer);
                return *exception;
            }

            void propagate() {
                body.max_stack = std::max(body.max_stack, 2 * operands.size() + 5);
                emit(opcode::store, integer, exception_slot());
                auto live = operands.size();
                for (const auto& target : handlers) {
                    while (live > target.keep) emit(opcode::discard, operands[--live]);
                    if (!target.pattern) return emit(opcode::jump, void_type, target.label);
                    const auto range = exception_pattern(context, file.source, target.pattern);
                    emit(opcode::load, integer, exception_slot());
                    scalar(integer, range.first);
                    emit(opcode::subtract, integer);
                    scalar(integer, range.last - range.first);
                    emit(opcode::less_equal, integer_type(32, true));
                    emit(opcode::if_true, boolean, target.label);
                }
                while (live) emit(opcode::discard, operands[--live]);
                if (!output) return emit(opcode::trap);
                emit(opcode::load, status_type, *output);
                emit(opcode::small_integer, integer, 0);
                emit(opcode::load, integer, exception_slot());
                emit(opcode::store_element, integer);
                if (is_reference_type(body.result)) emit(opcode::null_reference);
                else if (body.result == real) scalar(real, 0.0);
                else if (body.result != void_type) emit(opcode::small_integer, body.result, 0);
                emit(opcode::ret, body.result);
            }

            void check_status(type_symbol result) {
                const auto success = body.labels++;
                auto load_status = [&] {
                    emit(opcode::load, status_type, *scratch);
                    emit(opcode::small_integer, integer, 0);
                    emit(opcode::load_element, integer);
                };
                load_status();
                emit(opcode::if_false, integer, success);
                if (result != void_type) emit(opcode::discard, result);
                load_status();
                propagate();
                emit(opcode::label, void_type, success);
            }

            void emit_match(const match_statement& selection, std::size_t depth) {
                auto bind = [&](node_id declaration) {
                    const auto id = file.symbol_for(declaration).value();
                    const auto type = std::get<variable_symbol>(context[id].value).type.value();
                    const auto& var = std::get<variable_declaration>(file.syntax.tree[declaration].value);
                    slots.emplace(id.index, local(type));
                    expression(var.initializer, depth);
                    access(id, type, true);
                };
                if (selection.subject) bind(*selection.subject);
                const auto join = body.labels++;
                for (const auto& arm : selection.arms) {
                    const auto miss = body.labels++;
                    if (!arm.tests.empty()) {
                        const auto hit = body.labels++;
                        for (auto test : arm.tests) {
                            expression(test, depth);
                            emit(opcode::if_true, boolean, hit);
                        }
                        emit(opcode::jump, void_type, miss);
                        emit(opcode::label, void_type, hit);
                    }
                    for (auto field : arm.bindings) bind(field);
                    if (arm.guard) {
                        expression(*arm.guard, depth);
                        emit(opcode::if_false, boolean, miss);
                    }
                    expression(arm.body, depth);
                    emit(opcode::jump, void_type, join);
                    emit(opcode::label, void_type, miss);
                }
                if (selection.fallback) expression(*selection.fallback, depth);
                else emit(opcode::trap);
                emit(opcode::label, void_type, join);
            }

            void emit_try(const try_expression& attempt, type_symbol type, std::size_t depth) {
                const bool optional = attempt.kind == try_kind::optional;
                const bool forced = attempt.kind == try_kind::forced;
                const auto count = optional || forced ? 1 : attempt.handlers.size();
                const auto join = body.labels++;
                std::vector<handler> targets;
                for (std::size_t i = 0; i < count; ++i) {
                    auto pattern = optional || forced ? std::optional<node_id>{} : attempt.handlers[i].pattern;
                    targets.push_back({ pattern, body.labels++, operands.size() });
                }
                handlers.insert(handlers.begin(), targets.begin(), targets.end());
                expression(attempt.body, depth);
                handlers.erase(handlers.begin(), handlers.begin() + targets.size());
                if (optional) {
                    const auto item = element_type(type);
                    const auto value = local(item);
                    emit(opcode::store, item, value);
                    array_literal(type, 1, depth, [&](std::size_t) { emit(opcode::load, item, value); });
                }
                emit(opcode::jump, void_type, join);
                for (std::size_t i = 0; i < count; ++i) {
                    emit(opcode::label, void_type, targets[i].label);
                    if (forced) {
                        emit(opcode::trap);
                        continue;
                    }
                    if (optional) {
                        emit(opcode::small_integer, integer, 0);
                        emit(opcode::new_array, element_type(type));
                    } else {
                        const auto& arm = attempt.handlers[i];
                        if (arm.binding) {
                            const auto id = *file.symbol_for(*arm.binding);
                            slots.emplace(id.index, local(file.expression_for(*arm.pattern)->type));
                            statement(*arm.binding);
                        }
                        expression(arm.body, depth);
                    }
                    emit(opcode::jump, void_type, join);
                }
                emit(opcode::label, void_type, join);
            }

            void emit(opcode op, type_symbol type = void_type, std::size_t index = 0) {
                body.code.push_back({ op, host_type(context, type), index });
            }

            void access(symbol_id id, type_symbol type, bool store) {
                if (const auto it = slots.find(id.index); it != slots.end()) {
                    emit(store ? opcode::store : opcode::load, type, it->second);
                } else {
                    emit(store ? opcode::store_static : opcode::load_static, type, globals.at(id.index));
                }
            }

            void statement(node_id node) {
                if (const auto* sequence = std::get_if<assembly_expression>(&file.syntax.tree[node].value)) {
                    return vm::emit_sequence({ target, context, file, node, slots, globals, scopes, functions, body }, *sequence);
                }
                if (const auto* expr = file.expression_for(node); expr && expr->evaluated_void) return;
                if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[node].value)) {
                    expression(var->initializer);
                    access(file.symbol_for(node).value(), file.expression_for(var->initializer)->converted_type(), true);
                    return;
                }
                expression(node);
                const auto type = file.expression_for(node)->converted_type();
                if (type != void_type) emit(opcode::discard, type);
            }

            void terminate(const block_terminator& terminator) {
                if (const auto* end = std::get_if<unreachable_terminator>(&terminator)) {
                    if (end->trap) return emit(opcode::trap);
                    // A verifier sees a void call that could return. Close its
                    // impossible normal edge without manufacturing a result.
                    const auto stop = body.labels++;
                    emit(opcode::label, void_type, stop);
                    return emit(opcode::jump, void_type, stop);
                }
                if (const auto* raised = std::get_if<throw_terminator>(&terminator)) {
                    expression(raised->expression);
                    const auto type = file.expression_for(raised->expression)->type;
                    scalar(integer, context.declarations.definition(type).first_exception);
                    emit(opcode::add, integer);
                    return propagate();
                }
                if (const auto* edge = std::get_if<jump>(&terminator)) {
                    emit(opcode::jump, void_type, edge->target.index);
                    return;
                }
                if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
                    expression(branch->condition);
                    emit(opcode::if_true, boolean, branch->if_true.index);
                    emit(opcode::jump, void_type, branch->if_false.index);
                    return;
                }
                if (const auto* exit = std::get_if<return_terminator>(&terminator)) {
                    const auto& result = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                    if (result.expression) expression(*result.expression);
                }
                emit(opcode::ret, body.result);
            }

            void shift_distance(type_symbol count, unsigned width) {
                const bool wide = integer_width(count) > 32;
                if (std::has_single_bit(width)) {
                    if (wide) emit(opcode::narrow);
                    emit(opcode::small_integer, integer, width - 1);
                    emit(opcode::bit_and, integer);
                    return;
                }

                // Reduce before narrowing. The first remainder lies strictly
                // between -width and width, even for a 64-bit shift count.
                const auto carrier = integer_type(wide ? 64 : 32, is_unsigned_integer(count));
                emit(opcode::small_integer, carrier, width);
                emit(opcode::modulo, carrier);
                if (wide) emit(opcode::narrow);
                if (is_unsigned_integer(count)) return;
                emit(opcode::small_integer, integer, width);
                emit(opcode::add, integer);
                emit(opcode::small_integer, integer, width);
                emit(opcode::modulo, integer);
            }

            void binary_operator(const bound_operator& operation) {
                if (operation.shift_count_type != type_symbol::error) {
                    shift_distance(operation.shift_count_type, integer_width(operation.operand_type));
                }
                emit(binary_operation(operation.operation), operation.operand_type);
            }

            void integer_cast(const bound_operator& operation) {
                const auto source = operation.operand_type;
                if (operation.bit_offset) {
                    emit(opcode::small_integer, integer, operation.bit_offset);
                    emit(opcode::right_shift, integer_type(integer_width(source), true));
                }
                const bool from_wide = integer_width(source) > 32;
                const bool to_wide = integer_width(operation.result_type) > 32;
                if (from_wide && !to_wide) emit(opcode::narrow);
                if (!from_wide && to_wide) emit(opcode::widen, source);
                // The enclosing expression normalizes the result to its exact width.
            }

            // depth counts live values below this expression. Two words per
            // value cover double, duplication and the temporaries used by !/~.
            void expression(node_id node, std::size_t depth = 0) {
                body.max_stack = std::max(body.max_stack, 2 * (depth + 2));
                std::vector<node_id> parents;
                while (std::holds_alternative<std::monostate>(file.expression_for(node)->constant)) {
                    const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
                    if (!binary) break;
                    parents.push_back(node);
                    node = binary->left;
                }
                value(node, *file.expression_for(node), depth);
                for (;;) {
                    const auto& current = *file.expression_for(node);
                    const auto bits = integer_width(current.type);
                    if (bits && bits != 32 && bits != 64) emit(opcode::normalize, current.type);
                    if (current.conversion == implicit_conversion::integer_to_double) emit(opcode::to_double, current.type);
                    if (current.conversion == implicit_conversion::integer_width_change && bits <= 32 && integer_width(current.converted_type()) > 32) {
                        emit(opcode::widen, current.type);
                    }
                    if (parents.empty()) return;
                    node = parents.back();
                    parents.pop_back();
                    const auto& binary = std::get<binary_expression>(file.syntax.tree[node].value);
                    if (binary.operation == coalesce) {
                        const auto optional = file.expression_for(binary.left)->type;
                        const auto absent = body.labels++;
                        const auto join = body.labels++;
                        emit(opcode::duplicate, optional);
                        emit(opcode::array_length);
                        emit(opcode::if_false, integer, absent);
                        emit(opcode::small_integer, integer, 0);
                        emit(opcode::load_element, element_type(optional));
                        emit(opcode::jump, void_type, join);
                        emit(opcode::label, void_type, absent);
                        emit(opcode::discard, optional);
                        expression(binary.right, depth);
                        emit(opcode::label, void_type, join);
                    } else if (binary.operation == double_ampersand || binary.operation == double_pipe) {
                        // Keep the left value on the taken edge. Otherwise
                        // replace it with the value of the right operand.
                        const auto join = body.labels++;
                        emit(opcode::duplicate, boolean);
                        emit(binary.operation == double_ampersand ? opcode::if_false : opcode::if_true, boolean, join);
                        emit(opcode::discard, boolean);
                        expression(binary.right, depth);
                        emit(opcode::label, void_type, join);
                    } else {
                        operands.push_back(file.expression_for(binary.left)->converted_type());
                        expression(binary.right, depth + 1);
                        operands.pop_back();
                        binary_operator(*file.expression_for(node)->operation);
                    }
                }
            }

            void thread_fence(node_id argument, std::size_t depth) {
                if (const auto* order = std::get_if<std::int32_t>(&file.expression_for(argument)->constant)) {
                    if (*order != static_cast<std::int32_t>(fence_order::relaxed)) emit(opcode::thread_fence, void_type, static_cast<std::size_t>(*order));
                    return;
                }

                // A full fence satisfies every non-relaxed order on both hosts.
                // The zero encoding of relaxed lets us skip it with one branch.
                const auto done = body.labels++;
                expression(argument, depth);
                emit(opcode::if_false, integer, done);
                emit(opcode::thread_fence, void_type, static_cast<std::size_t>(fence_order::sequentially_consistent));
                emit(opcode::label, void_type, done);
            }

            void scalar(type_symbol type, const constant_value& value) {
                emit(opcode::constant, type, body.constants.size());
                body.constants.push_back(value);
            }

            void array_literal(type_symbol type, std::size_t count, std::size_t depth, auto element) {
                const auto item = element_type(type);
                body.max_stack = std::max(body.max_stack, 2 * (depth + 3));
                scalar(integer, static_cast<std::int32_t>(count));
                emit(opcode::new_array, item);
                for (std::size_t i = 0; i < count; ++i) {
                    emit(opcode::duplicate, type);
                    scalar(integer, static_cast<std::int32_t>(i));
                    operands.insert(operands.end(), { type, type, integer });
                    element(i);
                    operands.resize(operands.size() - 3);
                    emit(opcode::store_element, item);
                }
            }

            using array_slots = std::unordered_map<const array_value*, std::size_t>;

            void constant_array_literal(type_symbol type, const array_value& array, std::size_t depth, array_slots& emitted) {
                const auto element = element_type(type);
                array_literal(type, array.elements.size(), depth, [&](std::size_t i) {
                    const auto& item = array.elements[i];
                    const auto* nested = std::get_if<constant_array>(&item);
                    if (!nested) return scalar(element, item);
                    if (const auto found = emitted.find(nested->get()); found != emitted.end()) {
                        return emit(opcode::load, element, found->second);
                    }

                    // Reuse a row referenced multiple times by a folded array.
                    constant_array_literal(element, **nested, depth + 3, emitted);
                    const auto slot = body.parameters.size() + body.locals.size();
                    body.locals.push_back(element);
                    emitted.emplace(nested->get(), slot);
                    emit(opcode::duplicate, element);
                    emit(opcode::store, element, slot);
                });
            }

            void environment(type_symbol storage, std::span<const node_id> args, std::size_t depth) {
                if (args.size() == 1) return expression(args.front(), depth);
                array_literal(storage, args.size(), depth, [&](std::size_t i) {
                    expression(args[i], depth + 3);
                    const auto type = file.expression_for(args[i])->type;
                    if (type == real) emit(opcode::double_to_bits);
                    else if (integer_width(type) <= 32) emit(opcode::widen, type);
                });
            }

            void captured_field(const bound_operator& field) {
                if (!has_array_storage(host_type(context, field.operand_type))) return;
                scalar(integer, static_cast<std::int32_t>(field.field_index));
                emit(opcode::load_element, capture_word);
                if (field.result_type == real) emit(opcode::bits_to_double);
                else if (integer_width(field.result_type) <= 32) emit(opcode::narrow);
            }

            void value(node_id node, const bound_expression& bound, std::size_t depth, std::span<const std::size_t> inputs = {}) {
                const auto storage = host_type(context, bound.type);
                if (is_class_type(bound.type) || is_struct_type(storage) ||
                    (bound.operation && is_class_type(bound.operation->operand_type)) ||
                    std::holds_alternative<static_address>(bound.constant))
                    throw std::invalid_argument(file.syntax.language(msg::managed_record));
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* array = std::get_if<array_expression>(&syntax)) {
                    return array_literal(bound.type, array->elements.size(), depth, [&](std::size_t i) { expression(array->elements[i], depth + 3); });
                }
                if (has_array_storage(bound.type) && std::holds_alternative<name_expression>(syntax)) {
                    const auto id = file.symbol_for(node).value();
                    if (slots.contains(id.index) || globals.contains(id.index)) return access(id, bound.type, false);
                }
                if (const auto* array = std::get_if<constant_array>(&bound.constant)) {
                    array_slots emitted;
                    return constant_array_literal(bound.type, **array, depth, emitted);
                }
                if (!std::holds_alternative<std::monostate>(bound.constant)) return scalar(bound.type, bound.constant);
                if (std::holds_alternative<caught_value>(syntax)) {
                    emit(opcode::load, integer, exception_slot());
                    scalar(integer, context.declarations.definition(bound.type).first_exception);
                    emit(opcode::subtract, integer);
                } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                    emit_match(*selection, depth);
                } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                    emit_try(*attempt, bound.type, depth);
                } else if (std::holds_alternative<name_expression>(syntax)) {
                    access(file.symbol_for(node).value(), bound.type, false);
                } else if (std::holds_alternative<qualified_name_expression>(syntax)) {
                    access(file.symbol_for(node).value(), bound.operation->operand_type, false);
                    emit(opcode::array_length);
                } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    expression(item->array, depth);
                    operands.push_back(file.expression_for(item->array)->converted_type());
                    expression(item->index, depth + 1);
                    operands.pop_back();
                    emit(opcode::load_element, bound.type);
                } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    expression(group->expression, depth);
                } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    if (storage != bound.type && !file.symbol_for(node)) return environment(storage, call->arguments, depth);
                    if (bound.scalar && !file.symbol_for(node)) return expression(call->arguments.front(), depth);
                    if (call->instruction == instruction_kind::fence) return thread_fence(call->arguments.front(), depth);
                    const auto id = file.symbol_for(node).value();
                    if (context.is_fence_call(id)) return thread_fence(call->arguments.front(), depth);
                    if (context.function_syntax(id).external()) {
                        throw std::invalid_argument(file.syntax.language(msg::managed_external, context[id].name));
                    }
                    const auto& parameters = context.function_syntax(id).parameters;
                    const auto live = operands.size();
                    // On a stack machine, reorder only after evaluating all
                    // explicit arguments. Nested calls can use their own locals.
                    std::vector<std::size_t> saved;
                    if (!call->evaluation_order.empty()) {
                        saved.resize(call->arguments.size());
                        for (const auto i : call->evaluation_order) {
                            if (parameters[i].requires_constant) continue;
                            const auto arg = call->arguments[i];
                            if (const auto copy = file.syntax.tree.copied_argument(arg)) {
                                saved[i] = saved[*copy];
                                continue;
                            }
                            const auto type = file.expression_for(arg)->converted_type();
                            if (file.syntax.tree.default_call(*call, i)) value(arg, *file.expression_for(arg), depth, saved);
                            else expression(arg, depth);
                            saved[i] = local(type);
                            emit(opcode::store, type, saved[i]);
                        }
                    }
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        if (parameters[i].requires_constant) continue;
                        const auto type = file.expression_for(call->arguments[i])->converted_type();
                        if (!inputs.empty()) emit(opcode::load, type, inputs[*file.syntax.tree.copied_argument(call->arguments[i])]);
                        else if (saved.empty()) expression(call->arguments[i], depth);
                        else emit(opcode::load, type, saved[i]);
                        operands.push_back(type);
                        ++depth;
                    }
                    if (!saved.empty() || !inputs.empty()) body.max_stack = std::max(body.max_stack, 2 * (depth + 1));
                    operands.resize(live);
                    const bool can_throw = !std::get<function_symbol>(context[id].value).is_noexcept();
                    if (can_throw) {
                        if (!scratch) scratch = local(status_type);
                        emit(opcode::load, status_type, *scratch);
                    }
                    emit(opcode::call, bound.type, functions.at(context.runtime_name(id, file.callee_index(node))));
                    if (can_throw) check_status(bound.type);
                } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    const auto id = file.symbol_for(assignment->target).value();
                    if (bound.operation) {
                        access(id, bound.type, false);
                        operands.push_back(bound.type);
                    }
                    expression(assignment->value, depth + bound.operation.has_value());
                    if (bound.operation) {
                        operands.pop_back();
                        binary_operator(*bound.operation);
                        const auto bits = integer_width(bound.type);
                        if (bits && bits != 32 && bits != 64) emit(opcode::normalize, bound.type);
                    }
                    emit(opcode::duplicate, bound.type);
                    access(id, bound.type, true);
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    expression(unary->operand, depth);
                    switch (unary->operation) {
                        case dot:
                            if (is_struct_type(bound.operation->operand_type)) return captured_field(*bound.operation);
                            return emit(opcode::array_length);
                        case open_parenthesis:
                        case open_bracket: return integer_cast(*bound.operation);
                        case plus:  return;
                        case minus: return emit(opcode::negate, bound.type);
                        case bang:  return emit(opcode::logical_not, boolean);
                        case tilde: return emit(opcode::complement, bound.type);
                        default: throw std::logic_error(file.syntax.language(msg::emit_expression));
                    }
                } else {
                    throw std::logic_error(file.syntax.language(msg::emit_expression));
                }
            }
        };

        void append_body(method& caller, const method& callee) {
            const auto slots = caller.parameters.size() + caller.locals.size();
            const auto labels = caller.labels;
            const auto constants = caller.constants.size();
            const auto exit = labels + callee.labels;
            caller.locals.insert(caller.locals.end(), callee.parameters.begin(), callee.parameters.end());
            caller.locals.insert(caller.locals.end(), callee.locals.begin(), callee.locals.end());
            caller.constants.insert(caller.constants.end(), callee.constants.begin(), callee.constants.end());
            caller.labels = exit + 1;

            // The last argument is on top. All arguments have already been evaluated once.
            for (auto i = callee.parameters.size(); i > 0; --i) {
                caller.code.push_back({ opcode::store, callee.parameters[i - 1], slots + i - 1 });
            }
            for (auto item : callee.code) {
                switch (item.op) {
                    case opcode::load:
                    case opcode::store:    item.index += slots; break;
                    case opcode::constant: item.index += constants; break;
                    case opcode::explicit_instruction:
                        vm::append_instruction(caller, callee.explicit_code.at(item.index), slots, constants, labels);
                        continue;
                    case opcode::label:
                    case opcode::jump:
                    case opcode::if_true:
                    case opcode::if_false: item.index += labels; break;
                    case opcode::ret:      item = { opcode::jump, void_type, exit }; break;
                    default: break;
                }
                caller.code.push_back(item);
            }
            // A returned value remains on the stack at the continuation.
            caller.code.push_back({ opcode::label, void_type, exit });
            caller.temporary_words += callee.temporary_words;
        }

        struct expansion_options {
            managed_target target;
            std::unordered_set<std::size_t> limited_callers;
            bool required_only = false;
        };

        void expand_calls(module& program, const compilation_context& context, const std::map<std::string, std::size_t>& functions, const expansion_options& options) {
            if (context.inline_order.empty()) return;
            std::vector<inline_policy> available(program.methods.size());
            auto expand = [&](std::size_t index) {
                auto& caller = program.methods[index];
                const bool required_only = options.required_only || options.limited_callers.contains(index);
                auto eligible = [&](instruction item) {
                    if (item.op != opcode::call) return false;
                    const auto policy = available[item.index];
                    return policy == inline_policy::required || (policy == inline_policy::preferred && !required_only);
                };
                if (std::ranges::none_of(caller.code, eligible)) return;
                const auto original = std::exchange(caller.code, {});
                std::size_t extra_stack = 0;
                for (const auto item : original) {
                    if (!eligible(item)) {
                        caller.code.push_back(item);
                        continue;
                    }
                    const auto& callee = program.methods[item.index];
                    if (available[item.index] == inline_policy::required) caller.expanded_required_call = true;
                    append_body(caller, callee);
                    extra_stack = std::max(extra_stack, callee.max_stack);
                    // Each instruction except a label needs at least one byte.
                    if (caller.locals.size() > UINT16_MAX || (options.target == managed_target::jvm && caller.code.size() > UINT16_MAX + caller.labels)) {
                        throw method_limit(index, caller);
                    }
                }
                caller.max_stack += extra_stack;
            };

            for (const auto id : context.inline_order) {
                for (const auto instance : context.runtime_instances(id)) {
                    const auto index = functions.at(context.runtime_name(id, instance));
                    if (program.methods[index].inlining == inline_policy::none) continue;
                    expand(index);
                    available[index] = program.methods[index].inlining;
                }
            }
            for (std::size_t i = 0; i < program.methods.size(); ++i) {
                if (available[i] == inline_policy::none) expand(i);
            }
        }

        managed::module lower(const compilation_context& context, std::string_view name, const expansion_options& options) {
            managed::module program{ std::string(name) };
            std::vector<file_layout> files(context.files.size());
            std::map<std::string, std::size_t> functions;
            for (const auto& [name, id] : context.functions) {
                if (!context.function_syntax(id).body()) continue;
                const auto& signature = std::get<function_symbol>(context[id].value);
                for (const auto instance : context.runtime_instances(id)) {
                    auto method_name = context.runtime_name(id, instance);
                    functions.emplace(method_name, program.methods.size());
                    std::ranges::replace(method_name, '.', '$');
                    method body{ std::move(method_name), method_kind::function, host_type(context, signature.return_type) };
                    body.inlining = context.function_syntax(id).inlining;
                    body.file_private = context.function_syntax(id).contracts.file_private || signature.default_inputs.has_value() || body.result != signature.return_type;
                    for (const auto param : context.runtime_parameters(id)) {
                        const auto type = std::get<parameter_symbol>(context[param].value).type;
                        const auto storage = host_type(context, type);
                        body.parameters.push_back(storage);
                        if (storage != type) body.file_private = true;
                    }
                    if (!signature.is_noexcept()) body.parameters.push_back(array_of(integer));
                    program.methods.push_back(std::move(body));
                }
            }

            // Allocate every static field before any initializer can run.
            method startup{ "", method_kind::type_initializer, void_type };
            for (std::size_t i = 0; i < files.size(); ++i) {
                const auto& file = context.files[i];
                const auto& tree = file.syntax.tree;
                for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto* variable = std::get_if<variable_declaration>(&tree[node].value);
                    if (!variable || variable->requires_constant) continue;
                    const auto id = file.symbol_for(node).value();
                    const auto type = std::get<variable_symbol>(context[id].value).type.value();
                    const auto field = program.fields.size();
                    files[i].globals.emplace(id.index, field);
                    program.fields.push_back(host_type(context, type));
                    if (type == string) {
                        if (startup.constants.empty()) startup.constants.emplace_back(std::make_shared<const std::string>());
                        startup.code.push_back({ opcode::constant, string, 0 });
                        startup.code.push_back({ opcode::store_static, string, field });
                        startup.max_stack = 1;
                    }
                }
                if (const auto* graph = function_body(file).initializer()) {
                    files[i].initializer = program.methods.size();
                    method init{ "$init" + std::to_string(i), method_kind::file_initializer, void_type };
                    lowering(context, file, files[i], functions, init, options.target).emit(*graph);
                    program.methods.push_back(std::move(init));
                }
            }
            for (const auto& [name, id] : context.functions) {
                if (!context.function_syntax(id).body()) continue;
                const auto& signature = std::get<function_symbol>(context[id].value);
                for (const auto instance : context.runtime_instances(id)) {
                    const auto index = functions.at(context.runtime_name(id, instance));
                    const auto body = context.runtime_body(id, instance);
                    lowering(context, body, files[id.file_index], functions, program.methods[index], options.target).emit(*body.flow_for(signature.declaration), context.runtime_parameters(id));
                }
            }
            for (const auto& file : files) {
                if (file.initializer) startup.code.push_back({ opcode::call, void_type, *file.initializer });
            }
            if (!startup.code.empty()) {
                startup.code.push_back({ opcode::ret });
                program.methods.push_back(std::move(startup));
            }
            expand_calls(program, context, functions, options);
            return program;
        }
    } // namespace

    std::u16string utf16(std::string_view value) {
        std::u16string result;
        auto cursor = value.begin();
        while (cursor != value.end()) {
            using namespace boost::nowide::utf;
            const auto ch = utf_traits<char>::decode(cursor, value.end());
            if (!is_valid_codepoint(ch)) throw std::range_error("UTF-8");
            utf_traits<char16_t>::encode(ch, std::back_inserter(result));
        }
        return result;
    }
} // namespace mamba::managed

namespace mamba {
    std::string emit_managed(const compilation_context& source, managed_target target, std::string_view name) {
        const auto lowered = detail::lower_closures(source, detail::closure_target::managed);
        const auto& compilation = lowered ? *lowered : source;
        compilation.require_portable_calls();
        compilation.require_portable_storage();
        for (const auto& file : compilation.files) {
            for (const auto& diagnostic : diagnostics_for(file)) {
                if (diagnostic.severity == diagnostic_severity::error) throw std::invalid_argument(file.syntax.language(msg::frontend_errors));
            }
        }
        const auto language = compilation.files.empty() ? language_pack{} : compilation.files.front().syntax.language;
        if (compilation.has_dynamic_imports) throw std::invalid_argument(language(msg::dynamic_import_target));
        if (name.empty() || name.find_first_of(".;[/\\:<>") != std::string_view::npos || name.find('\0') != std::string_view::npos) {
            throw std::invalid_argument(language(msg::managed_name, name));
        }
        try {
            if (target == managed_target::dotnet) {
                managed::utf16(name);
                managed::require_size(name.size() <= 1019);
            }
            managed::expansion_options options{ target };
            for (;;) {
                try {
                    const auto program = managed::lower(compilation, name, options);
                    // Only emitted types need a host representation. Wider
                    // integers can still participate in constant evaluation.
                    auto check_width = [&](type_symbol type) {
                        while (has_array_storage(type)) type = element_type(type);
                        if (is_class_type(type) || is_struct_type(type)) throw std::invalid_argument(language(msg::managed_record));
                        const auto width = integer_width(type);
                        if (width > 64) throw std::invalid_argument(language(msg::managed_integer_width, std::to_string(width)));
                    };
                    for (const auto type : program.fields) check_width(type);
                    for (const auto& method : program.methods) {
                        check_width(method.result);
                        for (const auto type : method.parameters) check_width(type);
                        for (const auto type : method.locals) check_width(type);
                        for (const auto& instruction : method.code) check_width(instruction.type);
                    }
                    return target == managed_target::jvm ? managed::class_file(program) : managed::assembly(program);
                } catch (const managed::method_limit& limit) {
                    if (options.required_only && !limit.caller.empty()) {
                        throw std::runtime_error(language(msg::forceinline_limit, limit.caller));
                    }
                    if (options.required_only || compilation.inline_order.empty()) throw;
                    if (options.limited_callers.insert(limit.index).second) continue;
                    // A required callee may itself contain optional expansions.
                    options.required_only = true;
                } catch (const std::length_error&) {
                    if (options.required_only || compilation.inline_order.empty()) throw;
                    options.required_only = true;
                }
            }
        } catch (const managed::branch_limit& limit) {
            const auto& target = limit.target;
            throw source_error(target.file, target.source->span, language(msg::managed_instruction, target.source->mnemonic, language(msg::managed_branch)));
        } catch (const std::length_error&) {
            throw std::runtime_error(language(msg::managed_limit));
        } catch (const std::range_error&) {
            throw std::runtime_error(language(msg::managed_utf8));
        }
    }
} // namespace mamba
