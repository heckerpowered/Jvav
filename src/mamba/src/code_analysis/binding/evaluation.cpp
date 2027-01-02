#include <code_analysis/binding/allocation.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/assembly.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/semantics.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/flow/lowering.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>
#include <code_analysis/instance_limits.h>

#include "analysis_functions.h"
#include "constant_heap.h"
#include "file_jobs.h"
#include "incremental_analysis.h"

#include <algorithm>
#include <bit>
#include <deque>
#include <map>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace mamba::detail {
    namespace {
        using enum evaluation_policy;
        using frame = std::unordered_map<std::size_t, constant_value>;
        using initializer_map = std::map<std::pair<std::size_t, std::size_t>, constant_value>;

        using failure = constant_failure;

        struct returned_value { constant_value value; };
        struct loop_jump {
            node_id loop;
            bool exits;
            std::optional<constant_value> value;
        };
        struct skipped_chain {};

        struct evaluation_error {
            const compilation_unit_result& file;
            source_span span;
            std::string message;
            std::optional<node_id> custom_assertion{};
        };

        bool known(const constant_value& value) {
            return !std::holds_alternative<std::monostate>(value);
        }

        bool requires_runtime_memory(const bound_expression& bound) {
            auto dynamic = [](type_symbol t) { return native_memory(t) && !is_struct_type(t); };
            return dynamic(bound.type) || (bound.operation && dynamic(bound.operation->operand_type));
        }

        bool valid_source(const compilation_unit_result& file) {
            if (file.syntax.has_errors()) return false;
            return std::ranges::none_of(file.binding_diagnostics, [](const auto& d) { return d.severity == diagnostic_severity::error; });
        }

        // Arrays and inline records can be materialized by the backends.
        // A compiler-owned address or class handle, even inside an optional
        // or a record, must have been consumed before reaching runtime code.
        struct runtime_storage {
            std::unordered_map<const array_value*, bool> cache;

            bool compiler_only(const constant_value& value) {
                if (std::holds_alternative<constant_pointer>(value)) return true;
                const auto* array = std::get_if<constant_array>(&value);
                if (!array) return false;
                if ((*array)->descriptor || (*array)->reflection_sequence || is_class_type((*array)->allocation)) return true;
                if (const auto found = cache.find(array->get()); found != cache.end()) return found->second;
                const bool result = std::ranges::any_of((*array)->elements, [&](const auto& field) { return compiler_only(field); });
                cache.emplace(array->get(), result);
                return result;
            }
        };

        class interpreter {
            const compilation_context& context;
            const std::vector<bool>* valid = nullptr;
            const machine_expansion* expansion = nullptr;
            bool during_binding = false;
            std::optional<symbol_id>* pending_body = nullptr;
            std::vector<evaluation_step>* trace = nullptr;
            std::size_t steps = 100000;
            std::size_t string_bytes = 4 * 1024 * 1024;
            std::size_t heap_bytes = 16 * 1024 * 1024;
            constant_heap storage{heap_bytes};
            constant_heap* heap = &storage;
            initializer_map local_initializers;
            initializer_map& initializers = local_initializers;
            struct index_update {
                const frame* caller;
                node_id getter;
                frame inputs;
                constant_value previous;
            };
            index_update* active_update = nullptr;

            struct inline_invocation {
                const frame& callee;
                const function_body& caller;
                frame& locals;
                node_id item;
                node_id body;
                inline_invocation* previous;
            };
            inline_invocation* inline_block = nullptr;

            void tick(unsigned depth) {
                if (!steps || depth > 256) throw failure::limit;
                --steps;
            }

            constant_value binary(token_kind op, const constant_value& left, const constant_value& right) {
                if (std::holds_alternative<constant_pointer>(left) && std::holds_alternative<constant_pointer>(right)) {
                    const auto a = constant_heap::pointer(left);
                    const auto b = constant_heap::pointer(right);
                    if (op != token_kind::double_equals && op != token_kind::bang_equals) {
                        if (a.storage != b.storage) throw failure::operation;
                        const auto x = sized_integer{isize_type, std::to_string(a.offset)};
                        const auto y = sized_integer{isize_type, std::to_string(b.offset)};
                        return binary(op, x, y);
                    }
                } else if ((op == token_kind::plus || op == token_kind::minus) && std::holds_alternative<constant_pointer>(left)) {
                    return constant_heap::advance(constant_heap::pointer(left), right, op == token_kind::minus);
                } else if (op == token_kind::plus && std::holds_alternative<constant_pointer>(right)) {
                    return constant_heap::advance(constant_heap::pointer(right), left);
                }
                auto result = fold_binary(op, left, right, string_bytes);
                if (!known(result)) {
                    if (std::holds_alternative<constant_string>(left)) throw failure::limit;
                    throw failure::operation;
                }
                return result;
            }

            constant_value field_value(const machine::record_definition& record, std::size_t index, constant_value value) const {
                if (record.field_types.at(index) != type_symbol::register_value) return value;
                // A register parameter carries an encoding. Recover its actual
                // view from the declared array, since several views can share it.
                const auto& field = record.syntax.fields[index];
                const auto id = machine::lookup_register_array(context, record.target, field.type.text);
                if (!id) throw failure::invalid_source;
                const auto& owner = context.files[id->file_index];
                const auto& array = std::get<variable_symbol>(context[*id].value);
                const auto init = std::get<variable_declaration>(owner.syntax.tree[array.declaration].value).initializer;
                const auto* bound = owner.expression_for(init);
                const auto* registers = bound ? std::get_if<constant_array>(&bound->constant) : nullptr;
                if (!registers || !*registers) throw failure::invalid_source;
                const auto* bits = std::get_if<sized_integer>(&value);
                for (const auto& member : (*registers)->elements) {
                    const auto& reg = std::get<register_literal>(member);
                    if (bits ? reg.encoding == bits->low_bits() : member == value) return member;
                }
                throw failure::operation;
            }

            static void check(const runtime_check& test, auto input) {
                // Fold both sides in a common domain wide enough for every
                // unsigned parameter and every negative decimal literal.
                auto integer = [&](const contract_operand& operand) {
                    const auto wide = integer_type(128, false);
                    if (const auto* n = std::get_if<decimal_bound>(&operand))
                        return sized_integer{wide, (n->negative ? "-" : "") + std::to_string(n->magnitude)};
                    const auto& value = input(operand);
                    if (const auto* n = std::get_if<std::int32_t>(&value)) return sized_integer{wide, std::to_string(*n)};
                    if (const auto* n = std::get_if<sized_integer>(&value)) return sized_integer{wide, n->decimal};
                    throw failure::dynamic;
                };
                if (!std::get<bool>(fold_integer(test.operation, integer(test.left), integer(test.right)))) throw test.failure;
            }

            constant_value callback(const function_body& file, const indirect_call& target, const call_expression& call, frame& locals, unsigned depth) {
                if (target.binding && std::get_if<parameter_symbol>(&context[*target.binding].value) &&
                    std::get<parameter_symbol>(context[*target.binding].value).inline_block) {
                    auto* active = inline_block;
                    while (active && &active->callee != &locals) active = active->previous;
                    if (!active || call.arguments.size() != 1) throw failure::dynamic;
                    const auto item = active->caller.symbol_for(active->item);
                    if (!item) throw failure::invalid_source;
                    active->locals.insert_or_assign(item->index, expression(file, call.arguments.front(), locals, depth + 1));
                    return expression(active->caller, active->body, active->locals, depth + 1);
                }
                if (!is_struct_type(target.type)) throw failure::dynamic;
                const auto& record = context.declarations.native_definition(target.type);
                if (!record.closure_environment || record.deferred) throw failure::dynamic;
                const auto& owner = context.files[record.file_index];
                const auto entry = owner.closures.find(record.node_index);
                if (entry == owner.closures.end()) throw failure::dynamic;
                const auto& closure = entry->second;
                const auto& fn = std::get<function_symbol>(context[closure.function].value);
                if (during_binding && !owner.flow_for(fn.declaration)) {
                    if (pending_body && fn.return_type != type_symbol::void_type) *pending_body = closure.function;
                    throw failure::dynamic;
                }
                constant_value environment;
                if (target.binding) {
                    const auto found = locals.find(target.binding->index);
                    if (found == locals.end()) throw failure::dynamic;
                    environment = found->second;
                } else {
                    if (call.arguments.empty()) throw failure::invalid_source;
                    environment = expression(file, call.arguments.front(), locals, depth + 1);
                }
                if (target.field) {
                    const auto* object = std::get_if<constant_array>(&environment);
                    if (!object || *target.field >= (*object)->elements.size()) throw failure::invalid_source;
                    auto field = (*object)->elements[*target.field];
                    environment = std::move(field);
                }
                const auto* captures = std::get_if<constant_array>(&environment);
                const auto inputs = std::span(call.arguments).subspan(target.binding ? 0 : 1);
                if (!captures || (*captures)->elements.size() != closure.captures.size() ||
                    inputs.size() + closure.captures.size() != fn.parameters.size()) throw failure::dynamic;
                frame arguments;
                for (std::size_t i = 0; i < inputs.size(); ++i)
                    arguments.emplace(fn.parameters[i].index, expression(file, inputs[i], locals, depth + 1));
                for (std::size_t i = 0; i < closure.captures.size(); ++i)
                    arguments.emplace(closure.captures[i].parameter.index, (*captures)->elements[i]);
                return execute(owner, fn.declaration, arguments, depth);
            }

            constant_value call(const function_body& file, node_id node, const call_expression& call, frame& locals, unsigned depth, const frame* outer = nullptr, const function_symbol* enclosing = nullptr, constant_value* cursor = nullptr) {
                const auto type = file.expression_for(node)->type;
                if (const auto indirect = file.source.indirect_calls.find(node.index); indirect != file.source.indirect_calls.end())
                    return callback(file, indirect->second, call, locals, depth);
                if (call.instruction == instruction_kind::array_construct) {
                    const auto count = constant_count(expression(file, call.arguments.front(), locals, depth));
                    auto result = heap->allocate(type, count);
                    const auto element = element_type(type);
                    constant_value zero;
                    if (element == type_symbol::boolean) zero = false;
                    else if (element == type_symbol::single) zero = 0.0f;
                    else if (element == type_symbol::real) zero = 0.0;
                    else if (is_integer(element)) zero = resize_integer(std::int32_t{0}, element);
                    else throw failure::dynamic;
                    std::ranges::fill(result->elements, zero);
                    return result;
                }
                if (call.instruction == instruction_kind::span_array) {
                    const auto input = call.arguments.front();
                    if (!is_array_type(file.expression_for(input)->type)) throw failure::dynamic;
                    auto array = expression(file, input, locals, depth);
                    const auto* items = std::get_if<constant_array>(&array);
                    if (!items) throw failure::operation;
                    auto view = std::make_shared<array_value>();
                    const auto count = (*items)->elements.size();
                    view->elements.push_back(count ? constant_value{constant_pointer{*items}} : constant_value{static_address{}});
                    view->elements.emplace_back(sized_integer{usize_type, std::to_string(count)});
                    return view;
                }
                if (call.instruction == instruction_kind::fastfail || call.instruction == instruction_kind::fault_transfer) throw failure::operation;
                if (call.instruction == instruction_kind::system_error || call.instruction == instruction_kind::text_as_bytes)
                    throw failure::dynamic;
                if (text_instruction(call.instruction)) {
                    const auto receiver = call.arguments.front();
                    auto text = expression(file, receiver, locals, depth);
                    constant_value indices[2];
                    for (std::size_t step = 1; step < call.arguments.size(); ++step) {
                        const auto i = call.parameter_at(step);
                        indices[i - 1] = expression(file, call.arguments[i], locals, depth);
                    }
                    auto result = fold_text(call.instruction, file.expression_for(receiver)->type, text, indices[0], indices[1]);
                    if (!known(result)) throw failure::operation;
                    return result;
                }
                if (file.expression_for(node)->distinct_construction)
                    return expression(file, call.arguments.front(), locals, depth);
                if (is_native_type(type) && call.instruction == instruction_kind::none && !file.symbol_for(node)) {
                    const auto& record = context.declarations.native_definition(type);
                    // References in a value record can only designate slots of
                    // this evaluation. Its destructor runs on lexical exit.
                    const bool borrowed = is_struct_type(type) && !record.access.empty() && std::ranges::all_of(record.access, reference_field);
                    if (context.class_destructors.contains(type) && !borrowed && !uses_trivial_storage(context, type)) throw failure::dynamic;
                    if (record.span_pointer != type_symbol::error && call.arguments.size() != 2) throw failure::dynamic;
                    if (!borrowed && context.declarations.contains_reference(type)) throw failure::dynamic;
                    const auto count = call.uninitialized ? record.fields.size() : call.arguments.size();
                    auto result = is_class_type(type) ? heap->allocate(type, count) : std::make_shared<array_value>();
                    if (is_struct_type(type)) result->elements.resize(count);
                    // A constructor starts with an argument-free receiver. Its field
                    // assignments need storage before any initializer runs.
                    if (call.uninitialized) return result;
                    for (std::size_t step = 0; step < call.arguments.size(); ++step) {
                        const auto i = call.parameter_at(step);
                        if (record.reference(i)) result->elements[i] = reference(file, call.arguments[i], locals, depth);
                        else result->elements[i] = expression(file, call.arguments[i], locals, depth);
                    }
                    return result;
                }
                if (is_machine_record(type) && !file.symbol_for(node)) {
                    const auto& record = context.record(type);
                    auto result = std::make_shared<array_value>();
                    result->elements.reserve(call.arguments.size());
                    for (const auto arg : call.arguments) {
                        auto value = expression(file, arg, locals, depth);
                        result->elements.push_back(field_value(record, result->elements.size(), std::move(value)));
                    }
                    return result;
                }
                if (call.instruction == instruction_kind::choose) {
                    if (!expansion) throw failure::dynamic;
                    if (!expansion->choose)
                        throw evaluation_error{ file.source, file.syntax.tree[node].span, file.syntax.language(msg::machine_choice_context) };
                    const auto arg = call.arguments.front();
                    const auto count = std::get<std::int32_t>(expression(file, arg, locals, depth));
                    if (count <= 0)
                        throw evaluation_error{ file.source, file.syntax.tree[arg].span, file.syntax.language(msg::machine_choice_count) };
                    return count == 1 ? std::int32_t{0} : expansion->choose(count);
                }
                if (call.instruction == instruction_kind::supports) {
                    if (!expansion) throw failure::dynamic;
                    const auto arg = call.arguments.front();
                    if (file.expression_for(arg)->type != expansion->cpu_features.type) throw failure::operation;
                    const auto ordinal = std::get<std::int32_t>(expression(file, arg, locals, depth));
                    return expansion->cpu_features.enabled.at(ordinal);
                }
                if (call.instruction == instruction_kind::use_register) {
                    if (!expansion || !std::holds_alternative<instruction_selection>(expansion->stage)) throw failure::dynamic;
                    auto operand = std::get<operand_reference>(expression(file, call.arguments.front(), locals, depth));
                    const auto& request = context[file.symbol_for(call.arguments.back()).value()].name;
                    if (!operand.register_request.empty() && operand.register_request != request) {
                        throw evaluation_error{ file.source, file.syntax.tree[node].span, file.syntax.language(msg::machine_register_choices, request) };
                    }
                    operand.register_request = request;
                    return operand;
                }
                if (call.instruction == instruction_kind::assume) {
                    // A constant evaluation must establish the promised fact.
                    const auto value = expression(file, call.arguments.front(), locals, depth);
                    const auto* condition = std::get_if<bool>(&value);
                    if (!condition || !*condition) throw failure::operation;
                    return {};
                }
                if (call.instruction == instruction_kind::constant_assertion) {
                    const auto answer = expression(file, call.arguments.front(), locals, depth);
                    if (std::get<bool>(answer)) return {};
                    const auto custom = file.source.assertion_messages.find(node.index);
                    if (custom != file.source.assertion_messages.end())
                        throw evaluation_error{ file.source, file.syntax.tree[node].span, *custom->second.text, node };
                    throw evaluation_error{ file.source, file.syntax.tree[node].span, file.syntax.language(msg::constant_assertion) };
                }
                if (call.instruction == instruction_kind::emit) {
                    if (!expansion) throw failure::dynamic;
                    const auto* encoder = std::get_if<machine_encoding>(&expansion->stage);
                    if (!encoder) throw std::invalid_argument(file.syntax.language(msg::machine_selection_emit));
                    const auto value = expression(file, call.arguments.front(), locals, depth);
                    const auto word = resize_integer(value, integer_type(call.word_bits, true));
                    const auto* bits = std::get_if<sized_integer>(&word);
                    if (!bits) throw std::invalid_argument(file.syntax.language(msg::machine_word, std::to_string(call.word_bits)));
                    encoder->emit(call.word_bits, static_cast<unsigned>(bits->low_bits()));
                    return {};
                }
                auto target = file.symbol_for(node);
                if (!target || !std::holds_alternative<function_symbol>(context[*target].value) || context.function_syntax(*target).external()) throw failure::dynamic;
                // A binding probe is read-only and usually visits no other
                // file. Validate just its callees. The evaluation pass needs
                // the earlier snapshot because it emits diagnostics itself.
                if (during_binding && !valid_source(context.files[target->file_index])) throw failure::invalid_source;
                if (valid && !(*valid)[target->file_index]) throw failure::invalid_source;
                const auto& declaration = context.function_syntax(*target);
                if (declaration.modifiers.dispatch() && !call.super_call) throw failure::dynamic;
                if (!declaration.machine_target.empty()) {
                    if (!expansion) throw failure::dynamic;
                    if (!declaration.is_instruction) {
                        const auto& name = context[*target].name;
                        const auto& members = expansion->target.members;
                        target = members.contains(name) ? members.at(name) : members.at(machine::member_key(name, declaration));
                    }
                }
                const auto& function = std::get<function_symbol>(context[*target].value);
                const auto storage_operation = storage_primitive_for(context, *target);
                if (during_binding && storage_operation == storage_primitive::none) {
                    if (!context.files[target->file_index].flow_for(function.declaration)) {
                        if (pending_body) *pending_body = *target;
                        throw failure::dynamic;
                    }
                    if (!declaration.patterns.empty()) throw failure::dynamic;
                }
                if (expansion && !declaration.machine_target.empty()) {
                    const auto* selection = std::get_if<instruction_selection>(&expansion->stage);
                    const bool copy = !declaration.selects_instructions() && context[*target].name == "copy";
                    if (selection && (declaration.is_instruction || copy)) {
                        std::vector<constant_value> operands;
                        for (const auto arg : call.arguments) operands.push_back(expression(file, arg, locals, depth));
                        const auto found = file.source.machine_overloads.find(node.index);
                        if (found == file.source.machine_overloads.end()) selection->record({ &*target, 1 }, operands);
                        else selection->record(found->second, operands);
                        return {};
                    }
                }
                frame arguments;
                if (function.parameters.size() != call.arguments.size()) throw failure::dynamic;
                std::optional<destination> receiver;
                std::size_t mutable_parameter = 0;
                std::unique_ptr<index_update> update;
                if (call.read_modify_write) {
                    update = std::make_unique<index_update>(index_update{&locals, *call.read_modify_write, {}, {}});
                    if (!call.conditional_write) {
                        const auto& calculation = file.syntax.tree[call.arguments.back()].value;
                        const auto* op = std::get_if<binary_expression>(&calculation);
                        const auto* overload = std::get_if<call_expression>(&calculation);
                        if (!op && (!overload || overload->arguments.empty())) throw failure::dynamic;
                        const auto input = op ? op->right : overload->arguments.back();
                        update->inputs.emplace(input.index, expression(file, input, locals, depth));
                    }
                }
                for (std::size_t step = 0; step < call.arguments.size(); ++step) {
                    const auto i = call.parameter_at(step);
                    const auto& param = std::get<parameter_symbol>(context[function.parameters[i]].value);
                    const auto& tree = file.syntax.tree;
                    if (param.inline_block) {
                        if (!iteration_instruction(call.instruction)) throw failure::dynamic;
                        continue;
                    }
                    const auto arg = iteration_instruction(call.instruction) ?
                        std::get<variable_declaration>(tree[call.arguments.front()].value).initializer : call.arguments[i];
                    if (cursor && i == 0) {
                        if (!declaration.has_receiver() || param.reference) throw failure::dynamic;
                        arguments.emplace(function.parameters.front().index, *cursor);
                        continue;
                    }
                    if (param.reference && param.borrow == borrow_kind::mut) {
                        arguments.emplace(function.parameters[i].index, reference(file, arg, locals, depth));
                        continue;
                    }
                    // A mut cursor advances a place, possibly a nested cursor
                    // field. Resolve it once, then write back after the call.
                    if (is_struct_type(param.type) && param.borrow == borrow_kind::mut) {
                        if (receiver || call.checked_conversion || update) throw failure::dynamic;
                        // A borrowed local can also be passed as a regular
                        // argument. Do not copy back through aliased heap paths.
                        const bool self = i == 0 && declaration.has_receiver();
                        if (!self && !std::holds_alternative<name_expression>(tree[arg].value)) throw failure::dynamic;
                        // Unmarked methods initially require write access until access
                        // inference runs. A temporary has no caller slot.
                        if (!storage_qualifiers(context, file.source, tree.nodes, arg)) {
                            if (!self || (declaration.receiver_access == borrow_kind::mut && file.expression_for(arg)->category != value_category::prvalue)) throw failure::frozen;
                            arguments.emplace(function.parameters[i].index, expression(file, arg, locals, depth));
                            continue;
                        }
                        receiver = locate(file, arg, locals, depth);
                        if (!self && (!receiver->local || !receiver->fields.empty())) throw failure::dynamic;
                        mutable_parameter = i;
                        arguments.emplace(function.parameters[i].index, writable(*receiver, locals));
                        continue;
                    }
                    constant_value value;
                    if (update && i + 1 == call.arguments.size()) {
                        // The getter shares the setter's receiver and indices.
                        const auto* getter = std::get_if<call_expression>(&tree[update->getter].value);
                        if (!getter || getter->arguments.size() != i) throw failure::dynamic;
                        for (std::size_t j = 0; j < i; ++j)
                            update->inputs.emplace(getter->arguments[j].index, arguments.at(function.parameters[j].index));
                        struct restore_update {
                            index_update*& current;
                            index_update* previous;
                            ~restore_update() { current = previous; }
                        } restore{active_update, std::exchange(active_update, update.get())};
                        value = expression(file, arg, locals, depth);
                    } else if (const auto copy = tree.copied_argument(arg)) {
                        if (outer) value = outer->at(enclosing->parameters[*copy].index);
                        else if (!function.default_inputs) value = arguments.at(function.parameters[*copy].index);
                        else {
                            // A required constant default can be requested by
                            // itself, before a runtime argument frame exists.
                            const auto source = tree.argument_source(arg);
                            value = file.expression_for(source)->converted_constant();
                            if (!known(value)) throw failure::dynamic;
                        }
                    } else if (const auto* evaluate = tree.default_call(call, i)) {
                        value = this->call(file, arg, *evaluate, locals, depth + 1, &arguments, &function);
                    } else value = expression(file, arg, locals, depth);
                    arguments.emplace(function.parameters[i].index, std::move(value));
                }
                for (const auto& test : file.source.checks_for(node)) {
                    if (test.range()) continue;
                    auto argument = [&](std::size_t index) -> const constant_value& { return arguments.at(function.parameters[index].index); };
                    if (test.guard && std::get<bool>(argument(test.guard->parameter)) != test.guard->when_true) continue;
                    check(test, [&](const contract_operand& term) -> const constant_value& { return argument(std::get<std::size_t>(term)); });
                }
                if (storage_operation != storage_primitive::none) {
                    auto argument = [&](std::size_t index) -> const constant_value& { return arguments.at(function.parameters.at(index).index); };
                    return heap->storage_call(context, function, storage_operation, argument, steps);
                }
                if (declaration.is_instruction) std::get<machine_encoding>(expansion->stage).instruction(*target);
                const auto& owner = context.files[target->file_index];
                if (call.checked_conversion) {
                    if (declaration.result_reference != borrow_kind::none && context.declarations.indirect_result(function.return_type))
                        throw failure::dynamic;
                    auto result = std::make_shared<array_value>();
                    try {
                        result->elements.push_back(execute(owner, function.declaration, arguments, depth));
                    } catch (exception_value) {
                        // Only the conversion body is covered by as?.
                    }
                    return result;
                }
                auto invoke = [&]() {
                    if (!iteration_instruction(call.instruction)) return execute(owner, function.declaration, arguments, depth);
                    inline_invocation block{arguments, file, locals, call.arguments.front(), call.arguments.back(), inline_block};
                    struct restore_block {
                        inline_invocation*& active;
                        inline_invocation* previous;
                        ~restore_block() { active = previous; }
                    } restore{inline_block, inline_block};
                    inline_block = &block;
                    return execute(owner, function.declaration, arguments, depth);
                };
                constant_value answer;
                try {
                    answer = invoke();
                } catch (exception_value) {
                    if (receiver) writable(*receiver, locals) = arguments.at(function.parameters[mutable_parameter].index);
                    throw;
                }
                if (receiver) writable(*receiver, locals) = arguments.at(function.parameters[mutable_parameter].index);
                if (cursor) *cursor = arguments.at(function.parameters.front().index);
                if (update && function.return_type == type_symbol::void_type && type != type_symbol::void_type)
                    return call.postfix ? update->previous : arguments.at(function.parameters.back().index);
                if (!known(answer) && function.return_type != type_symbol::void_type) throw failure::operation;
                if (trace && trace->size() < 128 && known(answer)) trace->push_back({ *target, answer });
                return answer;
            }

            constant_value unary(const bound_operator& op, const constant_value& receiver) const {
                if (op.operation == token_kind::dot && is_struct_pointer(op.operand_type)) {
                    auto field = op;
                    field.operand_type = pointee(op.operand_type);
                    return fold_unary(field, constant_heap::read(constant_heap::pointer(receiver)));
                }
                if (!op.property) return fold_unary(op, receiver, context.declarations);
                if (!expansion) throw failure::dynamic;
                const auto* selection = std::get_if<instruction_selection>(&expansion->stage);
                if (!selection) throw failure::operation;
                return selection->inspect(std::get<operand_reference>(receiver), *op.property);
            }

            exception_value thrown_value(type_symbol type, const constant_value& payload) const {
                const auto value = std::get<std::int32_t>(payload);
                if (type != type_symbol::exception_type) return { type, value };
                const auto decoded = decode_exception(context, value);
                if (!decoded) throw failure::operation;
                return *decoded;
            }

            std::int32_t code(exception_value exception) const {
                return exception_code(context, exception);
            }

            constant_value attempt_value(const function_body& file, const try_expression& attempt, type_symbol type, frame& locals, unsigned depth) {
                try {
                    auto value = expression(file, attempt.body, locals, depth);
                    if (attempt.kind != try_kind::optional || type == type_symbol::void_type) return value;
                    auto one = std::make_shared<array_value>();
                    one->elements.push_back(std::move(value));
                    return one;
                } catch (exception_value raised) {
                    if (attempt.kind == try_kind::forced) throw failure::operation;
                    if (attempt.kind == try_kind::optional) {
                        if (type == type_symbol::void_type) return {};
                        return std::make_shared<array_value>();
                    }
                    for (const auto& handler : attempt.handlers) {
                        bool matches = false;
                        handler.for_each_pattern([&](auto pattern) { matches |= exception_pattern(context, file.source, pattern).contains(code(raised)); });
                        if (!matches) continue;
                        if (handler.binding) locals[file.symbol_for(*handler.binding)->index] =
                            file.expression_for(*handler.pattern)->type == type_symbol::exception_type ? code(raised) : raised.ordinal;
                        if (handler.guard && !std::get<bool>(expression(file, *handler.guard, locals, depth))) continue;
                        return expression(file, handler.body, locals, depth);
                    }
                    throw;
                }
            }

            constant_value match_value(const function_body& file, const match_statement& selection, frame& locals, unsigned depth) {
                auto bind = [&](node_id declaration) {
                    const auto& var = std::get<variable_declaration>(file.syntax.tree[declaration].value);
                    locals[file.symbol_for(declaration).value().index] = expression(file, var.initializer, locals, depth);
                };
                if (selection.subject) bind(*selection.subject);
                auto test = [&](node_id id) { return std::get<bool>(expression(file, id, locals, depth)); };
                for (const auto& arm : selection.arms) {
                    if (!arm.tests.empty() && !std::ranges::any_of(arm.tests, test)) continue;
                    for (auto field : arm.bindings) bind(field);
                    if (arm.guard && !test(*arm.guard)) continue;
                    return expression(file, arm.body, locals, depth);
                }
                if (selection.fallback) return expression(file, *selection.fallback, locals, depth);
                throw failure::operation;
            }

            constant_value initializer(const function_body& file, node_id node, frame locals, unsigned depth) {
                const auto* initial = file.expression_for(node);
                if (!initial) throw failure::invalid_source;
                if (known(initial->constant)) return initial->constant;
                constant_heap nested(heap_bytes, heap);
                struct restore_heap {
                    constant_heap*& current;
                    constant_heap* previous;
                    ~restore_heap() { current = previous; }
                } restore{heap, std::exchange(heap, &nested)};
                return nested.publish(value(file, node, locals, depth + 1));
            }

            constant_value global_initializer(symbol_id id, unsigned depth) {
                const auto& owner = context.files[id.file_index];
                const auto& variable = std::get<variable_symbol>(context[id].value);
                const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                if (!decl.requires_constant) throw failure::dynamic;
                const auto* initial = owner.expression_for(decl.initializer);
                if (!initial) throw failure::invalid_source;
                if (known(initial->constant)) return initial->converted_constant();
                // A forward import and the later declaration must publish the
                // same object. Cache the unconverted initializer exactly once.
                const auto key = std::pair{id.file_index, decl.initializer.index};
                if (const auto found = initializers.find(key); found != initializers.end()) return initial->convert(found->second);
                auto result = initializer(owner, decl.initializer, {}, depth);
                initializers.emplace(key, result);
                return initial->convert(result);
            }

            constant_pointer element_address(const function_body& file, const subscript_expression& item, frame& locals, unsigned depth) {
                const auto base = file.expression_for(item.array)->type;
                const auto array = expression(file, item.array, locals, depth + 1);
                const auto offset = expression(file, item.index, locals, depth + 1);
                if (is_pointer(base)) return constant_heap::advance(constant_heap::pointer(array), offset);
                const auto index = constant_count(offset);
                const auto* aggregate = std::get_if<constant_array>(&array);
                if (!aggregate) throw failure::dynamic;
                if (context.declarations.span_pointer(base) != type_symbol::error) {
                    const auto& fields = (*aggregate)->elements;
                    if (fields.size() != 2 || index >= constant_count(fields[1])) throw failure::operation;
                    return constant_heap::advance(constant_heap::pointer(fields[0]), offset);
                }
                const auto length = (*aggregate)->elements.size();
                if (index >= length)
                    throw evaluation_error{file.source, file.syntax.tree[item.index].span, file.syntax.language(msg::array_bounds, std::to_string(index), std::to_string(length))};
                return {*aggregate, index};
            }

            constant_pointer address(const function_body& file, node_id node, frame& locals, unsigned depth) {
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) return element_address(file, *item, locals, depth);
                if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == token_kind::star)
                    return constant_heap::pointer(expression(file, op->operand, locals, depth + 1));
                throw failure::dynamic;
            }

            static unsigned scalar_bits(type_symbol type) {
                if (type == type_symbol::single) return 32;
                if (type == type_symbol::real) return 64;
                return integer_width(type);
            }

            static constant_value reinterpret_scalar(const constant_value& value, type_symbol source, type_symbol target) {
                if (source == target) return value;
                if (is_integer(target)) {
                    if (const auto* v = std::get_if<float>(&value))
                        return fold_integer_cast(std::bit_cast<std::int32_t>(*v), target, 0);
                    if (const auto* v = std::get_if<double>(&value)) {
                        const sized_integer bits{integer_type(64, true), std::to_string(std::bit_cast<std::uint64_t>(*v))};
                        return fold_integer_cast(bits, target, 0);
                    }
                    return fold_integer_cast(value, target, 0);
                }
                if (const auto* v = std::get_if<std::int32_t>(&value)) return std::bit_cast<float>(*v);
                if (const auto* v = std::get_if<sized_integer>(&value)) {
                    if (target == type_symbol::single) return std::bit_cast<float>(static_cast<std::uint32_t>(v->low_bits()));
                    return std::bit_cast<double>(v->low_bits());
                }
                throw failure::dynamic;
            }

            // A converted address consumed by the same load never escapes.
            // Check every conversion before evaluating its source exactly once.
            constant_value load(const function_body& file, node_id node, node_id pointer, frame& locals, unsigned depth) {
                const auto target = file.expression_for(node)->type;
                for (;;) {
                    const auto* address_type = file.expression_for(pointer);
                    if (!address_type || !is_pointer(address_type->type) || points_to_volatile(address_type->type)) throw failure::dynamic;
                    const auto& syntax = file.syntax.tree[pointer].value;
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        pointer = group->expression;
                        continue;
                    }
                    const auto* op = std::get_if<unary_expression>(&syntax);
                    if (!op) break;
                    const auto* operand = file.expression_for(op->operand);
                    if (!operand) throw failure::dynamic;
                    if (op->operation == token_kind::open_parenthesis && op->cast == cast_kind::convert && is_pointer(operand->type)) {
                        pointer = op->operand;
                        continue;
                    }
                    if (op->operation != token_kind::ampersand) break;
                    const auto source = operand->type;
                    const auto bits = scalar_bits(source);
                    if (!bits || bits % 8 || bits != scalar_bits(target)) break;
                    if (context.declarations.value_layout(source).alignment < context.declarations.value_layout(target).alignment) break;
                    return reinterpret_scalar(expression(file, op->operand, locals, depth + 1), source, target);
                }
                return constant_heap::read(address(file, node, locals, depth));
            }

            // Resolve a receiver and each subscript exactly once. A conditional
            // write must retain the allocation across evaluation of its RHS.
            struct destination {
                std::optional<std::size_t> local;
                std::optional<constant_pointer> cell;
                std::vector<std::size_t> fields;
            };

            bool mutable_alias(symbol_id id) const {
                const auto* param = std::get_if<parameter_symbol>(&context[id].value);
                return param && param->reference && param->borrow == borrow_kind::mut;
            }

            bool indirect_field(const bound_operator& access) const {
                return access.operation == token_kind::dot && is_struct_type(access.operand_type) &&
                    context.declarations.native_definition(access.operand_type).reference(access.field_index);
            }

            constant_pointer reference(const function_body& file, node_id node, frame& locals, unsigned depth) {
                // Never keep an address into the interpreter's local map or
                // an inline aggregate. They move when the frame is updated.
                const auto place = locate(file, node, locals, depth + 1);
                if (!place.cell || !place.fields.empty()) throw failure::dynamic;
                heap->slot(*place.cell);
                return *place.cell;
            }

            destination locate(const function_body& file, node_id node, frame& locals, unsigned depth, bool initialize_reference = false) {
                tick(depth);
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return locate(file, group->expression, locals, depth + 1, initialize_reference);
                const auto* unary = std::get_if<unary_expression>(&syntax);
                if (std::holds_alternative<subscript_expression>(syntax) || (unary && unary->operation == token_kind::star))
                    return {{}, address(file, node, locals, depth), {}};
                const auto& access = file.expression_for(node)->operation;
                const auto id = file.symbol_for(node);
                destination result;
                if (access && access->operation == token_kind::dot && (is_class_type(access->operand_type) || is_struct_pointer(access->operand_type))) {
                    constant_value receiver;
                    if (unary) receiver = expression(file, unary->operand, locals, depth + 1);
                    else if (id && id->file_index == file.source.scope.file_index && locals.contains(id->index)) receiver = locals.at(id->index);
                    else if (id && std::holds_alternative<variable_symbol>(context[*id].value)) receiver = global_initializer(*id, depth);
                    else throw failure::dynamic;
                    if (is_class_type(access->operand_type)) {
                        const auto* object = std::get_if<constant_array>(&receiver);
                        if (!object) throw failure::operation;
                        result.cell = constant_pointer{*object, access->field_index};
                    } else {
                        result.cell = constant_heap::pointer(receiver);
                        result.fields.push_back(access->field_index);
                    }
                } else {
                    if (unary && unary->operation == token_kind::dot) result = locate(file, unary->operand, locals, depth + 1);
                    else if (id && id->file_index == file.source.scope.file_index && locals.contains(id->index)) {
                        if (mutable_alias(*id)) result.cell = constant_heap::pointer(locals.at(id->index));
                        else result.local = id->index;
                    }
                    else throw failure::dynamic;
                    if (access && access->operation == token_kind::dot) result.fields.push_back(access->field_index);
                }
                if (access && access->storage_path)
                    for (const auto& step : *access->storage_path) result.fields.push_back(step.index);
                if (!initialize_reference && access && indirect_field(*access) && !file.expression_for(node)->initializes_field())
                    return {{}, constant_heap::pointer(writable(result, locals)), {}};
                return result;
            }

            constant_value& writable(const destination& place, frame& locals) {
                auto* part = place.cell ? &heap->slot(*place.cell) : &locals.at(*place.local);
                // Inline records retain value semantics even when their
                // enclosing slot belongs to a shared class or array.
                for (const auto index : place.fields) {
                    const auto* original = std::get_if<constant_array>(part);
                    if (!original || index >= (*original)->elements.size() || is_class_type((*original)->allocation)) throw failure::operation;
                    auto copy = std::make_shared<array_value>(**original);
                    *part = copy;
                    part = &copy->elements[index];
                }
                return *part;
            }

            constant_value projection(const function_body& file, node_id node, const compilation_unit_result::reflection_query& query, frame& locals, unsigned depth) {
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    const auto input = expression(file, call->arguments.front(), locals, depth + 1);
                    const auto* items = std::get_if<constant_array>(&input);
                    if (!items || query.annotation == type_symbol::error) throw failure::dynamic;
                    auto matches = std::make_shared<array_value>();
                    matches->reflection_sequence = true;
                    for (const auto& item : (*items)->elements) {
                        const auto* handle = std::get_if<constant_array>(&item);
                        if (!handle || !(*handle)->descriptor) throw failure::invalid_source;
                        const auto& descriptor = *(*handle)->descriptor;
                        if (descriptor.owner == query.annotation) matches->elements.push_back(descriptor.constant);
                    }
                    const auto result = file.expression_for(node)->type;
                    if (result == type_symbol::boolean) return !matches->elements.empty();
                    if (is_array_type(result)) return matches;
                    if (matches->elements.size() != 1)
                        throw evaluation_error{file.source, file.syntax.tree[node].span, file.syntax.language(msg::annotation_count)};
                    return matches->elements.front();
                }
                constant_value value;
                if (const auto* access = std::get_if<unary_expression>(&syntax)) value = expression(file, access->operand, locals, depth + 1);
                else if (const auto id = file.symbol_for(node)) {
                    if (locals.contains(id->index)) value = locals.at(id->index);
                    else if (std::holds_alternative<variable_symbol>(context[*id].value)) value = global_initializer(*id, depth);
                    else throw failure::dynamic;
                } else throw failure::dynamic;
                const auto* handle = std::get_if<constant_array>(&value);
                if (!handle || !(*handle)->descriptor || !query.projections) throw failure::dynamic;
                const auto found = query.projections->find((*handle)->descriptor->identity());
                if (found == query.projections->end())
                    throw evaluation_error{file.source, file.syntax.tree[node].span, file.syntax.language(msg::reflection_operation)};
                return found->second;
            }

            constant_value value(const function_body& file, node_id node, frame& locals, unsigned depth) {
                tick(depth);
                const auto* info = file.expression_for(node);
                if (!info || info->type == type_symbol::error) throw failure::invalid_source;
                const auto& bound = *info;
                const auto& syntax = file.syntax.tree[node].value;
                // A literal inside a function creates fresh storage on each call,
                // even when all its elements were folded by the binder.
                if (const auto* array = std::get_if<array_expression>(&syntax); array && is_array_type(bound.type)) {
                    auto result = heap->allocate(bound.type, array->elements.size());
                    for (std::size_t i = 0; i < array->elements.size(); ++i)
                        result->elements[i] = expression(file, array->elements[i], locals, depth + 1);
                    return result;
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax); group && is_array_type(bound.type))
                    return expression(file, group->expression, locals, depth + 1);
                // An optional fold for a runtime caller cannot supply the
                // mutable result of a new call inside this evaluation.
                const bool fresh_call = depth && std::holds_alternative<call_expression>(syntax) &&
                    (std::holds_alternative<constant_array>(bound.constant) || std::holds_alternative<constant_pointer>(bound.constant)) &&
                    (file.evaluated.values.contains(node.index) || file.source.evaluated.values.contains(node.index));
                if (!fresh_call && (known(bound.constant) || bound.evaluated_void)) return bound.constant;
                if (const auto query = file.source.reflection_queries.find(node.index); query != file.source.reflection_queries.end())
                    return projection(file, node, query->second, locals, depth);
                if (std::holds_alternative<lambda_expression>(syntax) && is_struct_type(bound.type)) {
                    const auto& closure = file.source.closures.at(node.index);
                    auto environment = std::make_shared<array_value>();
                    for (const auto& capture : closure.captures) {
                        if (std::get<parameter_symbol>(context[capture.parameter].value).reference) throw failure::dynamic;
                        if (const auto it = locals.find(capture.source.index); it != locals.end()) environment->elements.push_back(it->second);
                        else if (std::holds_alternative<variable_symbol>(context[capture.source].value)) environment->elements.push_back(global_initializer(capture.source, depth));
                        else throw failure::dynamic;
                    }
                    return environment;
                }
                if (std::holds_alternative<null_expression>(syntax)) return static_address{};
                if (is_function_pointer(bound.type) || is_fixed_array(bound.type)) throw failure::dynamic;
                if (const auto* control = std::get_if<control_expression>(&syntax)) {
                    if (control->kind != control_kind::transfer) return execute(file, node, locals, depth + 1);
                    const auto& statement = file.syntax.tree[control->statement].value;
                    if (const auto* exit = std::get_if<return_statement>(&statement))
                        throw returned_value{ exit->expression ? expression(file, *exit->expression, locals, depth + 1) : constant_value{} };
                    if (const auto* raised = std::get_if<throw_statement>(&statement)) {
                        auto payload = expression(file, raised->expression, locals, depth + 1);
                        throw thrown_value(file.expression_for(raised->expression)->type, payload);
                    }
                    const auto* exit = std::get_if<break_statement>(&statement);
                    loop_jump jump{ file.source.loop_targets.at(control->statement.index), exit != nullptr, {} };
                    if (exit && exit->expression) jump.value = expression(file, *exit->expression, locals, depth + 1);
                    throw jump;
                }
                if (const auto* selection = std::get_if<match_statement>(&syntax)) return match_value(file, *selection, locals, depth + 1);
                if (const auto* attempt = std::get_if<try_expression>(&syntax)) return attempt_value(file, *attempt, bound.type, locals, depth + 1);
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto base = file.expression_for(item->array)->type;
                    if (!is_text(base)) return constant_heap::read(element_address(file, *item, locals, depth));
                    const auto array = expression(file, item->array, locals, depth + 1);
                    const auto index = expression(file, item->index, locals, depth + 1);
                    if (auto result = fold_text_unit(base, array, index); known(result)) return result;
                    throw failure::operation;
                }
                if (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax)) {
                    auto select = [&](const constant_value& value) {
                        auto result = value;
                        if (bound.narrowed_from != type_symbol::error) {
                            const auto& items = std::get<constant_array>(value)->elements;
                            if (items.empty()) throw empty_optional;
                            result = items.front();
                        }
                        if (bound.operation && bound.operation->operation == token_kind::dot) {
                            result = unary(*bound.operation, result);
                            if (!known(result)) throw failure::uninitialized;
                            if (indirect_field(*bound.operation)) return constant_heap::read(constant_heap::pointer(result));
                        }
                        return result;
                    };
                    if (const auto ref = file.source.constant_references.find(node.index);
                        ref != file.source.constant_references.end()) {
                        return select(global_initializer(ref->second, depth));
                    }
                    if (!file.symbol_for(node)) throw failure::dynamic;
                    const auto id = file.symbol_for(node).value();
                    const auto& owner = context.files[id.file_index];
                    if (&owner != &file.source) {
                        const auto& variable = std::get<variable_symbol>(context[id].value);
                        const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                        if (decl.requires_constant) return select(global_initializer(id, depth));
                        if (variable.type && mutable_contents(context.declarations, *variable.type)) throw failure::dynamic;
                        const auto* init = owner.expression_for(decl.initializer);
                        if (!init || !known(init->constant)) throw failure::invalid_source;
                        return select(init->converted_constant());
                    }
                    if (auto it = locals.find(id.index); it != locals.end()) {
                        if (mutable_alias(id)) return select(constant_heap::read(constant_heap::pointer(it->second)));
                        return select(it->second);
                    }
                    const auto* var = std::get_if<variable_symbol>(&context[id].value);
                    if (!var || !var->read_only) throw failure::dynamic;
                    const auto& decl = std::get<variable_declaration>(file.syntax.tree[var->declaration].value);
                    if (decl.iteration_parameter) throw failure::dynamic;
                    if (!decl.requires_constant && var->type && mutable_contents(context.declarations, *var->type)) throw failure::dynamic;
                    // A reference can precede evaluation of the defining file.
                    // Never replay a run-time initializer in the caller's frame.
                    const auto& init = *file.expression_for(decl.initializer);
                    if (known(init.constant)) return select(init.converted_constant());
                    if (!decl.requires_constant) throw failure::dynamic;
                    return select(global_initializer(id, depth));
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    return expression(file, group->expression, locals, depth + 1);
                }
                if (const auto* op = std::get_if<unary_expression>(&syntax)) {
                    if (op->operation == token_kind::ampersand) return address(file, op->operand, locals, depth);
                    if (op->operation == token_kind::star) return load(file, node, op->operand, locals, depth);
                    if (op->operation == token_kind::safe_chain) {
                        auto value = std::make_shared<array_value>();
                        try {
                            auto output = expression(file, op->operand, locals, depth + 1);
                            if (is_optional(file.expression_for(op->operand)->type)) return output;
                            value->elements.push_back(std::move(output));
                        } catch (skipped_chain) {}
                        return value;
                    }
                    auto operand = expression(file, op->operand, locals, depth + 1);
                    if (op->operation == token_kind::safe_unwrap || op->operation == token_kind::unwrap) {
                        const auto absent = needs_fallback(operand);
                        if (!absent) throw failure::dynamic;
                        if (*absent) {
                            if (op->operation == token_kind::safe_unwrap) throw skipped_chain{};
                            throw empty_optional;
                        }
                        if (const auto* items = std::get_if<constant_array>(&operand)) return (*items)->elements.front();
                        return operand;
                    }
                    if (!bound.operation) throw failure::dynamic;
                    if (bound.operation->operand_type == type_symbol::exception_type) {
                        const auto value = thrown_value(type_symbol::exception_type, operand);
                        if (op->operation == token_kind::dot && bound.operation->field_index == static_cast<std::size_t>(exception_property::code))
                            return sized_integer{ usize_type, "0" };
                        if (op->operation == token_kind::dot)
                            return std::make_shared<const std::string>(exception_text(context, value, static_cast<exception_property>(bound.operation->field_index)));
                        if (is_enum_type(bound.operation->exception_enum))
                            return (value.type == bound.operation->exception_enum) != (op->cast == cast_kind::negated_test);
                    }
                    auto result = unary(*bound.operation, operand);
                    if (!known(result)) throw failure::operation;
                    if (indirect_field(*bound.operation)) return constant_heap::read(constant_heap::pointer(result));
                    return result;
                }
                if (const auto* op = std::get_if<binary_expression>(&syntax)) {
                    if ((op->operation == token_kind::double_equals || op->operation == token_kind::bang_equals) &&
                        bound.operation && bound.operation->presence_test) {
                        const auto item = is_optional(file.expression_for(op->left)->type) ? op->left : op->right;
                        const auto value = expression(file, item, locals, depth + 1);
                        return std::get<constant_array>(value)->elements.empty() == (op->operation == token_kind::double_equals);
                    }
                    const auto left = expression(file, op->left, locals, depth + 1);
                    if (op->operation == token_kind::coalesce) {
                        const auto take = needs_fallback(left);
                        if (!take) throw failure::dynamic;
                        if (bound.type == type_symbol::void_type) {
                            if (*take) expression(file, op->right, locals, depth + 1);
                            return {};
                        }
                        if (*take) return expression(file, op->right, locals, depth + 1);
                        if (bound.operation && bound.operation->operand_type == bound.type) return left;
                        return binary(op->operation, left, {});
                    }
                    if (op->operation == token_kind::double_ampersand && !std::get<bool>(left)) return false;
                    if (op->operation == token_kind::double_pipe && std::get<bool>(left)) return true;
                    const auto right = expression(file, op->right, locals, depth + 1);
                    if (bound.operation && bound.operation->operand_type == type_symbol::exception_type &&
                        (op->operation == token_kind::double_equals || op->operation == token_kind::bang_equals)) {
                        const auto a = thrown_value(file.expression_for(op->left)->type, left);
                        const auto b = thrown_value(file.expression_for(op->right)->type, right);
                        return (a == b) != (op->operation == token_kind::bang_equals);
                    }
                    if (bound.operation && bound.operation->operand_type == type_symbol::reflected_type &&
                        (op->operation == token_kind::double_equals || op->operation == token_kind::bang_equals)) {
                        const auto& a = std::get<constant_array>(left)->descriptor;
                        const auto& b = std::get<constant_array>(right)->descriptor;
                        if (!a || !b) throw failure::invalid_source;
                        return (a->owner == b->owner) == (op->operation == token_kind::double_equals);
                    }
                    auto result = binary(op->operation, left, right);
                    if (trace && op->expanded_fold && trace->size() < 128)
                        trace->push_back({ fold_step{ file.source.scope.file_index, node, left, right }, result });
                    return result;
                }
                if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
                    const auto* field = file.expression_for(assign->target);
                    // Constant iteration can bind a constructor before lifetime
                    // analysis has marked its explicit reference initializer.
                    if (initializes_reference_field(context, field) || (during_binding && file.syntax.tree[assign->value].ref_prefix &&
                        field && field->operation && indirect_field(*field->operation))) {
                        const auto source = reference(file, assign->value, locals, depth);
                        auto& slot = writable(locate(file, assign->target, locals, depth, true), locals);
                        if (known(slot)) throw failure::operation;
                        slot = source;
                        return constant_heap::read(source);
                    }
                    const auto& operation = file.expression_for(assign->target)->operation;
                    const auto* bits = operation && operation->bit_projection() ? &*operation : nullptr;
                    const auto target = bits && bits->operation == token_kind::open_bracket ?
                        std::get<unary_expression>(file.syntax.tree[assign->target].value).operand : assign->target;
                    constant_value next;
                    if (!assign->conditional_write) next = expression(file, assign->value, locals, depth + 1);
                    const auto place = locate(file, target, locals, depth);
                    const auto& access = file.expression_for(target)->operation;
                    if (assign->conditional_write) {
                        if (place.cell) heap->slot(*place.cell);
                        next = expression(file, assign->value, locals, depth + 1);
                    }
                    auto* part = &writable(place, locals);
                    auto before = *part;
                    if ((assign->postfix || bound.operation) && !known(before)) throw failure::uninitialized;
                    if (bits) before = fold_integer_cast(before, bits->result_type, bits->bit_offset);
                    if (bound.operation) next = binary(bound.operation->operation, before, next);
                    *part = bits ? fold_bit_update(*bits, *part, next) : next;
                    if (access && is_machine_record(access->operand_type)) {
                        *part = field_value(context.record(access->operand_type), access->field_index, std::move(*part));
                        if (!bits) next = *part;
                    }
                    return assign->postfix ? before : next;
                }
                if (const auto* invocation = std::get_if<call_expression>(&syntax)) {
                    return call(file, node, *invocation, locals, depth + 1);
                }
                throw failure::dynamic;
            }

            constant_value expression(const function_body& file, node_id node, frame& locals, unsigned depth) {
                if (active_update && active_update->caller == &locals) {
                    const auto found = active_update->inputs.find(node.index);
                    if (found != active_update->inputs.end()) return found->second;
                }
                const auto& syntax = file.syntax.tree[node];
                // A relocation consumes one live slot. Resolve subscripts once,
                // including any side effects of the index expression.
                constant_value result;
                if (syntax.move_prefix && std::holds_alternative<subscript_expression>(syntax.value) &&
                    is_pointer(file.expression_for(std::get<subscript_expression>(syntax.value).array)->type)) {
                    const auto p = address(file, node, locals, depth);
                    auto& slot = heap->slot(p);
                    if (!known(slot)) throw failure::uninitialized;
                    result = std::exchange(slot, constant_value{});
                } else result = value(file, node, locals, depth);
                if (active_update && active_update->caller == &locals && active_update->getter.index == node.index)
                    active_update->previous = result;
                for (const auto& test : file.source.checks_for(node))
                    if (test.range()) check(test, [&](const auto&) -> const constant_value& { return result; });
                auto converted = file.expression_for(node)->convert(result);
                if (known(result) && !known(converted)) throw failure::dynamic;
                return converted;
            }

            constant_value execute(const function_body& file, node_id owner, frame& locals, unsigned depth) {
                const auto& alternate = file.source.compile_time_flows;
                const auto found = alternate.find(owner.index);
                const auto* flow = found == alternate.end() ? file.source.flow_for(owner) : &found->second;
                if (!flow) throw failure::dynamic;
                const auto& graph = *flow;
                auto current = graph.entry;
                const auto* control = std::get_if<control_expression>(&file.syntax.tree[owner].value);
                const bool optional = control && file.expression_for(owner)->optional_exit;
                constant_value result;
                if (optional) result = std::make_shared<array_value>();
                auto yield = [&](constant_value value) {
                    if (optional) {
                        auto some = std::make_shared<array_value>();
                        some->elements.push_back(std::move(value));
                        result = some;
                    } else result = std::move(value);
                };
                // Run lexical destructors only for initialized value owners.
                // The evaluation heap keeps shared allocations alive until
                // publication. A reference stored in a local owns no such slot.
                std::vector<std::pair<node_id, symbol_id>> cleanups;
                auto destroy = [&](node_id declaration, symbol_id id) {
                    const auto& fn = std::get<function_symbol>(context[id].value);
                    const auto& unit = context.files[id.file_index];
                    if (!unit.flow_for(fn.declaration)) {
                        if (pending_body) *pending_body = id;
                        throw failure::dynamic;
                    }
                    frame args;
                    args.emplace(fn.parameters.front().index, std::move(locals.at(file.symbol_for(declaration)->index)));
                    execute(unit, fn.declaration, args, depth + 1);
                };
                auto leave = [&] {
                    while (!cleanups.empty()) {
                        const auto [declaration, destructor] = cleanups.back();
                        cleanups.pop_back();
                        destroy(declaration, destructor);
                    }
                };
                std::optional<exception_value> caught;
                for (;;) {
                    tick(depth);
                    const auto& block = graph.blocks[current.index];
                    try {
                        while (!cleanups.empty() && std::ranges::contains(block.release_on_entry, cleanups.back().first.index, &node_id::index)) {
                            const auto [declaration, destructor] = cleanups.back();
                            cleanups.pop_back();
                            destroy(declaration, destructor);
                        }
                        for (const auto node : block.operations) {
                            if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[node].value)) {
                                const auto& local = std::get<variable_symbol>(context[*file.symbol_for(node)].value);
                                // Descriptor uses were resolved during binding. There is no value to put in the interpreter frame.
                                if (local.type == type_symbol::reflection) continue;
                                if (local.borrowed_field) throw failure::dynamic;
                                if (std::holds_alternative<caught_value>(file.syntax.tree[var->initializer].value)) {
                                    locals[file.symbol_for(node)->index] = file.expression_for(var->initializer)->type == type_symbol::exception_type ? code(*caught) : caught.value().ordinal;
                                } else if (var->requires_constant) {
                                    auto initial = initializer(file, var->initializer, locals, depth);
                                    locals[file.symbol_for(node)->index] = file.expression_for(var->initializer)->convert(initial);
                                } else {
                                    locals[file.symbol_for(node)->index] = expression(file, var->initializer, locals, depth);
                                }
                                if (!var->constructing && !local.borrowed_from && local.type && is_struct_type(*local.type)) {
                                    const auto destructor = context.class_destructors.find(*local.type);
                                    if (destructor != context.class_destructors.end()) cleanups.emplace_back(node, destructor->second);
                                }
                            } else {
                                expression(file, node, locals, depth);
                            }
                        }
                        if (block.yielded) yield(expression(file, *block.yielded, locals, depth));
                        if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator)) {
                            const auto* exit = std::get_if<break_statement>(&file.syntax.tree[*block.loop_exit].value);
                            loop_jump signal{file.source.loop_targets.at(block.loop_exit->index), exit != nullptr, {}};
                            if (exit && exit->expression) signal.value = expression(file, *exit->expression, locals, depth);
                            throw signal;
                        }
                        if (const auto* edge = std::get_if<jump>(&block.terminator)) {
                            current = edge->target;
                        } else if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                            const auto condition = expression(file, branch->condition, locals, depth);
                            current = std::get<bool>(condition) ? branch->if_true : branch->if_false;
                        } else if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) {
                            auto payload = expression(file, raised->expression, locals, depth);
                            throw thrown_value(file.expression_for(raised->expression)->type, payload);
                        } else if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                            const auto& ret = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                            auto answer = ret.expression ? expression(file, *ret.expression, locals, depth) : constant_value{};
                            leave();
                            if (control) throw returned_value{ std::move(answer) };
                            return answer;
                        } else if (const auto* end = std::get_if<unreachable_terminator>(&block.terminator); end && end->trap) {
                            throw failure::operation;
                        } else {
                            leave();
                            return result;
                        }
                    } catch (returned_value& exit) {
                        leave();
                        if (control) throw;
                        return std::move(exit.value);
                    } catch (loop_jump& signal) {
                        const auto target = std::ranges::find_if(graph.loops, [&](const auto& loop) { return loop.owner.index == signal.loop.index; });
                        if (target == graph.loops.end()) {
                            leave();
                            throw;
                        }
                        if (signal.value && target->yields) yield(std::move(*signal.value));
                        current = signal.exits ? target->exit : target->resume;
                    } catch (exception_value raised) {
                        const auto handler = std::ranges::find_if(block.handlers, [&](const catch_target& target) {
                            return exception_pattern(context, file.source, target.pattern).contains(code(raised));
                        });
                        if (handler == block.handlers.end()) {
                            leave();
                            throw;
                        }
                        caught = raised;
                        current = handler->target;
                    }
                }
            }

        public:
            interpreter(const compilation_context& context, std::optional<symbol_id>* pending_body) : context(context), during_binding(true), pending_body(pending_body) {}
            interpreter(const compilation_context& context, const std::vector<bool>& valid, std::vector<evaluation_step>* trace, initializer_map& initializers) :
                context(context), valid(&valid), trace(trace), initializers(initializers) {}
            interpreter(const compilation_context& context, const machine_expansion& expansion) : context(context), expansion(&expansion) {}
            explicit interpreter(const compilation_context& context) : context(context) {}

            constant_value expand(symbol_id member, std::span<const constant_value> arguments) {
                const auto& fn = std::get<function_symbol>(context[member].value);
                frame locals;
                for (std::size_t i = 0; i < arguments.size(); ++i) {
                    locals.emplace(fn.parameters.at(i).index, arguments[i]);
                }
                if (context.function_syntax(member).is_instruction) std::get<machine_encoding>(expansion->stage).instruction(member);
                return storage.publish(execute(context.files[member.file_index], fn.declaration, locals, 0));
            }

            constant_value evaluate(const function_body& file, node_id node, frame locals, const constant_iteration* iteration = nullptr) {
                if (iteration) {
                    // Keep the receiver alive in the same heap and budget for the entire traversal.
                    auto cursor = value(file, node, locals, 0);
                    auto invoke = [&](node_id member) {
                        const auto* method = std::get_if<call_expression>(&file.syntax.tree[member].value);
                        if (!method || method->arguments.size() != 1 || method->arguments.front().index != node.index) throw failure::dynamic;
                        return call(file, member, *method, locals, 0, nullptr, nullptr, &cursor);
                    };
                    auto sequence = std::make_shared<array_value>();
                    for (;;) {
                        if (!steps) throw failure::limit;
                        --steps;
                        const auto condition = invoke(iteration->has_next);
                        const auto* more = std::get_if<bool>(&condition);
                        if (!more) throw failure::dynamic;
                        if (!*more) return storage.publish(constant_array(sequence));
                        sequence->elements.push_back(invoke(iteration->next));
                    }
                }
                if (std::holds_alternative<block_statement>(file.syntax.tree[node].value)) return storage.publish(execute(file, node, locals, 0));
                return storage.publish(value(file, node, locals, 0));
            }
        };

        class evaluator {
            compilation_context& context;
            std::vector<bool> valid;
            initializer_map initializers;

            struct request {
                symbol_id callee;
                std::size_t index;
            };

            std::deque<request> pending;
            std::size_t instance_count = 0;
            frame parameters;
            std::size_t remaining_concat_bytes = 4 * 1024 * 1024;

            using trace_entries = std::vector<std::pair<node_id, std::vector<evaluation_step>>>;
            std::size_t trace_budget = 4096;
            trace_entries* deferred_trace = nullptr;

            evaluator(const evaluator& parent, trace_entries& trace) :
                context(parent.context), valid(parent.valid), deferred_trace(&trace) {}

            void record_steps(compilation_unit_result& file, node_id node, std::vector<evaluation_step> steps) {
                if (!trace_budget) return;
                if (steps.size() > trace_budget) steps.resize(trace_budget);
                trace_budget -= steps.size();
                if (deferred_trace) deferred_trace->emplace_back(node, std::move(steps));
                else file.evaluation_steps.insert_or_assign(node.index, std::move(steps));
            }

            void require(compilation_unit_result& file, evaluation_result& result, node_id node, const auto& diagnostic, bool optional = false) {
                const auto* bound = function_body(file, result).expression_for(node);
                if (bound && (known(bound->constant) || bound->evaluated_void)) return;
                try {
                    std::vector<evaluation_step> steps;
                    const bool trace = context.trace_evaluation && trace_budget && &result == &file.evaluated;
                    const auto cached = initializers.find({file.scope.file_index, node.index});
                    auto value = cached != initializers.end() ? cached->second :
                        interpreter(context, valid, trace ? &steps : nullptr, initializers).evaluate(function_body(file, result), node, parameters);
                    if (!steps.empty()) record_steps(file, node, std::move(steps));
                    if (!bound) return; // A constexpr block has no run-time value.
                    auto folded = *bound;
                    folded.evaluated_void = bound->type == type_symbol::void_type;
                    folded.constant = std::move(value);
                    result.values.insert_or_assign(node.index, std::move(folded));
                    return;
                } catch (exception_value raised) {
                    if (optional) return;
                    file.binding_diagnostics.push_back({ file.syntax.tree[node].span, file.syntax.language(msg::uncaught_exception, exception_name(context, raised)) });
                } catch (const evaluation_error& error) {
                    if (optional) return;
                    const auto span = &error.file == &file ? error.span : file.syntax.tree[node].span;
                    file.binding_diagnostics.push_back({ span, error.message });
                    if (error.custom_assertion) {
                        auto& diagnostic = file.binding_diagnostics.back();
                        diagnostic.custom_assertion = true;
                        diagnostic.argument = error.file.assertion_messages.at(error.custom_assertion->index).input;
                    }
                } catch (failure reason) {
                    if (optional || reason == failure::invalid_source) return;
                    const auto& language = file.syntax.language;
                    std::string message;
                    switch (reason) {
                        case failure::limit: message = language(msg::constant_limit); break;
                        case failure::operation: message = language(msg::constant_operation); break;
                        case failure::frozen: message = language(msg::constant_frozen); break;
                        case failure::dangling: message = language(msg::constant_dangling); break;
                        case failure::uninitialized: message = language(msg::constant_uninitialized); break;
                        case failure::cyclic: message = language(msg::constant_cyclic); break;
                        default: message = diagnostic(); break;
                    }
                    file.binding_diagnostics.push_back({ file.syntax.tree[node].span, std::move(message) });
                }
                const auto id = file.symbol_for(node);
                if (id && context.files[id->file_index].function_arguments.contains(id->index))
                    file.binding_diagnostics.back().instance = *id;
            }

            static bool equal(const constant_value& a, const constant_value& b) {
                // Each position has its parameter's type after conversion.
                if (const auto* text = std::get_if<constant_string>(&a)) return **text == *std::get<constant_string>(b);
                if (const auto* number = std::get_if<float>(&a)) {
                    return std::bit_cast<std::uint32_t>(*number) == std::bit_cast<std::uint32_t>(std::get<float>(b));
                }
                if (const auto* real = std::get_if<double>(&a)) {
                    return std::bit_cast<std::uint64_t>(*real) == std::bit_cast<std::uint64_t>(std::get<double>(b));
                }
                return a == b;
            }

            void specialize(compilation_unit_result& file, evaluation_result& result, node_id node, symbol_id callee, std::vector<constant_value> arguments) {
                auto& owner = context.files[callee.file_index];
                const auto declaration = std::get<function_symbol>(context[callee].value).declaration;
                auto& instances = owner.instances[declaration.index];
                for (std::size_t i = 0; i < instances.size(); ++i) {
                    if (!std::ranges::equal(instances[i].arguments, arguments, equal)) continue;
                    result.callees.emplace(node.index, i);
                    return;
                }
                // Publish before checking the body so recursive calls reuse
                // this instance. A changing sequence of arguments is bounded.
                if (specialization_limits.reached(instance_count, instances.size())) {
                    file.binding_diagnostics.push_back({ file.syntax.tree[node].span, file.syntax.language(msg::constant_limit) });
                    return;
                }
                ++instance_count;
                result.callees.emplace(node.index, instances.size());
                pending.push_back({ callee, instances.size() });
                instances.push_back({ std::move(arguments), {} });
            }

            // Optional folding normally fails by unwinding the interpreter.
            // A direct runtime argument already rules it out. Do not descend
            // into subexpressions, which may be short-circuited or conditional.
            bool runtime_call(const function_body& body, node_id node, const call_expression& call) const {
                if (const auto* bound = body.expression_for(node); bound && requires_runtime_memory(*bound)) return true;
                if (call.instruction != instruction_kind::none || call.defaults_used) return false;
                for (const auto arg : call.arguments) {
                    if (body.syntax.tree.copied_argument(arg)) continue;
                    const auto* value = body.expression_for(arg);
                    if (!value || known(value->constant) || value->evaluated_void) continue;
                    if (requires_runtime_memory(*value)) return true;
                    if (!std::holds_alternative<name_expression>(body.syntax.tree[arg].value)) continue;
                    const auto id = body.symbol_for(arg);
                    if (id && std::holds_alternative<parameter_symbol>(context[*id].value) && !parameters.contains(id->index)) return true;
                }
                return false;
            }

            void check_call(compilation_unit_result& file, evaluation_result& result, node_id node) {
                const auto& language = file.syntax.language;
                if (const auto it = file.instruction_calls.find(node.index); it != file.instruction_calls.end()) {
                    const auto& call = it->second;
                    const auto& operands = context.instruction_syntax(call.form).operands;
                    for (std::size_t i = 0; i < operands.size(); ++i) {
                        if (!call.arguments[i] || !machine::width(operands[i].type.text)) continue;
                        require(file, result, *call.arguments[i], [&] { return language(msg::machine_immediate, operands[i].id.text); });
                    }
                    return;
                }
                const auto callee = file.symbol_for(node).value();
                const auto& declaration = context.function_syntax(callee);
                if (declaration.evaluation == immediate) {
                    require(file, result, node, [&] { return language(msg::constant_call, context[callee].name); });
                    return;
                }

                const auto& call = std::get<call_expression>(file.syntax.tree[node].value);
                const auto& params = std::get<function_symbol>(context[callee].value).parameters;
                const function_body body(file, result);
                std::vector<constant_value> arguments;
                for (std::size_t i = 0; i < params.size(); ++i) {
                    if (!declaration.parameters[i].requires_constant) continue;
                    const auto& param = context[params[i]];
                    const auto argument = file.syntax.tree.argument_source(call.arguments[i]);
                    // A callback without an environment is identified by its declaration,
                    // independent of the address assigned at link time.
                    if (is_function_pointer(std::get<parameter_symbol>(param.value).type)) {
                        if (const auto id = file.symbol_for(argument); id && id->file_index == file.scope.file_index) {
                            if (const auto it = parameters.find(id->index); it != parameters.end() && std::holds_alternative<static_address>(it->second)) {
                                arguments.push_back(it->second);
                                continue;
                            }
                        }
                        std::optional<symbol_id> target;
                        if (const auto it = file.function_addresses.find(argument.index); it != file.function_addresses.end())
                            target = it->second;
                        else if (const auto it = file.closures.find(argument.index); it != file.closures.end() && it->second.captures.empty())
                            target = it->second.function;
                        if (target) {
                            context.files[target->file_index].address_arguments.insert(target->index);
                            arguments.emplace_back(static_address{target->file_index, target->index});
                            continue;
                        }
                    }
                    require(file, result, argument, [&] { return language(msg::constant_argument, param.name); });
                    arguments.push_back(body.expression_for(argument)->converted_constant());
                }
                if (!std::ranges::all_of(arguments, known)) return;
                if (declaration.evaluation == constant_capable && !runtime_call(body, node, call)) {
                    require(file, result, node, [&] { return language(msg::constant_required); }, true);
                }
                if (!arguments.empty() && !result.values.contains(node.index)) {
                    specialize(file, result, node, callee, std::move(arguments));
                }
            }

            struct required_expression {
                node_id node;
                std::optional<symbol_id> instance;
            };

            // A complete subtree is contiguous in the parser's postorder.
            // Nested calls in required expressions execute in the interpreter,
            // including the selected arms of short-circuit operators.
            void collect_member(const compilation_unit_result& file, std::size_t first, node_id root, std::optional<symbol_id> instance, std::vector<required_expression>& requests) const {
                const auto& tree = file.syntax.tree;
                if (const auto* argument = std::get_if<expression_statement>(&tree[root].value); argument && argument->requires_constant) {
                    requests.push_back({ root, instance });
                    return;
                }

                const auto start = requests.size();
                for (std::size_t i = root.index + 1; i > first;) {
                    const node_id node{ --i };
                    const auto& syntax = tree[node].value;
                    if (std::holds_alternative<unevaluated_expression>(syntax) || std::holds_alternative<layout_expression>(syntax)) {
                        while (i > first && tree.nodes[i - 1].span.offset >= tree[node].span.offset) --i;
                        continue;
                    }
                    if (const auto* block = std::get_if<block_statement>(&syntax)) {
                        if (!block->requires_constant) continue;
                    } else if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                        if (!var->requires_constant) continue;
                        const auto* init = file.expression_for(var->initializer);
                        if (init && init->type == type_symbol::reflection) continue;
                        if (init && (known(init->constant) || init->evaluated_void)) {
                            while (i > first && tree.nodes[i - 1].span.offset >= tree[node].span.offset) --i;
                            continue;
                        }
                    } else if (std::holds_alternative<call_expression>(syntax)) {
                        if (std::get<call_expression>(syntax).contract) continue;
                        if (file.instruction_calls.contains(node.index)) {
                            requests.push_back({ node, instance });
                            continue;
                        }
                        const auto id = file.symbol_for(node);
                        if (!id) continue;
                        const auto* signature = std::get_if<function_symbol>(&context[*id].value);
                        if (!signature || signature->default_inputs) continue; // Defaults are scheduled with the enclosing call.
                        const auto& invocation = std::get<call_expression>(syntax);
                        for (const auto position : std::span(invocation.evaluation_order).last(invocation.defaults_used)) {
                            const auto arg = invocation.arguments[position];
                            if (const auto helper = file.symbol_for(arg); helper && context.function_syntax(*helper).has_constant_parameters())
                                requests.push_back({ arg, instance });
                        }
                        const auto& function = context.function_syntax(*id);
                        if (function.evaluation != immediate) {
                            if (function.evaluation == constant_capable || function.has_constant_parameters()) requests.push_back({ node, instance });
                            continue;
                        }
                    } else {
                        continue;
                    }
                    requests.push_back({ node, instance });
                    while (i > first && tree.nodes[i - 1].span.offset >= tree[node].span.offset) --i;
                }
                std::ranges::reverse(std::span(requests).subspan(start));
            }

            void evaluate_required(compilation_unit_result& file, evaluation_result& result, std::span<const required_expression> requests) {
                const auto& language = file.syntax.language;
                for (const auto& [node, instance] : requests) {
                    const auto start = file.binding_diagnostics.size();
                    const auto& syntax = file.syntax.tree[node].value;
                    if (const auto* argument = std::get_if<expression_statement>(&syntax)) {
                        require(file, result, argument->expression, [&] { return language(msg::constant_required); });
                    } else if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                        require(file, result, var->initializer, [&] { return language(msg::constant_required); });
                    } else if (std::holds_alternative<block_statement>(syntax)) {
                        require(file, result, node, [&] { return language(msg::constant_block); });
                    } else {
                        check_call(file, result, node);
                    }
                    if (instance) {
                        for (auto& diagnostic : std::span(file.binding_diagnostics).subspan(start))
                            if (!diagnostic.instance) diagnostic.instance = instance;
                    }
                }
            }

            void check_runtime_storage(compilation_unit_result& source, const function_body& file, runtime_storage& storage, std::optional<node_id> instance) {
                const auto& tree = file.syntax.tree;
                std::vector<node_id> pending;
                auto enqueue = [&](node_id id) {
                    const auto* graph = file.flow_for(id);
                    if (!graph) return;
                    for (const auto& block : graph->blocks) {
                        if (!block.reachable) continue;
                        pending.insert(pending.end(), block.operations.begin(), block.operations.end());
                        if (block.yielded) pending.push_back(*block.yielded);
                        if (block.loop_exit) pending.push_back(*block.loop_exit);
                        if (const auto* jump = std::get_if<conditional_jump>(&block.terminator)) pending.push_back(jump->condition);
                        if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) pending.push_back(raised->expression);
                        if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) pending.push_back(exit->statement);
                    }
                };
                if (instance) enqueue(*instance);
                else {
                    enqueue(tree.root);
                    for (const auto root : std::get<compilation_unit>(tree[tree.root].value).members) {
                        const auto* fn = std::get_if<function_declaration>(&tree[root].value);
                        if (fn && fn->evaluation != immediate && !fn->has_constant_parameters()) enqueue(root);
                    }
                }
                // A folded read can replace the value of a projection. Taking
                // its address or assigning to it still requires the owner.
                auto requires_storage = [&](node_id place) {
                    for (;;) {
                        const auto* bound = file.expression_for(place);
                        if (!bound) return false;
                        if (storage.compiler_only(bound->constant)) return true;
                        const auto& syntax = tree[place].value;
                        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) place = group->expression;
                        else if (const auto* item = std::get_if<subscript_expression>(&syntax)) place = item->array;
                        else if (const auto* member = std::get_if<unary_expression>(&syntax)) place = member->operand;
                        else if (const auto* call = std::get_if<call_expression>(&syntax); call && bound->reference_result && !call->arguments.empty()) place = call->arguments.front();
                        else return known(bound->constant) && bound->operation && is_class_type(bound->operation->operand_type);
                    }
                };
                std::unordered_set<std::size_t> seen;
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    if (!seen.insert(node.index).second) continue;
                    const auto& syntax = tree[node].value;
                    if (const auto* write = std::get_if<assignment_expression>(&syntax); write && requires_storage(write->target)) {
                        source.binding_diagnostics.push_back({tree[write->target].span, source.syntax.language(msg::constant_frozen)});
                        continue;
                    }
                    if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == token_kind::ampersand && requires_storage(op->operand)) {
                        source.binding_diagnostics.push_back({tree[node].span, source.syntax.language(msg::constant_storage_escape)});
                        continue;
                    }
                    if (const auto* bound = file.expression_for(node); bound && (known(bound->constant) || bound->evaluated_void)) {
                        const auto* array = std::get_if<constant_array>(&bound->constant);
                        if ((array && ((*array)->descriptor || (*array)->reflection_sequence)) || contains_descriptor(context.declarations, bound->type)) {
                            source.binding_diagnostics.push_back({tree[node].span, source.syntax.language(msg::reflection_value)});
                            continue;
                        }
                        if (storage.compiler_only(bound->constant) || (tree[node].ref_prefix && requires_storage(node)))
                            source.binding_diagnostics.push_back({tree[node].span, source.syntax.language(msg::constant_storage_escape)});
                        continue;
                    }
                    if (const auto* variable = std::get_if<variable_declaration>(&syntax); variable && variable->requires_constant) continue;
                    if (std::holds_alternative<control_expression>(syntax)) {
                        enqueue(node);
                        continue;
                    }
                    if (std::holds_alternative<lambda_expression>(syntax) || std::holds_alternative<unevaluated_expression>(syntax) || std::holds_alternative<layout_expression>(syntax)) continue;
                    if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        const auto callee = file.symbol_for(node);
                        const auto* fn = callee && std::holds_alternative<function_symbol>(context[*callee].value) ? &context.function_syntax(*callee) : nullptr;
                        for (std::size_t i = 0; i < call->arguments.size(); ++i)
                            if (!fn || i >= fn->parameters.size() || !fn->parameters[i].requires_constant) pending.push_back(call->arguments[i]);
                        continue;
                    }
                    visit_children(syntax, [&](node_id child) { pending.push_back(child); });
                }
            }

            void propagate(compilation_unit_result& source, evaluation_result& result, std::size_t first, std::size_t end, std::optional<node_id> instance = {}) {
                if (!valid_source(source)) return;
                const function_body file(source, result);
                const auto& nodes = file.syntax.tree.nodes;
                runtime_storage storage;
                for (std::size_t i = first; i < end; ++i) {
                    const auto& syntax = nodes[i].value;
                    const auto* bound = file.expression_for({ i });
                    if (!bound || known(bound->constant)) continue;
                    // A consteval call in a different unit can finish only
                    // after binding. Import its value before folding parents.
                    if (const auto ref = source.constant_references.find(i);
                        ref != source.constant_references.end()) {
                        const auto id = ref->second;
                        const auto& owner = context.files[id.file_index];
                        const auto& variable = std::get<variable_symbol>(context[id].value);
                        const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                        const auto* initial = owner.expression_for(decl.initializer);
                        if (initial && known(initial->constant)) {
                            auto value = *bound;
                            value.constant = initial->converted_constant();
                            result.values.emplace(i, std::move(value));
                        }
                        continue;
                    }
                    if (source.reflection_queries.contains(i)) {
                        require(source, result, {i}, [&] { return source.syntax.language(msg::reflection_value); }, true);
                        continue;
                    }
                    const bool member = bound->operation && bound->operation->operation == token_kind::dot;
                    // A constexpr operator can produce a record after binding. Its
                    // local has no runtime slot, so also fold reads of its fields.
                    const bool record = is_native_type(member ? bound->operation->operand_type : bound->type);
                    if (std::holds_alternative<name_expression>(syntax) || (member && std::holds_alternative<qualified_name_expression>(syntax))) {
                        const auto id = file.symbol_for({ i });
                        if (!id) continue;
                        const auto& owner = context.files[id->file_index];
                        const bool local = &owner == &source;
                        if (const auto param = parameters.find(id->index); local && param != parameters.end()) {
                            auto value = *bound;
                            value.constant = member ? fold_unary(*bound->operation, param->second) : param->second;
                            result.values.emplace(i, std::move(value));
                            continue;
                        }
                        const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                        if (!var || !var->read_only || var->borrowed_field) continue;
                        const auto& decl = std::get<variable_declaration>(owner.syntax.tree[var->declaration].value);
                        if (decl.iteration_parameter || (!decl.requires_constant && (record || (var->type && mutable_contents(context.declarations, *var->type))))) continue;
                        const auto* init = local ? file.expression_for(decl.initializer) : owner.expression_for(decl.initializer);
                        if (!init || !known(init->constant)) continue;
                        if (!local && !decl.requires_constant && init->type != array_of(type_symbol::register_value)) continue;
                        auto value = *bound;
                        value.constant = member ? fold_unary(*bound->operation, init->converted_constant()) : init->converted_constant();
                        result.values.emplace(i, std::move(value));
                        continue;
                    }
                    // A projection such as table[0] may be an ordinary method.
                    // Only attempt it when its receiver has no runtime form.
                    auto frozen = [&](node_id id) {
                        const auto* input = file.expression_for(id);
                        return input && storage.compiler_only(input->constant);
                    };
                    if (const auto* call = std::get_if<call_expression>(&syntax); call && !call->arguments.empty()) {
                        auto receiver = call->arguments.front();
                        if (iteration_instruction(call->instruction)) receiver = std::get<variable_declaration>(nodes[receiver.index].value).initializer;
                        if (frozen(receiver) && file.symbol_for({i}) && bound->type != type_symbol::void_type && !bound->evaluated_void)
                            require(source, result, {i}, [&] { return source.syntax.language(msg::constant_required); }, true);
                        continue;
                    }
                    auto folded = *bound;
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        const auto* inner = file.expression_for(group->expression);
                        folded.evaluated_void = inner->evaluated_void;
                        folded.constant = inner->converted_constant();
                    } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                        auto values = std::make_shared<array_value>();
                        for (const auto element : array->elements) {
                            const auto& item = *file.expression_for(element);
                            if (!known(item.constant)) break;
                            values->elements.push_back(item.converted_constant());
                        }
                        if (values->elements.size() == array->elements.size()) folded.constant = std::move(values);
                    } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        if (!is_array_type(file.expression_for(item->array)->type)) {
                            if (frozen(item->array)) require(source, result, {i}, [&] { return source.syntax.language(msg::constant_required); }, true);
                            continue;
                        }
                        if (auto issue = array_bounds_error(context, file, nodes, *item)) {
                            source.binding_diagnostics.push_back(std::move(*issue));
                            continue;
                        }
                        folded.constant = fold_subscript(file.expression_for(item->array)->constant, file.expression_for(item->index)->converted_constant());
                    } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                        if (unary->operation == token_kind::star && frozen(unary->operand)) {
                            require(source, result, {i}, [&] { return source.syntax.language(msg::constant_required); }, true);
                            continue;
                        }
                        if (!bound->operation) continue;
                        folded.constant = fold_unary(*bound->operation, file.expression_for(unary->operand)->converted_constant(), context.declarations);
                    } else if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                        const auto left = file.expression_for(binary->left)->converted_constant();
                        const auto right = file.expression_for(binary->right)->converted_constant();
                        folded.constant = fold_binary(binary->operation, left, right, remaining_concat_bytes);
                    }
                    if (folded.evaluated_void || known(folded.constant)) result.values.emplace(i, std::move(folded));
                }
                if (!source.reflection_kinds.empty() || std::ranges::any_of(result.values, [&](const auto& entry) {
                    return storage.compiler_only(entry.second.constant) || (is_optional(entry.second.type) && contains_descriptor(context.declarations, entry.second.type));
                }))
                    check_runtime_storage(source, file, storage, instance);
            }

            // Local calls can follow any of their nested bindings. Check the
            // whole file, and keep specialization and address publication serial.
            bool independent_constants(const compilation_unit_result& file, std::span<const required_expression> requests) const {
                if (!file.constant_references.empty() || !file.evaluated.values.empty() || !file.instruction_calls.empty()) return false;
                for (const auto& [node, id] : file.bindings)
                    if (id.file_index != file.scope.file_index) return false;
                for (const auto& request : requests) {
                    // A forward reference may already have published this
                    // object's identity in the serial initializer cache.
                    if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[request.node].value)) {
                        const auto* value = file.expression_for(var->initializer);
                        if (value && (native_memory(optional_base(value->type)) || is_array_type(optional_base(value->type)))) return false;
                    }
                    if (!std::holds_alternative<call_expression>(file.syntax.tree[request.node].value)) continue;
                    const auto id = file.symbol_for(request.node);
                    if (!id || context.function_syntax(*id).has_constant_parameters()) return false;
                }
                return true;
            }

            void collect_file(const compilation_unit_result& file, std::vector<required_expression>& requests, std::span<const symbol_id> inactive_assertions) const {
                const auto& tree = file.syntax.tree;
                std::size_t first = 0;
                for (const auto root : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto* function = std::get_if<function_declaration>(&tree[root].value);
                    // A signature-only provider retains the entire syntax tree,
                    // but its local constexpr blocks have not been lowered.
                    // Discover them when the body is actually bound.
                    if (function && function->body() && !file.flow_for(root)) {
                        first = root.index + 1;
                        continue;
                    }
                    if (!function || (function->patterns.empty() && function->evaluation != immediate && !function->has_constant_parameters())) {
                        const auto instance = function && function->template_origin ? file.symbol_for(root) : std::nullopt;
                        // A retained but unreachable specialization must
                        // not replay a failed assertion in the active call.
                        if (instance && std::ranges::contains(inactive_assertions, *instance)) {
                            first = root.index + 1;
                            continue;
                        }
                        collect_member(file, first, root, instance, requests);
                        if (const auto it = file.expanded_iterations.find(root.index); it != file.expanded_iterations.end()) {
                            for (const auto& [begin, body] : it->second) collect_member(file, begin, body, instance, requests);
                        }
                    }
                    first = root.index + 1;
                }
            }

        public:
            explicit evaluator(compilation_context& context) : context(context) {
                for (const auto& file : context.files) valid.push_back(valid_source(file));
            }

            void run(std::optional<std::size_t> changed, std::size_t worker_count, std::span<const symbol_id> inactive_assertions) {
                std::vector<required_expression> requests;
                if (changed || worker_count == 1 || context.files.size() == 1) {
                    for (std::size_t i = 0; i < context.files.size(); ++i) {
                        if ((changed && *changed != i) || !valid[i]) continue;
                        auto& file = context.files[i];
                        requests.clear();
                        collect_file(file, requests, inactive_assertions);
                        evaluate_required(file, file.evaluated, requests);
                    }
                } else {
                    // Discover requests in parallel even in files with calls.
                    // Publish local values in order: an earlier caller must not
                    // see a later file's results before its turn.
                    struct file_work {
                        std::vector<required_expression> requests;
                        decltype(evaluation_result::values) values;
                        trace_entries trace;
                    };
                    std::vector<file_work> work(context.files.size());
                    for_each_file(context, worker_count, [&](std::size_t i) {
                        if (!valid[i]) return;
                        auto& file = context.files[i];
                        auto& job = work[i];
                        collect_file(file, job.requests, inactive_assertions);
                        if (job.requests.empty() || !independent_constants(file, job.requests)) return;
                        evaluator local(*this, job.trace);
                        local.evaluate_required(file, file.evaluated, job.requests);
                        job.values.swap(file.evaluated.values);
                        job.requests.clear();
                    });
                    for (std::size_t i = 0; i < context.files.size(); ++i) {
                        auto& file = context.files[i];
                        auto& job = work[i];
                        if (!job.requests.empty()) evaluate_required(file, file.evaluated, job.requests);
                        else {
                            if (!job.values.empty()) file.evaluated.values.swap(job.values);
                            for (auto& [node, steps] : job.trace) record_steps(file, node, std::move(steps));
                        }
                    }
                }
                // Instructions in one file may use an array evaluated in another.
                // Propagate only after the required values exist in every file.
                for (std::size_t i = 0; i < context.files.size(); ++i) {
                    if (changed && i != *changed) continue;
                    auto& file = context.files[i];
                    const auto& machines = file.syntax.machines;
                    if (file.evaluated.values.empty() && file.constant_references.empty() && machines.architectures.empty() && machines.instructions.empty()) continue;
                    propagate(file, file.evaluated, 0, file.syntax.tree.nodes.size());
                }
                while (!pending.empty()) {
                    const auto [id, index] = pending.front();
                    pending.pop_front();
                    if (!valid[id.file_index]) continue;
                    auto& file = context.files[id.file_index];
                    const auto& function = std::get<function_symbol>(context[id].value);
                    auto& instance = file.instances.at(function.declaration.index)[index];
                    parameters.clear();
                    std::size_t argument = 0;
                    for (const auto parameter : function.parameters) {
                        if (!std::get<parameter_symbol>(context[parameter].value).requires_constant) continue;
                        parameters.emplace(parameter.index, instance.arguments[argument++]);
                    }
                    const auto& tree = file.syntax.tree;
                    const auto root = *context.function_syntax(id).body();
                    auto first = root.index;
                    while (first && tree.nodes[first - 1].span.offset >= tree[root].span.offset) --first;
                    requests.clear();
                    const auto origin = context.function_syntax(id).template_origin ? std::optional{id} : std::nullopt;
                    collect_member(file, first, root, origin, requests);
                    if (const auto it = file.expanded_iterations.find(function.declaration.index); it != file.expanded_iterations.end()) {
                        for (const auto& [begin, body] : it->second) collect_member(file, begin, body, origin, requests);
                    }
                    evaluate_required(file, instance.evaluated, requests);
                    propagate(file, instance.evaluated, first, root.index, function.declaration);
                }
            }
        };
    }

    bool contains_evaluation_storage(const constant_value& value) {
        return runtime_storage{}.compiler_only(value);
    }

    constant_value expand_machine(const compilation_context& context, const machine_expansion& expansion, symbol_id member, std::span<const constant_value> arguments) {
        const auto& language = context.files[member.file_index].syntax.language;
        try {
            return interpreter(context, expansion).expand(member, arguments);
        } catch (exception_value raised) {
            throw std::invalid_argument(language(msg::uncaught_exception, exception_name(context, raised)));
        } catch (const evaluation_error& error) {
            throw std::invalid_argument(language(msg::machine_expansion, context[member].name, error.message));
        } catch (failure reason) {
            const auto message = reason == failure::limit ? msg::constant_limit : msg::constant_operation;
            throw std::invalid_argument(language(msg::machine_expansion, context[member].name, language(message)));
        }
    }

    constant_value evaluate_function(const compilation_context& context, symbol_id entry, std::span<const constant_value> arguments) {
        const auto& language = context.files[entry.file_index].syntax.language;
        try {
            return interpreter(context).expand(entry, arguments);
        } catch (exception_value raised) {
            throw std::invalid_argument(language(msg::uncaught_exception, exception_name(context, raised)));
        } catch (const evaluation_error& error) {
            throw std::invalid_argument(error.message);
        } catch (failure reason) {
            throw std::invalid_argument(language(reason == failure::limit ? msg::constant_limit : msg::constant_operation));
        }
    }

    constant_value template_constant(const compilation_context& context, const compilation_unit_result& file, node_id node, std::optional<symbol_id>* pending_body, const constant_iteration* iteration) {
        if (!valid_source(file)) return {};
        return probe_constant(context, file, node, pending_body, iteration);
    }

    constant_value probe_constant(const compilation_context& context, const compilation_unit_result& file, node_id node, std::optional<symbol_id>* pending_body, const constant_iteration* iteration) {
        try {
            return interpreter(context, pending_body).evaluate(file, node, {}, iteration);
        } catch (failure) {
            return {};
        } catch (const evaluation_error&) {
            return {};
        } catch (exception_value) {
            return {};
        }
    }

    static void evaluate(compilation_context& context, std::optional<std::size_t> changed, std::size_t worker_count = 0, std::span<const symbol_id> inactive_assertions = {}) {
        if (std::ranges::any_of(context.files, [](const auto& file) { return file.syntax.has_constant_evaluation || !file.instruction_calls.empty(); }))
            evaluator(context).run(changed, worker_count, inactive_assertions);
    }

    static void finish_evaluation(compilation_context& context, const analysis_functions& functions, std::size_t worker_count) {
        finish_control_flow(context, functions, worker_count);
        infer_allocations(context, functions.allocations);
    }

    void evaluate_constants(compilation_context& context, const analysis_functions& functions, std::size_t worker_count) {
        evaluate(context, {}, worker_count);
        finish_evaluation(context, functions, worker_count);
        check_memory(context, worker_count);
        check_view_lifetimes(context);
    }

    void evaluate_constants(compilation_context& context, const analysis_functions& functions, incremental_analysis& cache, std::optional<std::size_t>& changed, bool reuse_allocations, std::span<const symbol_id> inactive_assertions) {
        cache.constants.update(context, changed, [&](auto local) {
            if (local) {
                for (std::size_t i = 0; i < context.files.size(); ++i) {
                    if (i == *local) continue;
                    auto& file = context.files[i];
                    auto& previous = cache.saved[i];
                    // An independent consumer cannot change its callees' exits.
                    // Restore their final graphs, including specialized bodies.
                    file.evaluated = std::move(previous.evaluated);
                    file.evaluation_steps = std::move(previous.steps);
                    file.instances = std::move(previous.instances);
                }
            }
            evaluate(context, local, 0, inactive_assertions);
            // Replay evaluation and return diagnostics in their original order.
            finish_control_flow(context, functions, local ? 1 : 0, local);
        });
        if (!changed || !reuse_allocations) infer_allocations(context, functions.allocations);
        check_memory(context, cache, changed);
        // Constant evaluation can change the set of flows checked for a
        // view even when the function declaration itself was not rebound.
        if (cache.extension) {
            const auto scope = cache.lifetime_files(changed);
            for (std::size_t i = 0; i < context.files.size(); ++i) {
                if (scope.includes(i)) continue;
                if (cache.saved[i].instances.empty() && context.files[i].instances.empty()) continue;
                cache.extension.reset();
                break;
            }
        }
        cache.saved.clear();
        check_view_lifetimes(context, cache, changed);
    }
}
