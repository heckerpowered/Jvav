#include <native_abi.h>
#include <code_analysis/binding/operations.h>
#include <code_generation/managed/module.h>
#include <code_generation/managed/instructions.h>
#include <code_generation/source_error.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/flow/closures.h>
#include <code_analysis/parser/syntax_children.h>
#include <code_generation/managed/binary.h>
#include <messages.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <span>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <boost/nowide/utf/utf.hpp>

namespace mamba::managed {
    namespace {
        using enum type_symbol;
        using enum token_kind;

        constexpr auto address_type = integer_type(32, true);
        constexpr unsigned byte_payload_offset = 8; // Two 32-bit words precede the linear-memory payload.

        // A suspended wide integer occupies one slot holding its Wasm address.
        type_symbol frame_word(type_symbol type) {
            return integer_width(type) > 64 ? address_type : type;
        }

        bool inline_storage(type_symbol type) {
            return is_fixed_array(type) || is_struct_type(type);
        }

        bool indirect_parameter(const parameter_symbol& parameter) {
            return !inline_storage(parameter.type) && (parameter.reference || (parameter.borrow == borrow_kind::mut && !parameter.borrowed_handle()));
        }

        constexpr auto capture_word = integer_type(64);

        // Single-field closures travel as the field itself. Larger environments
        // are private immutable arrays. Sharing the array preserves snapshot
        // semantics because all captured values have already been flattened.
        type_symbol storage_type(const compilation_context& context, type_symbol type, managed_target target) {
            if (target == managed_target::wasm && (is_pointer(type) || type == null_pointer || is_fixed_array(type))) return address_type;
            if (is_array_type(type)) return array_of(storage_type(context, element_type(type), target));
            if (is_optional(type)) return optional_of(storage_type(context, element_type(type), target));
            if (!is_struct_type(type) && !(target == managed_target::wasm && is_class_type(type))) return context.declarations.representation(type);
            const auto& record = context.declarations.native_definition(type);
            // Records travel by address. Closures retain their private packed representation.
            if (!record.closure_environment) return target == managed_target::wasm ? address_type : type;
            return record.fields.size() == 1 ? storage_type(context, record.fields.front().second, target) : array_of(capture_word);
        }

        void check_wasm_type(const compilation_context& context, type_symbol type, std::size_t index, source_span span) {
            auto unsupported = [&] { throw source_error(index, span, context.files[index].syntax.language(msg::wasm_storage)); };
            while (has_array_storage(type)) type = element_type(type);
            if (is_fixed_array(type)) return check_wasm_type(context, fixed_element(type), index, span);
            if (is_pointer(type) || type == null_pointer || is_function_pointer(type)) return;
            if (integer_width(type) > 64 && integer_width(type) % 64 != 0) unsupported();
            if (is_native_type(type)) {
                const auto& record = context.declarations.native_definition(type);
                if (record.closure_environment) return;
                if (record.object || record.incomplete ||
                    record.explicit_copy || record.move == special_member::custom || !record.variants.empty() ||
                    !record.mapped_fields.empty()) unsupported();
                for (std::size_t i = 0; i < record.fields.size(); ++i) {
                    if (record.reference(i)) continue;
                    const auto field = record.fields[i].second;
                    if (!is_class_type(field) && !has_array_storage(field)) check_wasm_type(context, field, index, span);
                }
            } else if (native_memory(type)) unsupported();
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

        // Runtime callback sites are bound after all reachable producers have
        // been lowered. A frame can only resume a body of its own signature.
        struct frame_callbacks {
            type_symbol resume_type = error, copy_type = error;
            std::optional<std::size_t> resume, copy;
            std::vector<std::size_t> continuations, factories;

            std::optional<std::size_t> dispatcher(type_symbol type) const {
                if (type == resume_type) return resume;
                if (type == copy_type) return copy;
                return {};
            }
        };

        struct file_layout {
            indices globals;
            std::optional<std::size_t> initializer;
            vm::local_scopes scopes;
        };

        void append_body(method& caller, const method& callee);

        class lowering {
        public:
            lowering(const compilation_context& context, function_body file, file_layout& layout, const std::map<std::string, std::size_t>& functions, method& body, managed_target target, std::vector<file_layout>& layouts, const frame_callbacks& callbacks) :
                context(context), file(file), globals(layout.globals), scopes(layout.scopes), functions(functions), body(body), target(target), layouts(layouts), callbacks(callbacks) {}

            void emit(const control_flow_graph& graph, std::span<const symbol_id> parameters = {}, bool reference = false) {
                // Slot indices are logical. Only the JVM expands double to two slots.
                returns_reference = reference;
                for (const auto id : parameters) {
                    slots.emplace(id.index, slots.size());
                    if (target == managed_target::wasm && indirect_parameter(std::get<parameter_symbol>(context[id].value))) indirect.insert(id.index);
                }
                if (block_scope || body.parameters.size() > parameters.size()) {
                    output = body.parameters.size() - 1;
                    body.max_stack = 3;
                    emit(opcode::load, status_type, *output);
                    emit(opcode::small_integer, integer, 0);
                    emit(opcode::small_integer, integer, 0);
                    emit(opcode::store_element, integer);
                }
                blocks(graph, {});
                if (!addressed.empty()) materialize_locals();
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
            std::vector<file_layout>& layouts;
            const frame_callbacks& callbacks;
            lowering* block_scope = nullptr;
            std::optional<node_id> block_expression;
            indices slots;
            std::unordered_set<std::size_t> indirect;
            indices cells;
            std::map<std::size_t, type_symbol> addressed;
            bool returns_reference = false;
            struct suspension {
                std::size_t label;
                std::optional<std::size_t> task;
                type_symbol yielded;
            };
            std::vector<suspension> suspensions;
            std::vector<std::pair<std::size_t, type_symbol>> destructible;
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

            struct destination {
                std::optional<std::size_t> slot;
                type_symbol type = void_type;
                bool optional = false;
            };
            struct loop {
                std::size_t exit;
                std::size_t resume;
                std::size_t keep;
                destination result;
            };
            std::unordered_map<std::size_t, loop> loops;
            std::vector<handler> chains;

            type_symbol storage_of(type_symbol type) const {
                return storage_type(context, type, target);
            }

            [[noreturn]] void unsupported(node_id node) const {
                throw source_error(file.source.scope.file_index, file.syntax.tree[node].span, file.syntax.language(msg::wasm_storage));
            }

            void discard_until(std::size_t keep) {
                for (auto i = operands.size(); i > keep; --i) emit(opcode::discard, operands[i - 1]);
            }

            void yield(node_id node, destination result) {
                expression(node, operands.size());
                if (result.slot) {
                    if (result.optional) wrap_optional(result.type, operands.size());
                    emit(opcode::store, result.type, *result.slot);
                } else if (const auto type = file.expression_for(node)->converted_type(); type != void_type) {
                    emit(opcode::discard, type);
                }
            }

            void transfer(node_id node) {
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* raised = std::get_if<throw_statement>(&syntax)) return terminate(throw_terminator{ raised->expression });
                if (std::holds_alternative<return_statement>(syntax)) return terminate(return_terminator{ node });
                const auto& target = loops.at(file.source.loop_targets.at(node.index).index);
                const auto* exit = std::get_if<break_statement>(&syntax);
                if (exit && exit->expression) yield(*exit->expression, target.result);
                discard_until(target.keep);
                emit(opcode::jump, void_type, exit ? target.exit : target.resume);
            }

            void blocks(const control_flow_graph& graph, std::optional<destination> result) {
                for (const auto& block : graph.blocks) {
                    if (!block.reachable) continue;
                    for (const auto node : block.operations) {
                        if (!std::holds_alternative<variable_declaration>(file.syntax.tree[node].value)) continue;
                        const auto id = require_symbol(node);
                        if (globals.contains(id.index) || slots.contains(id.index)) continue;
                        slots.emplace(id.index, body.parameters.size() + body.locals.size());
                        const auto& variable = std::get<variable_symbol>(context[id].value);
                        const auto type = variable.type.value();
                        const bool alias = target == managed_target::wasm && (variable.borrowed_from || variable.borrowed_field);
                        if (alias) indirect.insert(id.index);
                        body.locals.push_back(alias ? address_type : storage_of(type));
                        if (target == managed_target::wasm && is_struct_type(type) && context.class_destructors.contains(type) &&
                            !std::get<variable_declaration>(file.syntax.tree[node].value).explicit_alias)
                            destructible.emplace_back(slots.at(id.index), type);
                    }
                }

                const auto outer = handlers;
                const auto base = body.labels;
                body.labels += graph.blocks.size();
                for (const auto& target : graph.loops) {
                    loops.emplace(target.owner.index, loop{ base + target.exit.index, base + target.resume.index, operands.size(), target.yields ? result.value_or(destination{}) : destination{} });
                }
                emit(opcode::jump, void_type, base + graph.entry.index);
                for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
                    const auto& block = graph.blocks[i];
                    if (!block.reachable || (result && i == graph.fallthrough.index)) continue;
                    handlers.clear();
                    for (const auto& target : block.handlers) handlers.push_back({ target.pattern, base + target.target.index, operands.size() });
                    handlers.insert(handlers.end(), outer.begin(), outer.end());
                    if (body.code.back().op == opcode::jump && body.code.back().index == base + i) body.code.pop_back();
                    emit(opcode::label, void_type, base + i);
                    if (!destructible.empty()) {
                        for (auto it = block.release_on_entry.rbegin(); it != block.release_on_entry.rend(); ++it) {
                            const auto id = file.symbol_for(*it).value();
                            if (slots.contains(id.index)) release_locals(slots.at(id.index));
                        }
                    }
                    for (const auto node : block.operations) statement(node);
                    if (block.yielded) yield(*block.yielded, result.value_or(destination{}));
                    if (std::holds_alternative<unreachable_terminator>(block.terminator)) {
                        if (block.loop_exit) {
                            transfer(*block.loop_exit);
                            continue;
                        }
                        if (!block.operations.empty()) {
                            const auto& last = file.syntax.tree[block.operations.back()].value;
                            if (const auto* sequence = std::get_if<assembly_expression>(&last); sequence && sequence->terminates) continue;
                        }
                    }
                    terminate(block.terminator, base);
                }
                handlers = outer;
                for (const auto& target : graph.loops) loops.erase(target.owner.index);
                if (result) emit(opcode::label, void_type, base + graph.fallthrough.index);
            }

            void control_value(node_id node, const control_expression& control, const bound_expression& value) {
                if (control.kind == control_kind::transfer) return transfer(control.statement);
                destination result{ {}, value.type, value.optional_exit };
                if (value.type != void_type) result.slot = local(value.type);
                if (result.optional) {
                    empty_value(value.type);
                    emit(opcode::store, value.type, *result.slot);
                }
                blocks(*file.flow_for(node), result);
                if (result.slot) emit(opcode::load, result.type, *result.slot);
            }

            std::size_t local(type_symbol type) {
                const auto slot = body.parameters.size() + body.locals.size();
                body.locals.push_back(storage_of(type));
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
                    if (catches_all(file.source, target.pattern)) return emit(opcode::jump, void_type, target.label);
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
                else if (body.result == single) scalar(single, 0.0f);
                else if (body.result == real) scalar(real, 0.0);
                else if (body.result != void_type) emit(opcode::small_integer, body.result, 0);
                release_locals();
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

            void empty_value(type_symbol type) {
                emit(opcode::small_integer, integer, 0);
                emit(opcode::new_array, element_type(type));
            }

            enum class unwrap_mode { known_present, throw_if_empty, skip_chain_if_empty };

            void unwrap_value(type_symbol type, unwrap_mode mode) {
                if (mode != unwrap_mode::known_present) {
                    const auto present = body.labels++;
                    emit(opcode::duplicate, type);
                    emit(opcode::array_length);
                    emit(opcode::if_true, integer, present);
                    emit(opcode::discard, type);
                    if (mode == unwrap_mode::skip_chain_if_empty) {
                        const auto& chain = chains.back();
                        discard_until(chain.keep);
                        emit(opcode::jump, void_type, chain.label);
                    } else {
                        scalar(integer, exception_code(context, empty_optional));
                        propagate();
                    }
                    emit(opcode::label, void_type, present);
                }
                emit(opcode::small_integer, integer, 0);
                emit(opcode::load_element, element_type(type));
            }

            void safe_access(node_id node, type_symbol type, std::size_t depth) {
                const auto skipped = body.labels++;
                const auto done = body.labels++;
                chains.push_back({ {}, skipped, operands.size() });
                expression(node, depth);
                chains.pop_back();
                if (type != void_type && !is_optional(file.expression_for(node)->converted_type())) wrap_optional(type, depth);
                emit(opcode::jump, void_type, done);
                emit(opcode::label, void_type, skipped);
                if (type != void_type) empty_value(type);
                emit(opcode::label, void_type, done);
            }

            void wrap_optional(type_symbol type, std::size_t depth) {
                const auto item = element_type(type);
                const auto value = local(item);
                emit(opcode::store, item, value);
                array_literal(type, 1, depth, [&](std::size_t) { emit(opcode::load, item, value); });
            }

            void emit_try(const try_expression& attempt, type_symbol type, std::size_t depth) {
                const bool optional = attempt.kind == try_kind::optional;
                const bool forced = attempt.kind == try_kind::forced;
                const auto count = optional || forced ? 1 : attempt.handlers.size();
                const auto join = body.labels++;
                std::vector<handler> targets;
                std::vector<std::size_t> first;
                for (std::size_t i = 0; i < count; ++i) {
                    first.push_back(targets.size());
                    const auto label = body.labels++;
                    auto target = [&](auto pattern) { targets.push_back({ pattern, label, operands.size() }); };
                    if (optional || forced) target(std::optional<node_id>{});
                    else attempt.handlers[i].for_each_pattern(target);
                }
                handlers.insert(handlers.begin(), targets.begin(), targets.end());
                expression(attempt.body, depth);
                handlers.erase(handlers.begin(), handlers.begin() + targets.size());
                if (optional && type != void_type) wrap_optional(type, depth);
                emit(opcode::jump, void_type, join);
                for (std::size_t i = 0; i < count; ++i) {
                    emit(opcode::label, void_type, targets[first[i]].label);
                    if (forced) {
                        emit(opcode::trap);
                        continue;
                    }
                    if (optional) {
                        if (type != void_type) empty_value(type);
                    } else {
                        const auto& arm = attempt.handlers[i];
                        if (arm.binding) {
                            const auto id = *file.symbol_for(*arm.binding);
                            slots.emplace(id.index, local(file.expression_for(*arm.pattern)->type));
                            statement(*arm.binding);
                        }
                        if (arm.guard) {
                            const auto saved = local(integer);
                            emit(opcode::load, integer, exception_slot());
                            emit(opcode::store, integer, saved);
                            const auto accepted = body.labels++;
                            expression(*arm.guard, depth);
                            emit(opcode::if_true, boolean, accepted);
                            const auto next = first[i] + 1 + arm.alternatives.size();
                            handlers.insert(handlers.begin(), targets.begin() + next, targets.end());
                            emit(opcode::load, integer, saved);
                            propagate();
                            handlers.erase(handlers.begin(), handlers.begin() + (targets.size() - next));
                            emit(opcode::label, void_type, accepted);
                        }
                        expression(arm.body, depth);
                    }
                    emit(opcode::jump, void_type, join);
                }
                emit(opcode::label, void_type, join);
            }

            void emit(opcode op, type_symbol type = void_type, std::size_t index = 0) {
                body.code.push_back({ op, storage_of(type), index });
            }

            void access_cell(opcode load, std::size_t slot, type_symbol type, bool store) {
                if (!store) {
                    emit(load, address_type, slot);
                    return read_memory(type);
                }
                const auto saved = local(type);
                emit(opcode::store, type, saved);
                emit(load, address_type, slot);
                emit(opcode::load, type, saved);
                write_memory(type);
            }

            void access(symbol_id id, type_symbol type, bool store) {
                if (const auto it = slots.find(id.index); it != slots.end()) {
                    if (indirect.contains(id.index)) return access_cell(opcode::load, it->second, type, store);
                    emit(store ? opcode::store : opcode::load, type, it->second);
                } else {
                    if (target == managed_target::wasm && (id.file_index != file.source.scope.file_index || !globals.contains(id.index)))
                        throw source_error(id.file_index, context[id].name_span, file.syntax.language(msg::wasm_storage));
                    if (target == managed_target::wasm && !inline_storage(type)) return access_cell(opcode::load_static, globals.at(id.index), type, store);
                    emit(store ? opcode::store_static : opcode::load_static, type, globals.at(id.index));
                }
            }

            symbol_id require_symbol(node_id node) const {
                if (const auto id = file.symbol_for(node)) return *id;
                unsupported(node);
            }

            void statement(node_id node) {
                if (const auto* sequence = std::get_if<assembly_expression>(&file.syntax.tree[node].value)) {
                    if (target == managed_target::wasm) throw std::invalid_argument(file.syntax.language(msg::wasm_instruction));
                    return vm::emit_sequence({ target, context, file, node, slots, globals, scopes, functions, body }, *sequence);
                }
                if (const auto* expr = file.expression_for(node); expr && expr->evaluated_void) return;
                if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[node].value)) {
                    const auto id = require_symbol(node);
                    if (indirect.contains(id.index)) {
                        address(var->initializer, operands.size());
                        return emit(opcode::store, address_type, slots.at(id.index));
                    }
                    expression(var->initializer, operands.size(), !var->explicit_alias);
                    access(id, file.expression_for(var->initializer)->converted_type(), true);
                    return;
                }
                expression(node, operands.size());
                const auto type = file.expression_for(node)->converted_type();
                if (type != void_type) emit(opcode::discard, type);
            }

            void terminate(const block_terminator& terminator, std::size_t base = 0) {
                if (const auto* end = std::get_if<unreachable_terminator>(&terminator)) {
                    if (end->trap) return emit(opcode::trap);
                    // A verifier sees a void call that could return. Close its
                    // impossible normal edge without manufacturing a result.
                    const auto stop = body.labels++;
                    emit(opcode::label, void_type, stop);
                    return emit(opcode::jump, void_type, stop);
                }
                if (const auto* raised = std::get_if<throw_terminator>(&terminator)) {
                    expression(raised->expression, operands.size());
                    const auto type = file.expression_for(raised->expression)->type;
                    if (type == exception_type) return propagate();
                    scalar(integer, context.declarations.definition(type).first_exception);
                    emit(opcode::add, integer);
                    return propagate();
                }
                if (const auto* edge = std::get_if<jump>(&terminator)) {
                    emit(opcode::jump, void_type, base + edge->target.index);
                    return;
                }
                if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
                    expression(branch->condition, operands.size());
                    emit(opcode::if_true, boolean, base + branch->if_true.index);
                    emit(opcode::jump, void_type, base + branch->if_false.index);
                    return;
                }
                if (const auto* exit = std::get_if<return_terminator>(&terminator)) {
                    const auto& result = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                    if (result.expression && returns_reference) address(*result.expression, operands.size());
                    else if (result.expression) {
                        expression(*result.expression, operands.size(), true);
                        const auto id = file.symbol_for(*result.expression);
                        if (target == managed_target::wasm && result.completes_construction && id && slots.contains(id->index) && is_struct_type(file.expression_for(*result.expression)->type)) {
                            emit(opcode::null_reference);
                            emit(opcode::store, address_type, slots.at(id->index));
                        }
                    }
                    if (!operands.empty()) {
                        // A nested return abandons the surrounding expression.
                        // Save its value while clearing the caller's operands.
                        if (body.result == void_type) discard_until(0);
                        else {
                            const auto slot = local(body.result);
                            emit(opcode::store, body.result, slot);
                            discard_until(0);
                            emit(opcode::load, body.result, slot);
                        }
                    }
                }
                release_locals();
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
                const auto type = operation.operand_type;
                if (is_optional(type)) {
                    const auto right = local(type), left = local(type);
                    emit(opcode::store, type, right);
                    emit(opcode::store, type, left);
                    const auto empty = body.labels++, done = body.labels++;
                    for (const auto slot : {left, right}) {
                        emit(opcode::load, type, slot);
                        emit(opcode::array_length);
                        emit(opcode::if_false, integer, empty);
                    }
                    for (const auto slot : {left, right}) {
                        emit(opcode::load, type, slot);
                        unwrap_value(type, unwrap_mode::known_present);
                    }
                    binary_operator({operation.operation, context.declarations.representation(element_type(type)), boolean});
                    emit(opcode::jump, void_type, done);
                    emit(opcode::label, void_type, empty);
                    for (const auto slot : {left, right}) {
                        emit(opcode::load, type, slot);
                        emit(opcode::array_length);
                    }
                    emit(binary_operation(operation.operation), integer);
                    emit(opcode::label, void_type, done);
                    return;
                }
                if (is_pointer(operation.operand_type) && (operation.operation == plus || operation.operation == minus)) {
                    const auto bytes = size_of(pointee(operation.operand_type));
                    if (operation.result_type == isize_type) {
                        emit(opcode::subtract, integer);
                        if (integer_width(isize_type) > 32) emit(opcode::widen, integer);
                        emit(opcode::small_integer, isize_type, bytes);
                        return emit(opcode::divide, isize_type);
                    }
                    if (integer_width(operation.shift_count_type) > 32) emit(opcode::narrow);
                    emit(opcode::small_integer, integer, bytes);
                    emit(opcode::multiply, integer);
                    return emit(binary_operation(operation.operation), address_type);
                }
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
                if (target == managed_target::wasm) {
                    const auto bits = integer_width(source);
                    const auto dest = integer_width(operation.result_type);
                    if (bits > 64 && dest <= 64) emit(opcode::narrow, source, dest);
                    if (dest > 64 && dest != bits && (dest != 128 || bits > 64))
                        throw std::invalid_argument(file.syntax.language(msg::managed_integer_width, std::to_string(dest)));
                    if (dest == 128 && bits <= 64) emit(opcode::widen, source, dest);
                    if (bits > 64 || dest > 64) return;
                }
                const bool from_wide = integer_width(source) > 32;
                const bool to_wide = integer_width(operation.result_type) > 32;
                if (from_wide && !to_wide) emit(opcode::narrow);
                if (!from_wide && to_wide) emit(opcode::widen, source);
                if (operation.bit_projection() && operation.result_type == boolean) {
                    emit(opcode::small_integer, integer, 1);
                    emit(opcode::bit_and, integer);
                }
                // The enclosing expression normalizes the result to its exact width.
            }

            void assign_element(const assignment_expression& assignment, const subscript_expression& item, const bound_expression& bound, std::size_t depth) {
                // Evaluate the receiver and index once, including for compound assignments.
                const auto array = file.expression_for(item.array)->converted_type();
                const auto owner = local(array);
                const auto index = local(integer);
                const auto saved = local(bound.type);
                body.max_stack = std::max(body.max_stack, 2 * (depth + 4));
                const auto input = file.expression_for(assignment.value)->converted_type();
                const auto right = local(input);
                if (!assignment.conditional_write) {
                    expression(assignment.value, depth);
                    emit(opcode::store, input, right);
                }
                expression(item.array, depth);
                emit(opcode::store, array, owner);
                expression(item.index, depth);
                emit(opcode::store, integer, index);
                emit(opcode::load, array, owner);
                emit(opcode::load, integer, index);
                const auto live = operands.size();
                operands.insert(operands.end(), { array, integer });
                if (bound.operation) {
                    emit(opcode::load, array, owner);
                    emit(opcode::load, integer, index);
                    emit(opcode::load_element, bound.type);
                    if (assignment.postfix) {
                        emit(opcode::duplicate, bound.type);
                        emit(opcode::store, bound.type, saved);
                    }
                    operands.push_back(bound.type);
                }
                if (assignment.conditional_write) expression(assignment.value, depth + 2 + bound.operation.has_value());
                else emit(opcode::load, input, right);
                operands.resize(live);
                if (bound.operation) {
                    binary_operator(*bound.operation);
                    const auto bits = integer_width(bound.type);
                    if (bits && bits != 32 && bits != 64) emit(opcode::normalize, bound.type);
                }
                if (!assignment.postfix) {
                    emit(opcode::duplicate, bound.type);
                    emit(opcode::store, bound.type, saved);
                }
                emit(opcode::store_element, bound.type);
                emit(opcode::load, bound.type, saved);
            }

            void assign_bits(const assignment_expression& assignment, const bound_expression& bound, const bound_operator& field, std::size_t depth) {
                if (field.operation != open_bracket) throw std::invalid_argument(file.syntax.language(msg::managed_record));
                const auto storage = std::get<unary_expression>(file.syntax.tree[assignment.target].value).operand;
                const auto id = file.symbol_for(storage);
                if (!id || !std::holds_alternative<name_expression>(file.syntax.tree[storage].value))
                    throw std::invalid_argument(file.syntax.language(msg::managed_record));
                const auto word = field.bit_storage;
                const auto result = bound.type;
                const auto width = result == boolean ? 1u : integer_width(result);
                const auto bits = integer_width(word);
                if (bits > 64) throw std::invalid_argument(file.syntax.language(msg::managed_record));
                body.max_stack = std::max(body.max_stack, 2 * (depth + 3));
                const auto saved = local(result);
                const auto input = file.expression_for(assignment.value)->converted_type();
                const auto right = local(input);
                expression(assignment.value, depth);
                if (bound.operation) {
                    emit(opcode::store, input, right);
                    expression(assignment.target, depth);
                    if (assignment.postfix) {
                        emit(opcode::duplicate, result);
                        emit(opcode::store, result, saved);
                    }
                    emit(opcode::load, input, right);
                    binary_operator(*bound.operation);
                    if (width != 32 && width != 64) emit(opcode::normalize, result);
                }
                if (!assignment.postfix) {
                    emit(opcode::duplicate, result);
                    emit(opcode::store, result, saved);
                }
                if (bits > 32 && width <= 32) emit(opcode::widen, integer);
                const auto mask = UINT64_MAX >> (64 - width);
                scalar(word, sized_integer{ word, std::to_string(mask) });
                emit(opcode::bit_and, word);
                if (field.bit_offset) {
                    emit(opcode::small_integer, integer, field.bit_offset);
                    emit(opcode::left_shift, word);
                }
                if (width < bits) {
                    access(*id, word, false);
                    scalar(word, sized_integer{ word, std::to_string(~(mask << field.bit_offset)) });
                    emit(opcode::bit_and, word);
                    emit(opcode::bit_or, word);
                }
                if (bits != 32 && bits != 64) emit(opcode::normalize, word);
                access(*id, word, true);
                emit(opcode::load, result, saved);
            }

            void to_floating(type_symbol from, type_symbol to) {
                if (from == to) return;
                const auto op = to == single ? opcode::to_float : opcode::to_double;
                if (from != integer_type(64, true)) return emit(op, from);

                // JVM long is signed. In the upper half, fold the low bit
                // into the new low bit so halfway cases still round correctly.
                const auto high = body.labels++;
                const auto done = body.labels++;
                emit(opcode::duplicate, from);
                emit(opcode::small_integer, capture_word, 0);
                emit(opcode::less, capture_word);
                emit(opcode::if_true, boolean, high);
                emit(op, capture_word);
                emit(opcode::jump, void_type, done);
                emit(opcode::label, void_type, high);
                const auto input = local(from);
                emit(opcode::store, from, input);
                emit(opcode::load, from, input);
                emit(opcode::small_integer, integer, 1);
                emit(opcode::right_shift, from);
                emit(opcode::load, from, input);
                emit(opcode::small_integer, from, 1);
                emit(opcode::bit_and, from);
                emit(opcode::bit_or, from);
                emit(op, capture_word);
                emit(opcode::duplicate, to);
                emit(opcode::add, to);
                emit(opcode::label, void_type, done);
            }

            void floating_constant(type_symbol type, double value) {
                if (type == single) scalar(type, static_cast<float>(value));
                else scalar(type, value);
            }

            void limit(type_symbol type, std::string_view member) {
                const auto bound = *integer_limit(type, member);
                scalar(type, sized_integer{ type, (bound.negative ? "-" : "") + std::to_string(bound.magnitude) });
            }

            // Only convert values inside the VM instruction's defined range.
            // as? branches to failure, while as saturates and maps NaN to zero.
            void to_integer(type_symbol from, type_symbol to, std::optional<std::size_t> failure) {
                const auto width = integer_width(to);
                if (width > 64) throw std::invalid_argument(file.syntax.language(msg::managed_integer_width, std::to_string(width)));
                const auto input = local(from);
                emit(opcode::store, from, input);
                const auto low = failure ? *failure : body.labels++;
                const auto high = failure ? *failure : body.labels++;
                const auto done = body.labels++;
                const auto upper = std::ldexp(1.0, static_cast<int>(width - !is_unsigned_integer(to)));
                emit(opcode::load, from, input);
                floating_constant(from, is_unsigned_integer(to) ? 0 : -upper);
                emit(opcode::greater_equal, from);
                emit(opcode::if_false, boolean, low);
                emit(opcode::load, from, input);
                floating_constant(from, upper);
                emit(opcode::less, from);
                emit(opcode::if_false, boolean, high);
                const auto truncate = width > 32 ? opcode::truncate_i64 : opcode::truncate_i32;
                if (is_unsigned_integer(to) && (width == 32 || width == 64)) {
                    const auto positive = body.labels++;
                    emit(opcode::load, from, input);
                    floating_constant(from, upper / 2);
                    emit(opcode::less, from);
                    emit(opcode::if_true, boolean, positive);
                    emit(opcode::load, from, input);
                    floating_constant(from, upper / 2);
                    emit(opcode::subtract, from);
                    emit(truncate, from);
                    limit(integer_type(width), "min_value");
                    emit(opcode::bit_or, to);
                    emit(opcode::jump, void_type, done);
                    emit(opcode::label, void_type, positive);
                }
                emit(opcode::load, from, input);
                emit(truncate, from);
                if (!failure) {
                    emit(opcode::jump, void_type, done);
                    emit(opcode::label, void_type, high);
                    limit(to, "max_value");
                    emit(opcode::jump, void_type, done);
                    emit(opcode::label, void_type, low);
                    if (!is_unsigned_integer(to)) {
                        const auto nan = body.labels++;
                        emit(opcode::load, from, input);
                        floating_constant(from, 0);
                        emit(opcode::less, from);
                        emit(opcode::if_false, boolean, nan);
                        limit(to, "min_value");
                        emit(opcode::jump, void_type, done);
                        emit(opcode::label, void_type, nan);
                    }
                    emit(opcode::small_integer, to, 0);
                }
                emit(opcode::label, void_type, done);
            }

            void convert_number(type_symbol from, type_symbol to, std::optional<std::size_t> failure = {}) {
                if (is_floating(to)) return to_floating(from, to);
                if (is_floating(from)) return to_integer(from, to, failure);
                integer_cast({ open_parenthesis, from, to });
                const auto bits = integer_width(to);
                if (failure && bits && bits != 32 && bits != 64) emit(opcode::normalize, to);
            }

            void numeric_cast(const bound_operator& operation, std::size_t depth) {
                const auto from = operation.operand_type == boolean ? integer_type(1, true) : operation.operand_type;
                const auto to = operation.checked ? element_type(operation.result_type) : operation.result_type;
                body.max_stack = std::max(body.max_stack, 2 * depth + 6);
                if (!operation.checked) return convert_number(from, to);

                // An exact conversion must round-trip without saturation or a
                // change of sign. An unordered floating comparison admits NaN.
                const auto failed = body.labels++;
                const auto success = body.labels++;
                const auto done = body.labels++;
                const auto input = local(from);
                const auto output = local(to);
                emit(opcode::store, from, input);
                emit(opcode::load, from, input);
                convert_number(from, to, failed);
                emit(opcode::store, to, output);
                if (is_integer(from) && is_integer(to) && is_unsigned_integer(from) != is_unsigned_integer(to)) {
                    const bool check_result = is_unsigned_integer(from);
                    const auto type = check_result ? to : from;
                    emit(opcode::load, type, check_result ? output : input);
                    emit(opcode::small_integer, type, 0);
                    emit(opcode::less, type);
                    emit(opcode::if_true, boolean, failed);
                }
                if (is_floating(from) && is_floating(to)) {
                    emit(opcode::load, from, input);
                    emit(opcode::load, from, input);
                    emit(opcode::unequal, from);
                    emit(opcode::if_true, boolean, success);
                }
                emit(opcode::load, to, output);
                convert_number(to, from, failed);
                emit(opcode::load, from, input);
                emit(opcode::equal, from);
                emit(opcode::if_false, boolean, failed);
                emit(opcode::label, void_type, success);
                emit(opcode::load, to, output);
                wrap_optional(operation.result_type, depth);
                emit(opcode::jump, void_type, done);
                emit(opcode::label, void_type, failed);
                empty_value(operation.result_type);
                emit(opcode::label, void_type, done);
            }

            // depth counts live values below this expression. Two words per
            // value cover double, duplication and the temporaries used by !/~.
            // The VM has no 65-bit scalar. For a mixed comparison, resolve
            // a negative signed operand first, then compare unsigned words.
            void require_comparison(const runtime_check& test, auto slot) {
                const auto success = body.labels++;
                const auto failed = body.labels++;
                if (test.guard) {
                    const auto [type, index] = slot(contract_operand{test.guard->parameter});
                    emit(opcode::load, type, index);
                    emit(test.guard->when_true ? opcode::if_false : opcode::if_true, boolean, success);
                }
                auto unsigned_word = [&](const contract_operand& term) {
                    if (const auto* n = std::get_if<decimal_bound>(&term)) return !n->negative && n->magnitude > INT64_MAX;
                    const auto type = slot(term).first;
                    return integer_width(type) == 64 && is_unsigned_integer(type);
                };
                const bool left = unsigned_word(test.left);
                const bool right = unsigned_word(test.right);
                const auto word = integer_type(64, left || right);
                auto load = [&](const contract_operand& term) {
                    if (const auto* n = std::get_if<decimal_bound>(&term)) {
                        const auto type = integer_type(64, unsigned_word(term));
                        scalar(type, sized_integer{type, (n->negative ? "-" : "") + std::to_string(n->magnitude)});
                    } else {
                        const auto [type, index] = slot(term);
                        emit(opcode::load, type, index);
                        if (integer_width(type) <= 32) emit(opcode::widen, type);
                    }
                };
                if (left != right) {
                    load(left ? test.right : test.left);
                    emit(opcode::small_integer, integer_type(64), 0);
                    emit(opcode::less, integer_type(64));
                    const auto op = test.operation;
                    const bool pass = op == bang_equals || (left ? op == greater || op == greater_equals : op == less || op == less_equals);
                    emit(opcode::if_true, boolean, pass ? success : failed);
                }
                load(test.left);
                load(test.right);
                emit(binary_operation(test.operation), word);
                emit(opcode::if_true, boolean, success);
                emit(opcode::label, void_type, failed);
                scalar(integer, exception_code(context, test.failure));
                propagate();
                emit(opcode::label, void_type, success);
            }

            void expression(node_id node, std::size_t depth = 0, bool by_value = false) {
                body.max_stack = std::max(body.max_stack, 2 * (depth + 2));
                std::vector<node_id> parents;
                while (std::holds_alternative<std::monostate>(file.expression_for(node)->constant)) {
                    const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
                    if (!binary) break;
                    const auto& operation = file.expression_for(node)->operation;
                    if (operation && operation->presence_test) break;
                    parents.push_back(node);
                    node = binary->left;
                }
                const auto& input = *file.expression_for(node);
                if (input.narrowed_from != error) {
                    auto original = input;
                    original.type = input.narrowed_from;
                    original.narrowed_from = error;
                    original.constant = {};
                    original.conversion = implicit_conversion::identity;
                    value(node, original, depth);
                    unwrap_value(original.type, unwrap_mode::known_present);
                } else value(node, input, depth);
                for (;;) {
                    const auto& current = *file.expression_for(node);
                    for (const auto& test : file.source.checks_for(node)) {
                        if (!test.range()) continue;
                        const auto input = local(current.type);
                        emit(opcode::store, current.type, input);
                        require_comparison(test, [&](const auto&) { return std::pair{current.type, input}; });
                        emit(opcode::load, current.type, input);
                    }
                    // The native ABI passes trivial structures in registers and
                    // needs no transfer annotation. Wasm must copy their slots
                    // at value boundaries too, while preserving references.
                    if (target == managed_target::wasm && (is_fixed_array(current.type) || (is_struct_type(current.type) &&
                        !context.declarations.native_definition(current.type).closure_environment)) &&
                        (current.transfer == value_transfer::copy || (by_value && parents.empty() && current.transfer == value_transfer::none &&
                        (current.category == value_category::lvalue || (current.operation && current.operation->operation == dot))))) {
                        copy_record(current.type);
                    }
                    if (target == managed_target::wasm && is_struct_type(current.type) && context.class_destructors.contains(current.type) &&
                        (current.transfer == value_transfer::move || current.transfer == value_transfer::relocate) &&
                        std::holds_alternative<name_expression>(file.syntax.tree[node].value)) {
                        const auto id = require_symbol(node);
                        if (slots.contains(id.index)) {
                            emit(opcode::null_reference);
                            emit(opcode::store, current.type, slots.at(id.index));
                        }
                    }
                    const auto bits = integer_width(context.declarations.representation(current.type));
                    if (bits && bits != 32 && bits != 64) emit(opcode::normalize, current.type);
                    if (current.conversion == implicit_conversion::optional_wrap) wrap_optional(current.converted_type(), depth);
                    if (current.conversion == implicit_conversion::integer_to_float || current.conversion == implicit_conversion::float_to_double ||
                        current.conversion == implicit_conversion::integer_to_double) to_floating(current.type, current.converted_type());
                    if (current.conversion == implicit_conversion::integer_width_change) {
                        if (target == managed_target::wasm) integer_cast({ open_parenthesis, current.type, current.converted_type() });
                        else if (bits <= 32 && integer_width(current.converted_type()) > 32) emit(opcode::widen, current.type);
                    }
                    if (parents.empty()) return;
                    node = parents.back();
                    parents.pop_back();
                    const auto& binary = std::get<binary_expression>(file.syntax.tree[node].value);
                    if (binary.operation == coalesce) {
                        const auto optional = file.expression_for(binary.left)->type;
                        if (is_pointer(optional)) {
                            const auto present = body.labels++;
                            emit(opcode::duplicate, address_type);
                            emit(opcode::if_true, boolean, present);
                            emit(opcode::discard, address_type);
                            expression(binary.right, depth);
                            emit(opcode::label, void_type, present);
                            continue;
                        }
                        if (file.expression_for(node)->type == void_type) {
                            const auto done = body.labels++;
                            emit(opcode::array_length);
                            emit(opcode::if_true, integer, done);
                            statement(binary.right);
                            emit(opcode::label, void_type, done);
                            continue;
                        }
                        const auto absent = body.labels++;
                        const auto join = body.labels++;
                        emit(opcode::duplicate, optional);
                        emit(opcode::array_length);
                        emit(opcode::if_false, integer, absent);
                        if (file.expression_for(node)->type != optional) {
                            emit(opcode::small_integer, integer, 0);
                            emit(opcode::load_element, element_type(optional));
                        }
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
                        const auto& op = *file.expression_for(node)->operation;
                        const bool mixed = op.operand_type == exception_type && is_enum_type(op.exception_enum);
                        auto encode = [&] {
                            scalar(integer, context.declarations.definition(op.exception_enum).first_exception);
                            emit(opcode::add, integer);
                        };
                        if (mixed && op.enum_on_left) encode();
                        operands.push_back(file.expression_for(binary.left)->converted_type());
                        expression(binary.right, depth + 1);
                        operands.pop_back();
                        if (mixed && !op.enum_on_left) encode();
                        if (is_pointer(op.operand_type) && op.operation == plus && !is_pointer(file.expression_for(binary.left)->converted_type())) {
                            const auto pointer = local(address_type), count = local(op.shift_count_type);
                            emit(opcode::store, address_type, pointer);
                            emit(opcode::store, op.shift_count_type, count);
                            emit(opcode::load, address_type, pointer);
                            emit(opcode::load, op.shift_count_type, count);
                        }
                        binary_operator(op);
                    }
                }
            }

            void select_text(std::size_t depth, auto cases) {
                body.max_stack = std::max(body.max_stack, 2 * (depth + 3));
                const auto selector = local(integer);
                const auto done = body.labels++;
                emit(opcode::store, integer, selector);
                cases([&](std::int32_t code, std::string_view text) {
                    const auto next = body.labels++;
                    emit(opcode::load, integer, selector);
                    scalar(integer, code);
                    emit(opcode::equal, integer);
                    emit(opcode::if_false, boolean, next);
                    scalar(string, std::make_shared<const std::string>(text));
                    emit(opcode::jump, void_type, done);
                    emit(opcode::label, void_type, next);
                });
                scalar(string, std::make_shared<const std::string>());
                emit(opcode::label, void_type, done);
            }

            void enum_name_value(type_symbol type, std::size_t depth) {
                const auto& types = context.declarations;
                if (types.is_variant(type)) {
                    emit(opcode::discard, storage_type(context, type, target));
                    return scalar(string, std::make_shared<const std::string>(types.enumerator_name(type, 0)));
                }
                if (types.is_data_enum(type)) read_memory(integer);
                select_text(depth, [&](auto entry) {
                    const auto count = types.enumerator_count(type);
                    for (std::size_t i = 0; i < count; ++i)
                        entry(static_cast<std::int32_t>(i), types.enumerator_name(type, i));
                });
            }

            void exception_text_value(exception_property property, std::size_t depth) {
                if (property == exception_property::code) {
                    emit(opcode::discard, integer);
                    return scalar(usize_type, sized_integer{ usize_type, "0" });
                }
                select_text(depth, [&](auto entry) {
                    for_each_exception(context, [&](exception_value value) {
                        entry(exception_code(context, value), exception_text(context, value, property));
                    });
                });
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
                if (target == managed_target::wasm && std::holds_alternative<static_address>(value)) {
                    const auto pointer = std::get<static_address>(value);
                    if (pointer.file) {
                        const symbol_id id{ *pointer.file, pointer.symbol };
                        if (is_function_pointer(type) && std::holds_alternative<function_symbol>(context[id].value))
                            return emit(opcode::small_integer, address_type, functions.at(context.runtime_name(id, 0)) + 1);
                        if (*pointer.file == file.source.scope.file_index && globals.contains(pointer.symbol))
                            return emit(opcode::load_static, address_type, globals.at(pointer.symbol));
                        throw std::invalid_argument(file.syntax.language(msg::wasm_storage));
                    }
                    return emit(opcode::null_reference);
                }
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
                // Constant evaluation stores folded records and arrays in the
                // same container. Record fields can have different types.
                if (target == managed_target::wasm && (is_native_type(type) || is_fixed_array(type))) {
                    allocate_storage(size_of(type));
                    for (std::size_t i = 0; i < array.elements.size(); ++i) {
                        const auto element = is_fixed_array(type) ? fixed_element(type) : context.declarations.native_definition(type).storage_type(i);
                        emit(opcode::duplicate, address_type);
                        offset(is_fixed_array(type) ? i * size_of(element) : field_offset(type, i));
                        const auto& item = array.elements[i];
                        if (const auto* nested = std::get_if<constant_array>(&item)) constant_array_literal(element, **nested, depth + 2, emitted);
                        else scalar(element, item);
                        write_memory(element);
                    }
                    return;
                }
                array_literal(type, array.elements.size(), depth, [&](std::size_t i) {
                    const auto element = element_type(type);
                    const auto& item = array.elements[i];
                    const auto* nested = std::get_if<constant_array>(&item);
                    if (!nested) return scalar(element, item);
                    if (const auto found = emitted.find(nested->get()); found != emitted.end()) {
                        return emit(opcode::load, element, found->second);
                    }

                    // Reuse a row referenced multiple times by a folded array.
                    constant_array_literal(element, **nested, depth + 3, emitted);
                    const auto slot = local(element);
                    emitted.emplace(nested->get(), slot);
                    emit(opcode::duplicate, element);
                    emit(opcode::store, element, slot);
                });
            }

            // The frontend computes offsets for sizeof, alignof and pointer arithmetic.
            // Class values are handles, so their payload needs a separate layout.
            std::size_t size_of(type_symbol type) const {
                const auto size = context.declarations.value_layout(type).size;
                if (size) return size;
                if (is_fixed_array(type)) return fixed_length(type) * size_of(fixed_element(type));
                if (is_struct_type(type)) return payload_size(type);
                if (type == void_type) return 1;
                return sizeof(void*);
            }

            std::size_t field_offset(type_symbol type, std::size_t index) const {
                const auto layout = context.declarations.layout_of(type);
                if (index < layout.offsets.size()) return layout.offsets[index];
                const auto& record = context.declarations.native_definition(type);
                std::size_t bytes = 0;
                for (std::size_t i = 0; i < index; ++i) bytes += (size_of(record.storage_type(i)) + 7) & ~std::size_t(7);
                return bytes;
            }

            std::size_t payload_size(type_symbol type) const {
                if (is_struct_type(type)) {
                    if (const auto size = context.declarations.layout_of(type).size) return size;
                }
                const auto count = context.declarations.native_definition(type).fields.size();
                return std::max<std::size_t>(1, field_offset(type, count));
            }

            void offset(std::size_t bytes) {
                if (!bytes) return;
                emit(opcode::small_integer, address_type, bytes);
                emit(opcode::add, address_type);
            }

            void allocate_storage(std::size_t bytes) {
                if (bytes > INT32_MAX) throw std::invalid_argument(file.syntax.language(msg::wasm_storage));
                emit(opcode::small_integer, integer, bytes);
                emit(opcode::allocate_bytes);
                offset(byte_payload_offset);
            }

            std::size_t cell_size(type_symbol type) const {
                if (has_array_storage(type) || is_text(type)) return sizeof(void*);
                return size_of(type);
            }

            void read_memory(type_symbol type) {
                if (inline_storage(type)) return;
                emit(opcode::load_memory, type, cell_size(type));
                const auto bits = integer_width(storage_of(type));
                if (bits && bits != 32 && bits != 64) emit(opcode::normalize, storage_of(type));
            }

            void write_memory(type_symbol type) {
                if (inline_storage(type)) return emit(opcode::copy_memory, void_type, size_of(type));
                emit(opcode::store_memory, type, cell_size(type));
            }

            // Only locals whose address escapes the operand stack need a cell.
            // Rewrite earlier uses too, including stores on incoming loop edges.
            void materialize_locals() {
                auto code = std::move(body.code);
                body.code.clear();
                for (const auto& [slot, type] : addressed) {
                    allocate_storage(cell_size(type));
                    emit(opcode::store, address_type, cells.at(slot));
                    if (slot < body.parameters.size()) {
                        emit(opcode::load, address_type, cells.at(slot));
                        emit(opcode::load, type, slot);
                        write_memory(type);
                    }
                }
                for (const auto item : code) {
                    if ((item.op != opcode::load && item.op != opcode::store) || !addressed.contains(item.index)) {
                        body.code.push_back(item);
                        continue;
                    }
                    const auto type = addressed.at(item.index);
                    if (item.op == opcode::store) body.code.push_back(item);
                    emit(opcode::load, address_type, cells.at(item.index));
                    if (item.op == opcode::load) read_memory(type);
                    else {
                        emit(opcode::load, type, item.index);
                        write_memory(type);
                    }
                }
            }

            void require_true() {
                const auto valid = body.labels++;
                emit(opcode::if_true, boolean, valid);
                emit(opcode::trap);
                emit(opcode::label, void_type, valid);
            }

            void index_offset(type_symbol element, type_symbol index) {
                if (integer_width(index) > 32) emit(opcode::checked_address);
                emit(opcode::small_integer, integer, size_of(element));
                emit(opcode::multiply, integer);
                emit(opcode::add, address_type);
            }

            void indexed_address(const subscript_expression& item, type_symbol element, std::size_t depth) {
                const auto array = file.expression_for(item.array)->converted_type();
                const auto index = file.expression_for(item.index)->converted_type();
                expression(item.array, depth);
                const auto source = local(array);
                emit(opcode::store, array, source);
                expression(item.index, depth);
                const auto position = local(index);
                emit(opcode::store, index, position);
                emit(opcode::load, array, source);
                if (is_array_type(array)) {
                    emit(opcode::load, index, position);
                    return emit(opcode::element_address, element);
                }
                if (!is_pointer(array)) {
                    emit(opcode::load, index, position);
                    if (integer_width(index) < integer_width(usize_type)) emit(opcode::widen, index);
                    if (is_fixed_array(array)) emit(opcode::small_integer, usize_type, fixed_length(array));
                    else {
                        emit(opcode::load, array, source);
                        offset(field_offset(array, 1));
                        read_memory(usize_type);
                    }
                    emit(opcode::less, usize_type);
                    require_true();
                    if (!is_fixed_array(array)) read_memory(context.declarations.span_pointer(array));
                }
                emit(opcode::checked_address);
                emit(opcode::load, index, position);
                index_offset(element, index);
            }

            bool reference_field(const bound_operator& op) const {
                return context.declarations.native_definition(is_struct_pointer(op.operand_type) ? pointee(op.operand_type) : op.operand_type).reference(op.field_index);
            }

            void address(node_id node, std::size_t depth) {
                const auto& bound = *file.expression_for(node);
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return address(group->expression, depth);
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) return indexed_address(*item, bound.type, depth);
                if (bound.reference_result && std::holds_alternative<call_expression>(syntax)) return value(node, bound, depth, {}, true);
                const auto* unary = std::get_if<unary_expression>(&syntax);
                if (unary && unary->operation == star) {
                    expression(unary->operand, depth);
                    return emit(opcode::checked_address);
                }
                if (bound.operation && bound.operation->operation == dot) {
                    const auto& field = *bound.operation;
                    if (field.bit_projection()) unsupported(node);
                    if (unary) expression(unary->operand, depth);
                    else if (const auto id = file.symbol_for(node)) access(*id, field.operand_type, false);
                    else unsupported(node);
                    emit(opcode::checked_address);
                    const auto record = is_struct_pointer(field.operand_type) ? pointee(field.operand_type) : field.operand_type;
                    offset(field_offset(record, field.field_index));
                    if (field.storage_path) offset(context.declarations.storage_offset(*field.storage_path));
                    if (reference_field(field) && !bound.initializes_field()) emit(opcode::load_memory, address_type, sizeof(void*));
                    return;
                }
                if (inline_storage(bound.type)) {
                    if (std::holds_alternative<name_expression>(syntax)) return access(require_symbol(node), bound.type, false);
                    return expression(node, depth);
                }
                if (!std::holds_alternative<name_expression>(syntax)) unsupported(node);
                const auto id = require_symbol(node);
                if (globals.contains(id.index)) return emit(opcode::load_static, address_type, globals.at(id.index));
                if (!slots.contains(id.index)) unsupported(node);
                const auto slot = slots.at(id.index);
                if (indirect.contains(id.index)) return emit(opcode::load, address_type, slot);
                if (addressed.emplace(slot, bound.type).second) cells.emplace(slot, local(address_type));
                emit(opcode::load, address_type, cells.at(slot));
            }

            void make_span(const call_expression& call, type_symbol type, std::size_t depth) {
                const auto arg = call.arguments.front();
                const auto input = file.expression_for(arg)->type;
                const auto source = local(input);
                expression(arg, depth);
                emit(opcode::store, input, source);
                const auto pointer = context.declarations.span_pointer(type);
                const auto count = local(usize_type);
                emit(opcode::load, input, source);
                if (is_fixed_array(input)) emit(opcode::small_integer, usize_type, fixed_length(input));
                else {
                    offset(byte_payload_offset);
                    emit(opcode::load, input, source);
                    emit(opcode::array_length);
                    if (integer_width(usize_type) > 32) emit(opcode::widen, address_type);
                }
                emit(opcode::store, usize_type, count);
                const auto data = local(address_type);
                emit(opcode::store, address_type, data);
                allocate_storage(size_of(type));
                emit(opcode::duplicate, address_type);
                emit(opcode::load, address_type, data);
                write_memory(pointer);
                emit(opcode::duplicate, address_type);
                offset(field_offset(type, 1));
                emit(opcode::load, usize_type, count);
                write_memory(usize_type);
            }

            void release_locals(std::optional<std::size_t> only = {}) {
                // Uninitialized local addresses start at zero. Clear a released
                // slot so a later return or exceptional edge cannot drop it again.
                for (auto it = destructible.rbegin(); it != destructible.rend(); ++it) {
                    const auto [slot, type] = *it;
                    if (only && slot != *only) continue;
                    const auto done = body.labels++;
                    emit(opcode::load, type, slot);
                    emit(opcode::if_false, boolean, done);
                    emit(opcode::load, type, slot);
                    destroy(type);
                    emit(opcode::null_reference);
                    emit(opcode::store, type, slot);
                    emit(opcode::label, void_type, done);
                }
            }

            void destroy(type_symbol type) {
                const auto destructor = context.class_destructors.find(type);
                if (!is_struct_type(type) || destructor == context.class_destructors.end()) return emit(opcode::discard);
                emit(opcode::call, void_type, functions.at(context.runtime_name(destructor->second, 0)));
            }

            void copy_record(type_symbol type) {
                const auto original = local(type);
                emit(opcode::store, type, original);
                allocate_storage(size_of(type));
                emit(opcode::duplicate, address_type);
                emit(opcode::load, type, original);
                write_memory(type);
            }

            void allocate_record(type_symbol type) {
                allocate_storage(payload_size(type));
                if (!is_class_type(type)) return;
                // The second header word identifies the concrete class.
                emit(opcode::duplicate, address_type);
                emit(opcode::small_integer, integer, 4);
                emit(opcode::subtract, address_type);
                emit(opcode::small_integer, integer, static_cast<std::size_t>(type));
                write_memory(integer);
            }

            void runtime_cast(const unary_expression& cast, const bound_expression& bound, std::size_t depth) {
                const auto desired = bound.operation->dynamic_target;
                const auto source = local(address_type);
                emit(opcode::store, address_type, source);
                emit(opcode::load, address_type, source);
                emit(opcode::small_integer, integer, 4);
                emit(opcode::subtract, address_type);
                read_memory(integer);
                const auto tag = local(integer);
                emit(opcode::store, integer, tag);
                emit(opcode::small_integer, boolean, 0);
                std::set<type_symbol> matches{ desired };
                for (const auto& [name, candidate] : context.declarations.types)
                    if (is_class_type(candidate) && context.declarations.subtype(candidate, desired)) matches.insert(candidate);
                for (const auto type : matches) {
                    emit(opcode::load, integer, tag);
                    emit(opcode::small_integer, integer, static_cast<std::size_t>(type));
                    emit(opcode::equal, integer);
                    emit(opcode::bit_or, integer);
                }
                if (cast.cast == cast_kind::test) return;
                if (cast.cast == cast_kind::negated_test) return emit(opcode::logical_not, boolean);
                if (cast.cast == cast_kind::checked) {
                    const auto failed = body.labels++, done = body.labels++;
                    emit(opcode::if_false, boolean, failed);
                    emit(opcode::load, address_type, source);
                    wrap_optional(bound.type, depth);
                    emit(opcode::jump, void_type, done);
                    emit(opcode::label, void_type, failed);
                    empty_value(bound.type);
                    return emit(opcode::label, void_type, done);
                }
                require_true();
                emit(opcode::load, address_type, source);
            }

            void construct_record(node_id node, type_symbol type, const call_expression& call, std::size_t depth) {
                const auto& fields = context.declarations.native_definition(type).fields;
                // Primary and custom constructors initialize an empty receiver
                // through subsequent field assignments in the bound body.
                if (call.uninitialized) return allocate_record(type);
                if (fields.size() != call.arguments.size()) unsupported(node);
                std::vector<std::size_t> saved(fields.size());
                for (std::size_t step = 0; step < fields.size(); ++step) {
                    const auto i = call.evaluation_order.empty() ? step : call.evaluation_order.at(step);
                    const auto arg = call.arguments[i];
                    if (const auto copy = file.syntax.tree.copied_argument(arg)) {
                        saved[i] = saved.at(*copy);
                        continue;
                    }
                    if (file.syntax.tree.default_call(call, i)) value(arg, *file.expression_for(arg), depth, saved);
                    else expression(arg, depth);
                    saved[i] = local(fields[i].second);
                    emit(opcode::store, fields[i].second, saved[i]);
                }
                allocate_record(type);
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    emit(opcode::duplicate, address_type);
                    offset(field_offset(type, i));
                    emit(opcode::load, fields[i].second, saved[i]);
                    write_memory(fields[i].second);
                }
            }

            void assign_memory(node_id node, const assignment_expression& assignment, node_id place, const bound_expression& bound, std::size_t depth) {
                const auto& dest = *file.expression_for(place);
                if (assignment.conditional_write) unsupported(node);
                if (dest.initializes_field() && dest.operation && reference_field(*dest.operation)) {
                    const auto ref = local(address_type);
                    address(assignment.value, depth);
                    emit(opcode::store, address_type, ref);
                    address(place, depth);
                    emit(opcode::load, address_type, ref);
                    emit(opcode::store_memory, address_type, sizeof(void*));
                    emit(opcode::load, address_type, ref);
                    return read_memory(dest.type);
                }
                const auto input = file.expression_for(assignment.value)->converted_type();
                expression(assignment.value, depth, true);
                const auto value = local(input);
                emit(opcode::store, input, value);
                address(place, depth);
                const auto owner = local(address_type);
                const auto result = local(bound.type);
                emit(opcode::store, address_type, owner);
                if (bound.operation) {
                    emit(opcode::load, address_type, owner);
                    read_memory(bound.type);
                    if (assignment.postfix) {
                        emit(opcode::duplicate, bound.type);
                        emit(opcode::store, bound.type, result);
                    }
                }
                emit(opcode::load, input, value);
                if (bound.operation) {
                    binary_operator(*bound.operation);
                    const auto bits = integer_width(bound.type);
                    if (bits && bits != 32 && bits != 64) emit(opcode::normalize, bound.type);
                }
                const auto next = assignment.postfix ? local(bound.type) : result;
                emit(opcode::store, bound.type, next);
                emit(opcode::load, address_type, owner);
                emit(opcode::load, bound.type, next);
                write_memory(bound.type);
                emit(opcode::load, bound.type, result);
            }

            void environment(type_symbol storage, std::span<const node_id> args, std::size_t depth) {
                if (args.size() == 1) return expression(args.front(), depth);
                array_literal(storage, args.size(), depth, [&](std::size_t i) {
                    expression(args[i], depth + 3);
                    const auto type = context.declarations.representation(file.expression_for(args[i])->type);
                    if (is_floating(type)) {
                        if (type == single) emit(opcode::to_double, single);
                        emit(opcode::double_to_bits);
                    }
                    else if (integer_width(type) <= 32) emit(opcode::widen, type);
                });
            }

            void captured_field(const bound_operator& field) {
                if (!has_array_storage(storage_of(field.operand_type))) return;
                scalar(integer, static_cast<std::int32_t>(field.field_index));
                emit(opcode::load_element, capture_word);
                const auto type = context.declarations.representation(field.result_type);
                if (is_floating(type)) {
                    emit(opcode::bits_to_double);
                    if (type == single) emit(opcode::to_float, real);
                }
                else if (integer_width(type) <= 32) emit(opcode::narrow);
            }

            // Inline blocks run synchronously. Specialize the ordinary
            // library body at this call site. The block reads the caller's
            // original cells, so a write is visible on the next iteration.
            void iteration_call(node_id node, const call_expression& call, symbol_id id, std::size_t depth) {
                const auto item = call.arguments.front();
                const auto arg = std::get<variable_declaration>(file.syntax.tree[item].value).initializer;
                const auto parameters = context.runtime_parameters(id);
                const auto& signature = std::get<function_symbol>(context[id].value);
                const auto input = std::get<parameter_symbol>(context[parameters.at(0)].value);
                const auto callback = std::get<parameter_symbol>(context[parameters.at(1)].value).type;
                const auto& block = context.declarations.signature(callback);
                const auto code = context.runtime_body(id, file.callee_index(node));
                method nested{ "$iteration", method_kind::function, storage_of(signature.return_type) };
                lowering iteration(context, code, layouts[id.file_index], functions, nested, target, layouts, callbacks);
                lowering scope(context, file, layouts[file.source.scope.file_index], functions, nested, target, layouts, callbacks);
                iteration.block_scope = &scope;
                iteration.block_expression = call.arguments.back();
                if (indirect_parameter(input)) address(arg, depth);
                else expression(arg, depth, !input.by_address());
                nested.parameters.push_back(indirect_parameter(input) ? address_type : storage_of(input.type));
                // Reserve the block's normal parameter position for the
                // current element instead of allocating a callback object.
                nested.parameters.push_back(storage_of(block.parameters.at(0)));
                if (block.parameters.at(0) == single) scalar(single, 0.0f);
                else if (block.parameters.at(0) == real) scalar(real, 0.0);
                else emit(opcode::small_integer, block.parameters.at(0), 0);
                scope.slots.emplace(require_symbol(item).index, 1);
                std::map<std::size_t, node_id> captures;
                std::vector<node_id> pending{ call.arguments.back() };
                while (!pending.empty()) {
                    const auto child = pending.back();
                    pending.pop_back();
                    if (const auto binding = file.symbol_for(child); binding && binding->file_index == file.source.scope.file_index &&
                        slots.contains(binding->index) && std::holds_alternative<name_expression>(file.syntax.tree[child].value))
                        captures.emplace(binding->index, child);
                    detail::visit_children(file.syntax.tree[child].value, [&](node_id part) { pending.push_back(part); });
                }
                for (const auto& [index, child] : captures) {
                    const auto type = file.expression_for(child)->type;
                    scope.slots.emplace(index, nested.parameters.size());
                    if (!inline_storage(type)) scope.indirect.insert(index);
                    address(child, depth);
                    nested.parameters.push_back(address_type);
                }
                if (!scratch) scratch = local(status_type);
                emit(opcode::load, status_type, *scratch);
                scope.output = nested.parameters.size();
                nested.parameters.push_back(status_type);
                iteration.emit(*code.flow_for(signature.declaration), parameters);
                if (scope.scratch) nested.code.insert(nested.code.begin(), {
                    { opcode::small_integer, integer, 1 }, { opcode::new_array, integer }, { opcode::store, status_type, *scope.scratch }
                });
                append_body(body, nested);
                check_status(signature.return_type);
            }

            void suspend_expression(const unary_expression& unary, type_symbol type, std::size_t depth) {
                const bool awaiting = unary.operation == await_expression;
                const auto yielded = unary.operation == yield_value ? storage_of(file.expression_for(unary.operand)->converted_type()) : void_type;
                std::optional<std::size_t> task;
                if (awaiting || yielded != void_type) {
                    expression(unary.operand, depth, true);
                    if (awaiting) {
                        task = local(address_type);
                        emit(opcode::store, address_type, *task);
                    }
                }
                // A resume enters with an empty operand stack. Spill parent
                // expressions as ordinary locals before making a suspension edge.
                std::optional<std::size_t> value;
                if (yielded != void_type) {
                    value = local(yielded);
                    emit(opcode::store, yielded, *value);
                }
                std::vector<std::size_t> saved;
                for (const auto operand : operands) saved.push_back(local(operand));
                for (auto i = saved.size(); i-- > 0;) emit(opcode::store, operands[i], saved[i]);
                if (value) emit(opcode::load, yielded, *value);
                const auto resume = body.labels++;
                suspensions.push_back({ resume, task, yielded });
                emit(opcode::label, void_type, resume);
                for (std::size_t i = 0; i < saved.size(); ++i) emit(opcode::load, operands[i], saved[i]);
                if (!task) return;
                emit(opcode::load, address_type, *task);
                emit(opcode::call, address_type, functions.at(native_abi::async_error));
                emit(opcode::load_memory, integer, 4);
                const auto success = body.labels++;
                emit(opcode::duplicate, integer);
                emit(opcode::if_false, boolean, success);
                propagate();
                emit(opcode::label, void_type, success);
                emit(opcode::discard, integer);
                if (type != void_type) {
                    emit(opcode::load, address_type, *task);
                    emit(opcode::load_memory, frame_word(storage_of(type)), 8);
                }
            }

            void indirect_call_value(node_id node, const call_expression& call, const indirect_call& target, std::size_t depth) {
                const auto& signature = context.declarations.signature(target.type);
                if (target.binding && block_scope && std::holds_alternative<parameter_symbol>(context[*target.binding].value) && std::get<parameter_symbol>(context[*target.binding].value).inline_block) {
                    expression(call.arguments.at(0), depth);
                    emit(opcode::store, signature.parameters.at(0), 1);
                    block_scope->operands = operands;
                    block_scope->expression(*block_expression, depth);
                    if (signature.result == void_type && block_scope->file.expression_for(*block_expression)->converted_type() != void_type)
                        emit(opcode::discard);
                    return;
                }
                if (target.binding) {
                    if (const auto value = file.constant_argument(*target.binding)) scalar(target.type, *value);
                    else access(*target.binding, target.type, false);
                }
                else {
                    expression(call.arguments.front(), depth);
                    if (target.field) {
                        offset(field_offset(file.expression_for(call.arguments.front())->type, *target.field));
                        read_memory(target.type);
                    }
                }
                const auto callee = local(address_type);
                emit(opcode::store, address_type, callee);
                std::vector<std::size_t> args;
                for (const auto arg : std::span(call.arguments).subspan(target.binding ? 0 : 1)) {
                    const auto type = file.expression_for(arg)->converted_type();
                    expression(arg, depth);
                    args.push_back(local(type));
                    emit(opcode::store, type, args.back());
                }
                if (args.size() != signature.parameters.size()) unsupported(node);
                const auto done = body.labels++;
                std::set<std::size_t> emitted;
                for (const auto& unit : context.files) for (const auto& [key, id] : unit.function_addresses) {
                    const auto& fn = std::get<function_symbol>(context[id].value);
                    if (fn.return_type != signature.result || fn.parameters.size() != signature.parameters.size()) continue;
                    bool match = true;
                    for (std::size_t i = 0; i < fn.parameters.size(); ++i)
                        if (std::get<parameter_symbol>(context[fn.parameters[i]].value).type != signature.parameters[i]) match = false;
                    if (!match) continue;
                    const auto index = functions.at(context.runtime_name(id, 0));
                    if (!emitted.insert(index).second) continue;
                    const auto next = body.labels++;
                    emit(opcode::load, address_type, callee);
                    emit(opcode::small_integer, address_type, index + 1);
                    emit(opcode::unequal, address_type);
                    emit(opcode::if_true, boolean, next);
                    for (std::size_t i = 0; i < args.size(); ++i) emit(opcode::load, signature.parameters.at(i), args[i]);
                    if (!fn.is_noexcept()) {
                        if (!scratch) scratch = local(status_type);
                        emit(opcode::load, status_type, *scratch);
                    }
                    emit(opcode::call, signature.result, index);
                    if (!fn.is_noexcept()) check_status(signature.result);
                    emit(opcode::jump, void_type, done);
                    emit(opcode::label, void_type, next);
                }
                // Native runtime resume/copy pointers also name compiler-generated bodies.
                if (const auto dispatcher = callbacks.dispatcher(target.type)) {
                    emit(opcode::load, address_type, callee);
                    emit(opcode::load, address_type, args.front());
                    emit(opcode::call, signature.result, *dispatcher);
                } else emit(opcode::trap);
                emit(opcode::label, void_type, done);
            }

            void value(node_id node, const bound_expression& bound, std::size_t depth, std::span<const std::size_t> inputs = {}, bool as_address = false) {
                const auto storage = storage_of(bound.type);
                if (target == managed_target::wasm && bound.type != null_pointer) {
                    check_wasm_type(context, bound.type, file.source.scope.file_index, file.syntax.tree[node].span);
                    const auto it = file.source.function_addresses.find(node.index);
                    if (it != file.source.function_addresses.end() && is_function_pointer(bound.type))
                        return emit(opcode::small_integer, address_type, functions.at(context.runtime_name(it->second, 0)) + 1);
                }
                if (is_class_type(storage) || is_struct_type(storage) ||
                    (target != managed_target::wasm && bound.operation && is_class_type(bound.operation->operand_type)) ||
                    (target != managed_target::wasm && std::holds_alternative<static_address>(bound.constant)))
                    throw std::invalid_argument(file.syntax.language(msg::managed_record));
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* array = std::get_if<array_expression>(&syntax)) {
                    if (target == managed_target::wasm && is_fixed_array(bound.type)) {
                        allocate_storage(size_of(bound.type));
                        const auto element = fixed_element(bound.type);
                        for (std::size_t i = 0; i < array->elements.size(); ++i) {
                            emit(opcode::duplicate, address_type);
                            offset(i * size_of(element));
                            operands.push_back(address_type);
                            operands.push_back(address_type);
                            expression(array->elements[i], depth + 2);
                            operands.resize(operands.size() - 2);
                            write_memory(element);
                        }
                        return;
                    }
                    return array_literal(bound.type, array->elements.size(), depth, [&](std::size_t i) { expression(array->elements[i], depth + 3); });
                }
                if ((has_array_storage(bound.type) || (target == managed_target::wasm && (is_native_type(bound.type) || is_fixed_array(bound.type)))) && std::holds_alternative<name_expression>(syntax)) {
                    const auto id = require_symbol(node);
                    if (slots.contains(id.index) || globals.contains(id.index)) return access(id, bound.type, false);
                }
                if (const auto* array = std::get_if<constant_array>(&bound.constant)) {
                    array_slots emitted;
                    return constant_array_literal(bound.type, **array, depth, emitted);
                }
                if (target == managed_target::wasm && std::holds_alternative<null_expression>(syntax) && !is_optional(bound.type)) return emit(opcode::null_reference);
                if (!std::holds_alternative<std::monostate>(bound.constant)) return scalar(bound.type, bound.constant);
                if (target == managed_target::wasm && bound.operation && bound.operation->operation == dot) {
                    const auto owner = bound.operation->operand_type;
                    if (is_fixed_array(owner)) {
                        if (const auto* field = std::get_if<unary_expression>(&syntax)) {
                            expression(field->operand, depth);
                            emit(opcode::discard, owner);
                        }
                        return emit(opcode::small_integer, bound.type, fixed_length(owner));
                    }
                    if (is_struct_pointer(owner) || (is_native_type(owner) && !context.declarations.native_definition(owner).closure_environment)) {
                        address(node, depth);
                        return read_memory(bound.type);
                    }
                }
                if (std::holds_alternative<null_expression>(syntax) && is_optional(bound.type)) {
                    empty_value(bound.type);
                } else if (const auto* comparison = std::get_if<binary_expression>(&syntax); comparison && bound.operation && bound.operation->presence_test) {
                    const auto operand = file.expression_for(comparison->left)->type == null_pointer ? comparison->right : comparison->left;
                    expression(operand, depth);
                    emit(opcode::array_length);
                    if (comparison->operation == double_equals) emit(opcode::logical_not, boolean);
                } else if (const auto* control = std::get_if<control_expression>(&syntax)) {
                    control_value(node, *control, bound);
                } else if (std::holds_alternative<caught_value>(syntax)) {
                    emit(opcode::load, integer, exception_slot());
                    if (bound.type == exception_type) return;
                    scalar(integer, context.declarations.definition(bound.type).first_exception);
                    emit(opcode::subtract, integer);
                } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                    emit_match(*selection, depth);
                } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                    emit_try(*attempt, bound.type, depth);
                } else if (std::holds_alternative<name_expression>(syntax)) {
                    access(require_symbol(node), bound.type, false);
                } else if (std::holds_alternative<qualified_name_expression>(syntax)) {
                    access(require_symbol(node), bound.operation->operand_type, false);
                    emit(opcode::array_length);
                } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto array = file.expression_for(item->array)->type;
                    if (target == managed_target::wasm && !is_text(array) && !is_array_type(array)) {
                        indexed_address(*item, bound.type, depth);
                        return read_memory(bound.type);
                    }
                    expression(item->array, depth);
                    operands.push_back(file.expression_for(item->array)->converted_type());
                    expression(item->index, depth + 1);
                    operands.pop_back();
                    if (is_text(file.expression_for(item->array)->type)) emit(opcode::load_text_unit, bound.type);
                    else emit(opcode::load_element, bound.type);
                } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    expression(group->expression, depth);
                } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    if (target == managed_target::wasm && call->instruction == instruction_kind::fastfail) return emit(opcode::trap);
                    if (target == managed_target::wasm) {
                        if (call->instruction == instruction_kind::object_address) {
                            // Ordinary class references already hold the instance address.
                            const auto object = call->arguments.front();
                            if (context.declarations.native_definition(file.expression_for(object)->type).closure_environment) unsupported(node);
                            return expression(object, depth);
                        }
                        if (call->instruction == instruction_kind::assume || call->instruction == instruction_kind::assume_bounds) return;
                        if (call->instruction == instruction_kind::span_array ||
                            call->instruction == instruction_kind::text_as_bytes) return make_span(*call, bound.type, depth);
                    }
                    if (target == managed_target::wasm && call->instruction == instruction_kind::text_construct && call->arguments.size() == 2 &&
                        is_pointer(file.expression_for(call->arguments.front())->type)) {
                        expression(call->arguments.front(), depth);
                        operands.push_back(address_type);
                        expression(call->arguments.back(), depth + 1);
                        operands.pop_back();
                        if (integer_width(file.expression_for(call->arguments.back())->converted_type()) > 32) emit(opcode::checked_address);
                        return emit(opcode::copy_memory, bound.type);
                    }
                    if (text_instruction(call->instruction)) {
                        if (call->instruction == instruction_kind::text_as_bytes || !is_text(file.expression_for(call->arguments.front())->type)) unsupported(node);
                        const auto live = operands.size();
                        for (const auto arg : call->arguments) {
                            expression(arg, depth++);
                            operands.push_back(file.expression_for(arg)->converted_type());
                        }
                        operands.resize(live);
                        if (call->instruction == instruction_kind::text_construct || call->instruction == instruction_kind::text_units) return;
                        if (call->instruction == instruction_kind::text_boundary) return emit(opcode::text_boundary);
                        if (call->instruction == instruction_kind::text_slice) return emit(opcode::text_slice);
                        emit(opcode::array_length);
                        if (call->instruction == instruction_kind::text_empty) emit(opcode::logical_not, boolean);
                        else emit(opcode::widen, integer_type(32, true));
                        return;
                    }
                    if (call->instruction == instruction_kind::array_construct) {
                        const auto length = call->arguments.front();
                        expression(length, depth);
                        const auto type = file.expression_for(length)->converted_type();
                        if (type != integer) {
                            const auto fits = body.labels++;
                            body.max_stack = std::max(body.max_stack, 2 * (depth + 3));
                            emit(opcode::duplicate, type);
                            scalar(type, sized_integer{ type, "2147483647" });
                            emit(opcode::less_equal, type);
                            emit(opcode::if_true, boolean, fits);
                            emit(opcode::trap);
                            emit(opcode::label, void_type, fits);
                            integer_cast({ open_parenthesis, type, integer });
                        }
                        return emit(opcode::new_array, element_type(bound.type));
                    }
                    if (bound.distinct_construction) return expression(call->arguments.front(), depth);
                    if (target == managed_target::wasm && is_native_type(bound.type) && !context.declarations.native_definition(bound.type).closure_environment && !file.symbol_for(node))
                        return construct_record(node, bound.type, *call, depth);
                    if (is_struct_type(bound.type) && storage != bound.type && !file.symbol_for(node)) return environment(storage, call->arguments, depth);
                    if (target == managed_target::wasm && (atomic_instruction(call->instruction) || call->instruction == instruction_kind::exchange_acquire || call->instruction == instruction_kind::store_release)) {
                        using kind = instruction_kind;
                        // Private linear memory has no concurrent agents. Evaluate
                        // the arguments in order before the indivisible update.
                        const auto op = call->instruction == kind::exchange_acquire ? kind::atomic_exchange : call->instruction == kind::store_release ? kind::atomic_store : call->instruction;
                        const auto type = pointee(file.expression_for(call->arguments.front())->type);
                        std::vector<std::size_t> args;
                        for (const auto arg : call->arguments) {
                            const auto input = file.expression_for(arg)->converted_type();
                            expression(arg, depth);
                            args.push_back(local(input));
                            emit(opcode::store, input, args.back());
                        }
                        emit(opcode::load, address_type, args[0]);
                        if (op == kind::atomic_store) {
                            emit(opcode::load, type, args[1]);
                            return write_memory(type);
                        }
                        read_memory(type);
                        if (op == kind::atomic_load) return;
                        const auto prior = local(type);
                        emit(opcode::store, type, prior);
                        const auto done = body.labels++;
                        if (op == kind::atomic_compare_exchange) {
                            emit(opcode::load, type, prior);
                            emit(opcode::load, type, args[1]);
                            emit(opcode::unequal, type);
                            emit(opcode::if_true, boolean, done);
                        }
                        emit(opcode::load, address_type, args[0]);
                        if (op >= kind::atomic_fetch_add) emit(opcode::load, type, prior);
                        emit(opcode::load, type, args[op == kind::atomic_compare_exchange ? 2 : 1]);
                        if (op >= kind::atomic_fetch_add) {
                            constexpr opcode operations[]{ opcode::add, opcode::subtract, opcode::bit_and, opcode::bit_or, opcode::bit_xor };
                            emit(operations[static_cast<int>(op) - static_cast<int>(kind::atomic_fetch_add)], type);
                        }
                        write_memory(type);
                        emit(opcode::label, void_type, done);
                        return emit(opcode::load, type, prior);
                    }
                    if (atomic_instruction(call->instruction)) throw std::invalid_argument(file.syntax.language(msg::managed_record));
                    if (call->instruction == instruction_kind::fence) return thread_fence(call->arguments.front(), depth);
                    if (target == managed_target::wasm && !file.symbol_for(node)) {
                        const auto it = file.source.indirect_calls.find(node.index);
                        if (it == file.source.indirect_calls.end()) unsupported(node);
                        return indirect_call_value(node, *call, it->second, depth);
                    }
                    const auto id = require_symbol(node);
                    if (target == managed_target::wasm && iteration_instruction(call->instruction))
                        return iteration_call(node, *call, id, depth);
                    if (context.is_fence_call(id)) return thread_fence(call->arguments.front(), depth);
                    if (context.function_syntax(id).external() && target != managed_target::wasm) {
                        throw std::invalid_argument(file.syntax.language(msg::managed_external, context[id].name));
                    }
                    const auto& parameters = context.function_syntax(id).parameters;
                    const auto& signature = std::get<function_symbol>(context[id].value);
                    auto by_value = [&](std::size_t i) {
                        return target == managed_target::wasm && !std::get<parameter_symbol>(context[signature.parameters.at(i)].value).by_address();
                    };
                    auto indirect_argument = [&](std::size_t i) {
                        return target == managed_target::wasm && indirect_parameter(std::get<parameter_symbol>(context[signature.parameters.at(i)].value));
                    };
                    const auto live = operands.size();
                    // On a stack machine, reorder only after evaluating all
                    // explicit arguments. Nested calls can use their own locals.
                    std::vector<std::size_t> saved;
                    const auto checks = file.source.checks_for(node);
                    const bool checked = std::ranges::any_of(checks, [](const auto& check) { return !check.range(); });
                    if (!call->evaluation_order.empty() || checked) {
                        saved.resize(call->arguments.size());
                        for (std::size_t step = 0; step < call->arguments.size(); ++step) {
                            const auto i = call->parameter_at(step);
                            if (parameters[i].requires_constant && !checked) continue;
                            const auto arg = call->arguments[i];
                            if (const auto copy = file.syntax.tree.copied_argument(arg)) {
                                saved[i] = saved[*copy];
                                continue;
                            }
                            const auto type = indirect_argument(i) ? address_type : file.expression_for(arg)->converted_type();
                            if (indirect_argument(i)) address(arg, depth);
                            else if (file.syntax.tree.default_call(*call, i)) value(arg, *file.expression_for(arg), depth, saved);
                            else expression(arg, depth, by_value(i));
                            saved[i] = local(type);
                            emit(opcode::store, type, saved[i]);
                        }
                        for (const auto& test : checks) {
                            if (test.range()) continue;
                            require_comparison(test, [&](const contract_operand& term) {
                                const auto i = std::get<std::size_t>(term);
                                return std::pair{file.expression_for(call->arguments[i])->converted_type(), saved[i]};
                            });
                        }
                    }
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        if (parameters[i].requires_constant) continue;
                        const auto type = indirect_argument(i) ? address_type : file.expression_for(call->arguments[i])->converted_type();
                        if (!inputs.empty()) emit(opcode::load, type, inputs[*file.syntax.tree.copied_argument(call->arguments[i])]);
                        else if (saved.empty() && indirect_argument(i)) address(call->arguments[i], depth);
                        else if (saved.empty()) expression(call->arguments[i], depth, by_value(i));
                        else emit(opcode::load, type, saved[i]);
                        operands.push_back(type);
                        ++depth;
                    }
                    if (!saved.empty() || !inputs.empty()) body.max_stack = std::max(body.max_stack, 2 * (depth + 1));
                    operands.resize(live);
                    if (target == managed_target::wasm) {
                        if (signature.allocation == allocation_effect::construct_at) {
                            write_memory(file.expression_for(call->arguments.at(2))->converted_type());
                            return emit(opcode::discard);
                        }
                        if (signature.allocation == allocation_effect::destroy_at) {
                            destroy(pointee(file.expression_for(call->arguments.at(1))->converted_type()));
                            return emit(opcode::discard);
                        }
                        const auto storage = context.function_syntax(id).external() && context.module(id.file_index) == "$std" ?
                            detail::operation(context, id, "managed_storage") : std::string_view{};
                        if (storage == "instance") {
                            if (integer_width(usize_type) > 32) emit(opcode::checked_address);
                            emit(opcode::allocate_bytes);
                            return offset(byte_payload_offset);
                        }
                        if (storage == "string" || storage == "buffer") {
                            const auto result = local(address_type);
                            emit(opcode::store, address_type, result);
                            if (integer_width(usize_type) > 32) emit(opcode::checked_address);
                            emit(opcode::allocate_bytes);
                            const auto text = local(string);
                            emit(opcode::store, string, text);
                            if (storage == "buffer") {
                                emit(opcode::load, address_type, result);
                                emit(opcode::load, string, text);
                                offset(byte_payload_offset);
                                write_memory(pointer_to(byte_type));
                                return emit(opcode::load, string, text);
                            }
                            emit(opcode::load, address_type, result);
                            emit(opcode::load, string, text);
                            write_memory(string);
                            emit(opcode::load, string, text);
                            return offset(byte_payload_offset);
                        }
                    }
                    const bool can_throw = !signature.is_noexcept();
                    if (can_throw) {
                        if (!scratch) scratch = local(status_type);
                        emit(opcode::load, status_type, *scratch);
                    }
                    emit(opcode::call, bound.type, functions.at(context.runtime_name(id, file.callee_index(node))));
                    if (can_throw) check_status(bound.reference_result ? address_type : bound.type);
                    if (target == managed_target::wasm && bound.reference_result && !as_address) read_memory(bound.type);
                } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    auto target = assignment->target;
                    while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[target].value)) target = group->expression;
                    const auto& dest = *file.expression_for(target);
                    const auto& target_op = dest.operation;
                    if (const auto* item = std::get_if<subscript_expression>(&file.syntax.tree[target].value)) {
                        if (this->target == managed_target::wasm && !is_array_type(file.expression_for(item->array)->type))
                            return assign_memory(node, *assignment, target, bound, depth);
                        return assign_element(*assignment, *item, bound, depth);
                    }
                    if (this->target == managed_target::wasm && (dest.reference_result || (target_op && (target_op->operation == star ||
                        (target_op->operation == dot && (is_native_type(target_op->operand_type) || is_struct_pointer(target_op->operand_type)))))))
                        return assign_memory(node, *assignment, target, bound, depth);
                    if (this->target == managed_target::wasm && inline_storage(bound.type) &&
                        !(is_struct_type(bound.type) && context.declarations.native_definition(bound.type).closure_environment))
                        return assign_memory(node, *assignment, target, bound, depth);
                    if (target_op && target_op->bit_projection()) return assign_bits(*assignment, bound, *target_op, depth);
                    const auto id = require_symbol(assignment->target);
                    expression(assignment->value, depth, true);
                    if (bound.operation) {
                        const auto input = file.expression_for(assignment->value)->converted_type();
                        const auto right = local(input);
                        emit(opcode::store, input, right);
                        access(id, bound.type, false);
                        if (assignment->postfix) emit(opcode::duplicate, bound.type);
                        emit(opcode::load, input, right);
                        body.max_stack = std::max(body.max_stack, 2 * (depth + 3));
                        binary_operator(*bound.operation);
                        const auto bits = integer_width(bound.type);
                        if (bits && bits != 32 && bits != 64) emit(opcode::normalize, bound.type);
                    }
                    if (!assignment->postfix) emit(opcode::duplicate, bound.type);
                    access(id, bound.type, true);
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    if (target == managed_target::wasm) {
                        if (unary->operation == await_expression || unary->operation == yield_value || unary->operation == yield_pause)
                            return suspend_expression(*unary, bound.type, depth);
                        if (unary->operation == ampersand) return address(unary->operand, depth);
                        if (unary->operation == star) {
                            address(node, depth);
                            return read_memory(bound.type);
                        }
                        if (unary->operation == open_parenthesis && (is_pointer(bound.type) || is_pointer(bound.operation->operand_type))) {
                            expression(unary->operand, depth);
                            if (integer_width(bound.operation->operand_type) > 32) emit(opcode::checked_address);
                            if (integer_width(bound.type) > 32) emit(opcode::widen, address_type);
                            return;
                        }
                    }
                    if (unary->operation == safe_chain) return safe_access(unary->operand, bound.type, depth);
                    expression(unary->operand, depth);
                    if (bound.operation && bound.operation->operation == enum_member_name)
                        return enum_name_value(bound.operation->operand_type, depth);
                    if (bound.operation && bound.operation->operand_type == exception_type) {
                        if (unary->operation == dot)
                            return exception_text_value(static_cast<exception_property>(bound.operation->field_index), depth);
                        if (unary->operation == open_parenthesis && is_enum_type(bound.operation->exception_enum)) {
                            const auto& type = context.declarations.definition(bound.operation->exception_enum);
                            scalar(integer, type.first_exception);
                            emit(opcode::subtract, integer);
                            scalar(integer, static_cast<std::int32_t>(type.members.size()));
                            emit(opcode::less, integer_type(32, true));
                            if (unary->cast == cast_kind::negated_test) emit(opcode::logical_not, boolean);
                            return;
                        }
                    }
                    if (target == managed_target::wasm && unary->operation == open_parenthesis && bound.operation->dynamic_target != error)
                        return runtime_cast(*unary, bound, depth);
                    switch (unary->operation) {
                        case safe_unwrap:
                            return unwrap_value(bound.operation->operand_type, unwrap_mode::skip_chain_if_empty);
                        case unwrap:
                            return unwrap_value(bound.operation->operand_type, bound.throws_empty ? unwrap_mode::throw_if_empty : unwrap_mode::known_present);
                        case dot:
                            if (is_struct_type(bound.operation->operand_type)) return captured_field(*bound.operation);
                            return emit(opcode::array_length);
                        case open_parenthesis: return numeric_cast(*bound.operation, depth);
                        case open_bracket: return integer_cast(*bound.operation);
                        case plus:  return;
                        case minus: return emit(opcode::negate, bound.type);
                        case bang:  return emit(opcode::logical_not, boolean);
                        case tilde: return emit(opcode::complement, bound.type);
                        default: throw std::logic_error(file.syntax.language(msg::emit_expression));
                    }
                } else {
                    if (target == managed_target::wasm) unsupported(node);
                    throw std::logic_error(file.syntax.language(msg::emit_expression));
                }
            }
        public:
            // The ordinary CFG still handles exceptions, scope cleanup and all
            // expression evaluation. Only suspension edges gain a frame save.
            void resume_body(method& resume, bool manual, bool asynchronous) {
                constexpr std::size_t frame = 0, storage = 1, owner = 2, first = 3;
                resume.parameters = { address_type };
                resume.locals = { address_type, address_type };
                resume.locals.insert(resume.locals.end(), body.parameters.begin(), body.parameters.end());
                resume.locals.insert(resume.locals.end(), body.locals.begin(), body.locals.end());
                resume.constants = std::move(body.constants);
                resume.labels = body.labels;
                auto& code = resume.code;
                auto op = [&](opcode kind, type_symbol t = void_type, std::size_t index = 0) { code.push_back({ kind, t, index }); };
                auto runtime = [&](std::string name, type_symbol t = void_type) { op(opcode::call, t, functions.at(native_abi::prefix + name)); };
                auto load = [&](std::size_t slot) { op(opcode::load, address_type, slot); };
                auto slot_address = [&](std::size_t i) {
                    load(storage);
                    op(opcode::small_integer, integer, (i + 1) * 8);
                    op(opcode::add, address_type);
                };
                const auto count = body.parameters.size() + body.locals.size();
                auto restore = [&](std::size_t n) {
                    for (std::size_t i = 0; i < n; ++i) {
                        const auto t = resume.locals[i + 2];
                        slot_address(i);
                        op(opcode::load_memory, frame_word(t), 8);
                        op(opcode::store, t, first + i);
                    }
                };
                auto save = [&](std::size_t pc) {
                    load(storage);
                    op(opcode::small_integer, integer, pc);
                    op(opcode::store_memory, integer, 4);
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto t = resume.locals[i + 2];
                        slot_address(i);
                        op(opcode::load, t, first + i);
                        op(opcode::store_memory, frame_word(t), 8);
                    }
                };
                const auto finish = resume.labels++;
                const auto initial = resume.labels++;
                const auto cleanup = resume.labels++;
                load(frame);
                runtime("async_storage", address_type);
                op(opcode::store, address_type, storage);
                load(frame);
                runtime("async_output", address_type);
                op(opcode::store, address_type, owner);
                load(storage);
                op(opcode::load_memory, integer, 4);
                op(opcode::if_false, integer, initial);
                restore(count);
                if (manual) {
                    load(owner);
                    runtime("coroutine_closing", integer);
                    op(opcode::if_true, integer, cleanup);
                }
                std::map<std::size_t, std::size_t> points;
                for (std::size_t i = 0; i < suspensions.size(); ++i) {
                    const auto label = suspensions[i].label;
                    points.emplace(label, i);
                    load(storage);
                    op(opcode::load_memory, integer, 4);
                    op(opcode::small_integer, integer, i + 1);
                    op(opcode::equal, integer);
                    op(opcode::if_true, boolean, label);
                }
                op(opcode::trap);
                op(opcode::label, void_type, initial);
                if (manual) {
                    load(owner);
                    runtime("coroutine_closing", integer);
                    op(opcode::if_true, integer, finish);
                }
                restore(body.parameters.size() - 1);
                op(opcode::small_integer, integer, 1);
                op(opcode::new_array, integer);
                op(opcode::store, status_type, first + *output);
                auto store_result = [&](type_symbol type) {
                    if (type == void_type) return;
                    const auto temp = resume.locals.size() + 1;
                    resume.locals.push_back(type);
                    op(opcode::store, type, temp);
                    load(owner);
                    op(opcode::load, type, temp);
                    op(opcode::store_memory, frame_word(type), 8);
                };
                const auto length = body.code.size();
                release_locals();
                for (std::size_t i = 0; i < body.code.size(); ++i) {
                    if (i == length) op(opcode::label, void_type, cleanup);
                    auto item = body.code[i];
                    if (item.op == opcode::ret) {
                        store_result(body.result);
                        op(opcode::jump, void_type, finish);
                        continue;
                    }
                    if (item.op == opcode::label && points.contains(item.index)) {
                        const auto position = points.at(item.index);
                        const auto& point = suspensions[position];
                        if (point.task) {
                            load(frame);
                            load(first + *point.task);
                            runtime("async_wait", integer);
                            op(opcode::if_false, integer, item.index);
                        } else store_result(point.yielded);
                        save(position + 1);
                        if (!point.task && asynchronous) {
                            load(frame);
                            runtime("coroutine_publish");
                        }
                        op(opcode::ret);
                    }
                    if (item.op == opcode::load || item.op == opcode::store) item.index += first;
                    code.push_back(item);
                }
                if (body.code.size() == length) op(opcode::label, void_type, cleanup);
                op(opcode::label, void_type, finish);
                const auto no_status = resume.labels++;
                load(first + *output);
                op(opcode::if_false, integer, no_status);
                load(owner);
                runtime(manual ? "coroutine_error" : "async_error", address_type);
                load(first + *output);
                op(opcode::small_integer, integer, 0);
                op(opcode::load_element, integer);
                op(opcode::store_memory, integer, 4);
                op(opcode::label, void_type, no_status);
                load(frame);
                runtime(manual ? "coroutine_finish" : "async_finish");
                op(opcode::ret);
            }
        };

        // The scheduler stores compiler-generated callbacks as handles in
        // async_frame. Keep the dispatch sets specific to this module.
        void bind_callbacks(method& dispatcher, const std::vector<std::size_t>& targets) {
            for (const auto index : targets) {
                const auto next = dispatcher.labels++;
                dispatcher.code.insert(dispatcher.code.end(), {
                    { opcode::load, address_type, 0 }, { opcode::small_integer, address_type, index + 1 },
                    { opcode::unequal, address_type }, { opcode::if_true, boolean, next },
                    { opcode::load, address_type, 1 }, { opcode::call, dispatcher.result, index },
                    { opcode::ret, dispatcher.result }, { opcode::label, void_type, next }
                });
            }
            dispatcher.code.push_back({ opcode::trap });
        }

        struct wasm_tasks {
            module& program;
            const compilation_context& context;
            const std::map<std::string, std::size_t>& functions;
            frame_callbacks& callbacks;
            static constexpr auto status = array_of(integer);

            std::size_t runtime(std::string name) const {
                const auto it = functions.find(native_abi::prefix + name);
                if (it == functions.end()) throw std::logic_error("Missing task runtime function " + name);
                return it->second;
            }

            void reset_status(method& entry, std::size_t count) const {
                if (entry.parameters.size() > count)
                    entry.code.insert(entry.code.end(), {
                        { opcode::load, status, count }, { opcode::small_integer, integer, 0 },
                        { opcode::small_integer, integer, 0 }, { opcode::store_element, integer }
                    });
            }

            bool builtin(method& entry, const function_symbol& signature, std::size_t count) const {
                const auto& frame = signature.frame;
                if (!frame) return false;
                auto& code = entry.code;
                auto argument = [&](std::size_t i) { code.push_back({ opcode::load, entry.parameters.at(i), i }); };
                const auto target = runtime(std::string(frame.entry));
                auto call = [&] { code.push_back({ opcode::call, program.methods[target].result, target }); };
                reset_status(entry, count);
                if (frame.starts_task()) {
                    for (std::size_t i = 0; i < count; ++i) argument(i);
                    call();
                } else if (frame.takes_pack()) {
                    code.push_back({ opcode::small_integer, integer, count * sizeof(void*) });
                    code.push_back({ opcode::allocate_bytes });
                    code.push_back({ opcode::small_integer, integer, 8 });
                    code.push_back({ opcode::add, address_type });
                    for (std::size_t i = 0; i < count; ++i) {
                        code.push_back({ opcode::duplicate, address_type });
                        code.push_back({ opcode::small_integer, integer, i * sizeof(void*) });
                        code.push_back({ opcode::add, address_type });
                        argument(i);
                        code.push_back({ opcode::store_memory, address_type, sizeof(void*) });
                    }
                    code.push_back({ opcode::small_integer, usize_type, count });
                    call();
                } else {
                    const auto& receiver = std::get<parameter_symbol>(context[signature.parameters.front()].value);
                    argument(0);
                    if (indirect_parameter(receiver)) code.push_back({ opcode::load_memory, address_type, sizeof(void*) });
                    if (frame.reads_value() && entry.result != void_type) code.push_back({ opcode::duplicate, address_type });
                    if (frame.checks_status()) {
                        if (entry.parameters.size() > count) argument(count);
                        else {
                            code.push_back({ opcode::small_integer, integer, 1 });
                            code.push_back({ opcode::new_array, integer });
                        }
                        code.push_back({ opcode::small_integer, integer, 8 });
                        code.push_back({ opcode::add, address_type });
                    }
                    call();
                    if (frame.reads_value() && entry.result != void_type) code.push_back({ opcode::load_memory, frame_word(entry.result), 8 });
                }
                code.push_back({ opcode::ret, entry.result });
                return true;
            }

            void producer(std::size_t index, method& body, lowering& scope, const function_declaration& syntax, std::size_t count, bool generator) {
                const bool manual = syntax.yielding;
                const auto resume = program.methods.size();
                method continuation{ "$resume", method_kind::function, void_type };
                continuation.file_private = true;
                scope.resume_body(continuation, manual, syntax.asynchronous);
                callbacks.continuations.push_back(resume);
                program.methods.push_back(std::move(continuation));
                auto& entry = program.methods[index];
                reset_status(entry, count);
                const auto task = entry.parameters.size();
                const auto frame = task + 1, data = frame + 1;
                entry.locals = { address_type, address_type, address_type };
                auto& code = entry.code;
                code.push_back({ opcode::small_integer, integer, 0 });
                if (manual) code.push_back({ opcode::small_integer, address_type, generator ? resume + 2 : 0 });
                code.push_back({ opcode::call, address_type, runtime(manual ? "coroutine_create" : "async_create") });
                code.push_back({ opcode::store, address_type, task });
                code.insert(code.end(), {
                    { opcode::load, address_type, task }, { opcode::small_integer, address_type, resume + 1 },
                    { opcode::small_integer, usize_type, (1 + body.parameters.size() + body.locals.size()) * 8 },
                    { opcode::small_integer, usize_type, 8 },
                    { opcode::call, address_type, runtime(manual ? "coroutine_start" : "async_start") },
                    { opcode::store, address_type, frame }, { opcode::load, address_type, frame },
                    { opcode::call, address_type, runtime("async_storage") }, { opcode::store, address_type, data },
                    { opcode::load, address_type, data }, { opcode::small_integer, integer, 0 }, { opcode::store_memory, integer, 4 }
                });
                method copy{ "$iterator", method_kind::function, address_type };
                copy.file_private = true;
                copy.parameters = { address_type };
                copy.code = { { opcode::load, address_type, 0 }, { opcode::call, address_type, runtime("async_storage") }, { opcode::store, address_type, 0 } };
                for (std::size_t i = 0; i < count; ++i) {
                    const auto type = entry.parameters[i];
                    code.insert(code.end(), {
                        { opcode::load, address_type, data }, { opcode::small_integer, integer, (i + 1) * 8 },
                        { opcode::add, address_type }, { opcode::load, type, i }, { opcode::store_memory, frame_word(type), 8 }
                    });
                    copy.code.insert(copy.code.end(), {
                        { opcode::load, address_type, 0 }, { opcode::small_integer, integer, (i + 1) * 8 },
                        { opcode::add, address_type }, { opcode::load_memory, frame_word(type), 8 }
                    });
                }
                if (!manual) {
                    code.push_back({ opcode::load, address_type, frame });
                    code.push_back({ opcode::call, void_type, resume });
                }
                code.push_back({ opcode::load, address_type, task });
                code.push_back({ opcode::ret, address_type });
                if (generator) {
                    if (entry.parameters.size() > count) {
                        copy.code.push_back({ opcode::small_integer, integer, 1 });
                        copy.code.push_back({ opcode::new_array, integer });
                    }
                    copy.code.push_back({ opcode::call, address_type, index });
                    copy.code.push_back({ opcode::ret, address_type });
                    callbacks.factories.push_back(resume + 1);
                    program.methods.push_back(std::move(copy));
                }
            }

            void main_entry(std::size_t index, type_symbol type) {
                // The synchronous entry and the browser event loop drive the
                // same root task. Only the host's waiting strategy differs.
                const auto start_index = program.methods.size();
                method start{ "$jvav_start", method_kind::function, address_type };
                if (!program.methods[index].parameters.empty()) {
                    start.code.push_back({ opcode::small_integer, integer, 1 });
                    start.code.push_back({ opcode::new_array, integer });
                }
                start.code.push_back({ opcode::call, address_type, index });
                start.code.push_back({ opcode::ret, address_type });
                program.methods.push_back(std::move(start));

                constexpr auto delay = integer_type(64, true);
                method poll{ "$jvav_poll", method_kind::function, delay };
                poll.parameters = { address_type };
                poll.code = {
                    { opcode::load, address_type, 0 }, { opcode::call, delay, runtime("async_poll") }, { opcode::ret, delay }
                };
                program.methods.push_back(std::move(poll));

                const auto result_index = program.methods.size();
                method result{ "$jvav_result", method_kind::function, type };
                result.parameters = { address_type };
                result.labels = 1;
                result.code = {
                    { opcode::load, address_type, 0 }, { opcode::call, address_type, runtime("async_error") },
                    { opcode::load_memory, integer, 4 }, { opcode::if_false, integer, 0 }, { opcode::trap }, { opcode::label, void_type, 0 }
                };
                if (type != void_type) {
                    result.code.push_back({ opcode::load, address_type, 0 });
                    result.code.push_back({ opcode::load_memory, frame_word(type), 8 });
                }
                result.code.push_back({ opcode::ret, type });
                program.methods.push_back(std::move(result));

                method wrapper{ "main", method_kind::function, type };
                wrapper.locals = { address_type };
                wrapper.code = {
                    { opcode::call, address_type, start_index }, { opcode::store, address_type, 0 },
                    { opcode::load, address_type, 0 }, { opcode::call, void_type, runtime("async_run") },
                    { opcode::load, address_type, 0 }, { opcode::call, type, result_index }, { opcode::ret, type }
                };
                program.methods.push_back(std::move(wrapper));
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

        // A source-level main() can acquire an implicit exception parameter
        // from a library call. Provide its status cell inside the module so
        // JavaScript never has to manufacture a pointer into the arena.
        void export_wasm_entry(module& program, std::size_t index) {
            auto& entry = program.methods[index];
            entry.file_private = true;
            method wrapper{ "main", method_kind::function, entry.result };
            const auto status = array_of(integer);
            wrapper.locals = { status };
            wrapper.labels = 1;
            wrapper.max_stack = 4;
            wrapper.code = {
                { opcode::small_integer, integer, 1 }, { opcode::new_array, integer }, { opcode::store, status, 0 },
                { opcode::load, status, 0 }, { opcode::call, entry.result, index },
                { opcode::load, status, 0 }, { opcode::small_integer, integer, 0 }, { opcode::load_element, integer },
                { opcode::if_false, integer, 0 }, { opcode::trap }, { opcode::label, void_type, 0 }, { opcode::ret, entry.result }
            };
            program.methods.push_back(std::move(wrapper));
        }

        managed::module lower(const compilation_context& context, std::string_view name, const expansion_options& options) {
            managed::module program{ std::string(name) };
            std::vector<file_layout> files(context.files.size());
            std::map<std::string, std::size_t> functions;
            std::vector<std::pair<symbol_id, std::size_t>> origins;
            const bool wasm = options.target == managed_target::wasm;
            for (const auto& [name, id] : context.functions) {
                const bool imported = options.target == managed_target::wasm && context.function_syntax(id).external();
                if (!context.function_syntax(id).body() && !imported) continue;
                const auto& signature = std::get<function_symbol>(context[id].value);
                for (const auto instance : context.runtime_instances(id)) {
                    origins.emplace_back(id, instance);
                    auto method_name = context.runtime_name(id, instance);
                    functions.emplace(method_name, program.methods.size());
                    std::ranges::replace(method_name, '.', '$');
                    method body{ std::move(method_name), method_kind::function, storage_type(context, signature.return_type, options.target) };
                    if (wasm && context.function_syntax(id).result_reference != borrow_kind::none) body.result = address_type;
                    if (imported) {
                        body.kind = method_kind::host_import;
                        body.wasm_instruction = detail::operation(context, id, "wasm_instruction");
                        body.name = context.external_name(id);
                    }
                    body.inlining = context.function_syntax(id).inlining;
                    body.file_private = context.function_syntax(id).contracts.file_private || signature.default_inputs.has_value() || body.result != signature.return_type;
                    if (options.target == managed_target::wasm && context.module(id.file_index) == "$std") body.file_private = true;
                    for (const auto param : context.runtime_parameters(id)) {
                        const auto type = std::get<parameter_symbol>(context[param].value).type;
                        const auto storage = wasm && indirect_parameter(std::get<parameter_symbol>(context[param].value)) ? address_type : storage_type(context, type, options.target);
                        body.parameters.push_back(storage);
                        if (storage != type) body.file_private = true;
                    }
                    if (!signature.is_noexcept()) body.parameters.push_back(array_of(integer));
                    program.methods.push_back(std::move(body));
                }
            }

            frame_callbacks callbacks;
            wasm_tasks tasks{ program, context, functions, callbacks };
            if (wasm && functions.contains(native_abi::async_run)) {
                // Both runtime constructors take the callback as their second
                // argument. Match the complete declared type at indirect calls.
                auto dispatcher = [&](std::string_view constructor, type_symbol& type) -> std::optional<std::size_t> {
                    const auto id = context.find_function(constructor);
                    if (!id || context.module(id->file_index) != "$std") return {};
                    const auto& parameters = std::get<function_symbol>(context[*id].value).parameters;
                    if (parameters.size() < 2) return {};
                    const auto callback = std::get<parameter_symbol>(context[parameters[1]].value).type;
                    if (!is_function_pointer(callback)) return {};
                    const auto& signature = context.declarations.signature(callback);
                    if (signature.parameters.size() != 1 || !is_pointer(signature.parameters.front())) return {};
                    type = callback;
                    const auto result = storage_type(context, signature.result, options.target);
                    method body{ "$dispatch", method_kind::function, result };
                    body.file_private = true;
                    body.parameters = { address_type, address_type };
                    program.methods.push_back(std::move(body));
                    return program.methods.size() - 1;
                };
                callbacks.resume = dispatcher(native_abi::async_start, callbacks.resume_type);
                callbacks.copy = dispatcher(native_abi::coroutine_create, callbacks.copy_type);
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
                    if (wasm && !inline_storage(type)) {
                        // Keep a stable address even when a function assigns a new value.
                        program.fields.push_back(address_type);
                        const auto size = context.declarations.value_layout(type).size;
                        startup.code.push_back({ opcode::small_integer, integer, std::max(size, sizeof(void*)) });
                        startup.code.push_back({ opcode::allocate_bytes });
                        startup.code.push_back({ opcode::small_integer, address_type, 8 });
                        startup.code.push_back({ opcode::add, address_type });
                        startup.code.push_back({ opcode::store_static, address_type, field });
                        if (type == string) {
                            if (startup.constants.empty()) startup.constants.emplace_back(std::make_shared<const std::string>());
                            startup.code.push_back({ opcode::load_static, address_type, field });
                            startup.code.push_back({ opcode::constant, string, 0 });
                            startup.code.push_back({ opcode::store_memory, string, sizeof(void*) });
                        }
                        continue;
                    }
                    program.fields.push_back(storage_type(context, type, options.target));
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
                    lowering(context, file, files[i], functions, init, options.target, files, callbacks).emit(*graph);
                    program.methods.push_back(std::move(init));
                }
            }
            // The same namespace may provide scalar algorithms and native
            // pointer overloads. Walk actual lowered calls, including template
            // instances and initializers, before checking library storage.
            std::vector<bool> scheduled(origins.size());
            std::vector<std::size_t> work;
            auto visit = [&](std::size_t index) {
                if (index >= origins.size() || scheduled.at(index)) return;
                scheduled[index] = true;
                work.push_back(index);
            };
            auto calls = [&](const method& body) {
                for (const auto& item : body.code) if (item.op == opcode::call) visit(item.index);
            };
            for (std::size_t index = 0; index < origins.size(); ++index)
                if (!wasm || (context.module(origins[index].first.file_index) != "$std" &&
                    !std::ranges::any_of(context.function_syntax(origins[index].first).parameters, &parameter::inline_block))) visit(index);
            if (wasm) for (const auto& file : files) if (file.initializer) calls(program.methods[*file.initializer]);
            for (std::size_t next = 0; next < work.size(); ++next) {
                const auto index = work[next];
                const auto [id, instance] = origins[index];
                const auto& syntax = context.function_syntax(id);
                const auto& signature = std::get<function_symbol>(context[id].value);
                const auto parameters = context.runtime_parameters(id);
                if (wasm) {
                    const auto& language = context.files[id.file_index].syntax.language;
                    if (callbacks.resume && tasks.builtin(program.methods[index], signature, parameters.size())) {
                        calls(program.methods[index]);
                        continue;
                    }
                    if (syntax.resumable()) {
                        if (!callbacks.resume) throw source_error(id.file_index, context[id].name_span, language(msg::async_backend));
                        const auto result = context.declarations.body_result(signature.return_type);
                        const auto function = context.runtime_body(id, instance);
                        method code{ "$body", method_kind::function, storage_type(context, result, options.target) };
                        code.parameters = program.methods[index].parameters;
                        code.parameters.resize(parameters.size());
                        code.parameters.push_back(array_of(integer));
                        lowering scope(context, function, files[id.file_index], functions, code, options.target, files, callbacks);
                        scope.emit(*function.flow_for(signature.declaration), parameters);
                        const auto generated = program.methods.size();
                        tasks.producer(index, code, scope, syntax, parameters.size(), context.declarations.generator_element(signature.return_type) != error);
                        calls(program.methods[index]);
                        for (auto i = generated; i < program.methods.size(); ++i) calls(program.methods[i]);
                        if (context.linkage_name(id) == "main" && syntax.asynchronous && parameters.empty() && !syntax.yielding) {
                            const auto start = program.methods.size();
                            tasks.main_entry(index, storage_type(context, result, options.target));
                            for (auto i = start; i < program.methods.size(); ++i) calls(program.methods[i]);
                        }
                        continue;
                    }
                    if (syntax.contracts.constant_time)
                        throw source_error(id.file_index, context[id].name_span, language(msg::wasm_storage));
                    check_wasm_type(context, signature.return_type, id.file_index, context[id].name_span);
                    for (const auto param : parameters) {
                        const auto& p = std::get<parameter_symbol>(context[param].value);
                        check_wasm_type(context, p.type, id.file_index, context[param].name_span);
                    }
                }
                if (wasm && !signature.dispatch_targets.empty() && syntax.modifiers.dispatch()) {
                    auto& dispatcher = program.methods[index];
                    for (const auto& [type, implementation] : signature.dispatch_targets) {
                        if (implementation == id || !is_class_type(type)) continue;
                        const auto next_target = dispatcher.labels++;
                        const auto target = functions.at(context.runtime_name(implementation, 0));
                        dispatcher.code.insert(dispatcher.code.end(), {
                            { opcode::load, address_type, 0 }, { opcode::small_integer, integer, 4 }, { opcode::subtract, address_type },
                            { opcode::load_memory, integer, 4 }, { opcode::small_integer, integer, static_cast<std::size_t>(type) },
                            { opcode::unequal, integer }, { opcode::if_true, boolean, next_target }
                        });
                        const auto& args = program.methods[target].parameters;
                        if (args.size() < dispatcher.parameters.size()) {
                            dispatcher.code.insert(dispatcher.code.end(), {
                                { opcode::load, array_of(integer), dispatcher.parameters.size() - 1 },
                                { opcode::small_integer, integer, 0 }, { opcode::small_integer, integer, 0 }, { opcode::store_element, integer }
                            });
                        }
                        for (std::size_t i = 0; i < args.size(); ++i) dispatcher.code.push_back({ opcode::load, args[i], i });
                        dispatcher.code.push_back({ opcode::call, dispatcher.result, target });
                        dispatcher.code.push_back({ opcode::ret, dispatcher.result });
                        dispatcher.code.push_back({ opcode::label, void_type, next_target });
                    }
                    if (syntax.modifiers.abstract || syntax.dynamic_dispatch) {
                        dispatcher.code.push_back({ opcode::trap });
                        calls(dispatcher);
                        continue;
                    }
                }
                if (!syntax.body()) continue;
                const auto body = context.runtime_body(id, instance);
                lowering(context, body, files[id.file_index], functions, program.methods[index], options.target, files, callbacks).emit(*body.flow_for(signature.declaration), parameters, wasm && syntax.result_reference != borrow_kind::none);
                if (wasm) calls(program.methods[index]);
            }
            if (callbacks.resume) bind_callbacks(program.methods[*callbacks.resume], callbacks.continuations);
            if (callbacks.copy) bind_callbacks(program.methods[*callbacks.copy], callbacks.factories);
            // Keep method indices stable for expansion. An unreachable library
            // declaration needs neither a body nor a host signature.
            for (std::size_t i = 0; i < scheduled.size(); ++i) {
                if (scheduled[i]) continue;
                auto& unused = program.methods[i];
                unused.parameters.clear();
                unused.result = void_type;
                unused.inlining = inline_policy::none;
            }
            for (const auto& file : files) {
                if (file.initializer) startup.code.push_back({ opcode::call, void_type, *file.initializer });
            }
            if (!startup.code.empty()) {
                startup.code.push_back({ opcode::ret });
                program.methods.push_back(std::move(startup));
            }
            if (wasm) {
                for (std::size_t i = 0; i < origins.size(); ++i) {
                    const auto& body = program.methods[i];
                    if (body.name != "main" || body.file_private || body.kind != method_kind::function) continue;
                    if (body.parameters.size() == 1 && !std::get<function_symbol>(context[origins[i].first].value).is_noexcept())
                        export_wasm_entry(program, i);
                    break;
                }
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
        compilation.require_portable_storage(target == managed_target::wasm);
        for (const auto& file : compilation.files) {
            for (const auto& diagnostic : diagnostics_for(file)) {
                if (diagnostic.severity == diagnostic_severity::error) throw std::invalid_argument(file.syntax.language(msg::frontend_errors));
            }
        }
        const auto language = compilation.files.empty() ? language_pack{} : compilation.files.front().syntax.language;
        if (compilation.has_dynamic_imports) throw std::invalid_argument(language(msg::dynamic_import_target));
        if (target != managed_target::wasm && (name.empty() || name.find_first_of(".;[/\\:<>") != std::string_view::npos || name.find('\0') != std::string_view::npos)) {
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
                        if (width > 64 && target != managed_target::wasm) throw std::invalid_argument(language(msg::managed_integer_width, std::to_string(width)));
                    };
                    for (const auto type : program.fields) check_width(type);
                    for (const auto& method : program.methods) {
                        check_width(method.result);
                        for (const auto type : method.parameters) check_width(type);
                        for (const auto type : method.locals) check_width(type);
                        for (const auto& instruction : method.code) check_width(instruction.type);
                    }
                    if (target == managed_target::wasm) return managed::wasm(program);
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
