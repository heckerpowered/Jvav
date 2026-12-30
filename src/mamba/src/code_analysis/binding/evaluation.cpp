#include <code_analysis/binding/allocation.h>
#include <code_analysis/assembly.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/binding/semantics.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/flow/lowering.h>
#include <messages.h>

#include "analysis_functions.h"
#include "file_jobs.h"
#include "incremental_analysis.h"

#include <algorithm>
#include <bit>
#include <deque>
#include <map>
#include <stdexcept>
#include <utility>

namespace mamba::detail {
    namespace {
        using enum evaluation_policy;
        using frame = std::unordered_map<std::size_t, constant_value>;

        enum class failure { dynamic, operation, limit, invalid_source };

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

        bool requires_runtime_memory(const bound_expression& bound, type_symbol result_class = type_symbol::error) {
            auto dynamic = [&](type_symbol t) { return native_memory(t) && !is_struct_type(t) && t != result_class; };
            return dynamic(bound.type) || (bound.operation && dynamic(bound.operation->operand_type));
        }

        bool valid_source(const compilation_unit_result& file) {
            if (file.syntax.has_errors()) return false;
            return std::ranges::none_of(file.binding_diagnostics, [](const auto& d) { return d.severity == diagnostic_severity::error; });
        }

        class interpreter {
            const compilation_context& context;
            const std::vector<bool>* valid = nullptr;
            const machine_expansion* expansion = nullptr;
            type_symbol result_class = type_symbol::error;
            // A script may construct several projects. Only the returned object's
            // dependency calls count, including calls made through an alias.
            using dependency_map = std::map<constant_array, std::vector<build_dependency>>;
            dependency_map* dependencies = nullptr;
            bool during_binding = false;
            std::vector<evaluation_step>* trace = nullptr;
            std::size_t steps = 100000;
            std::size_t string_bytes = 4 * 1024 * 1024;

            void tick(unsigned depth) {
                if (!steps || depth > 256) throw failure::limit;
                --steps;
            }

            constant_value binary(token_kind op, const constant_value& left, const constant_value& right) {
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

            constant_value call(const function_body& file, node_id node, const call_expression& call, frame& locals, unsigned depth,
                                const frame* outer = nullptr, const function_symbol* enclosing = nullptr) {
                const auto type = file.expression_for(node)->type;
                if (call.instruction == instruction_kind::text_as_bytes || iteration_instruction(call.instruction) ||
                    call.instruction == instruction_kind::indexed_iterator)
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
                if ((is_struct_type(type) || type == result_class) && !file.symbol_for(node)) {
                    if (context.declarations.span_pointer(type) != type_symbol::error) throw failure::dynamic;
                    auto result = std::make_shared<array_value>();
                    // A constructor starts with an argument-free receiver. Its field
                    // assignments need storage before any initializer runs.
                    if (call.uninitialized) {
                        result->elements.resize(context.declarations.native_definition(type).fields.size());
                        return result;
                    }
                    result->elements.resize(call.arguments.size());
                    for (std::size_t step = 0; step < call.arguments.size(); ++step) {
                        const auto i = call.parameter_at(step);
                        result->elements[i] = expression(file, call.arguments[i], locals, depth);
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
                if (!target || context.function_syntax(*target).external()) throw failure::dynamic;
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
                if (during_binding && (declaration.evaluation == ordinary || !declaration.patterns.empty() ||
                    !context.files[target->file_index].flow_for(function.declaration) ||
                    function.parameters.size() != call.arguments.size())) throw failure::dynamic;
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
                for (std::size_t step = 0; step < call.arguments.size(); ++step) {
                    const auto i = call.parameter_at(step);
                    // Constant frames hold values. Copying a mutable record here
                    // would discard writes to the caller's storage.
                    const auto& param = std::get<parameter_symbol>(context[function.parameters[i]].value);
                    if (is_struct_type(param.type) && (param.borrow == borrow_kind::mut ||
                        (param.borrow == borrow_kind::view && context.declarations.has_mutable_fields(param.type)))) throw failure::dynamic;
                    const auto arg = call.arguments[i];
                    const auto& tree = file.syntax.tree;
                    constant_value value;
                    if (const auto copy = tree.copied_argument(arg)) {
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
                if (dependencies && declaration.has_receiver() && (function.parameters.size() == 2 || function.parameters.size() == 3) &&
                    is_build_dependency(context[*target].name)) {
                    const auto& object = std::get<constant_array>(arguments.at(function.parameters.front().index));
                    const auto string_argument = [&](std::size_t i) {
                        return std::get<constant_string>(arguments.at(function.parameters[i].index));
                    };
                    auto& edges = (*dependencies)[object];
                    if (is_named_dependency(context[*target].name)) edges.emplace_back(named_dependency{string_argument(1), string_argument(2)});
                    else if (function.parameters.size() == 3) edges.emplace_back(git_dependency{string_argument(1), string_argument(2)});
                    else if (const auto* product = std::get_if<constant_array>(&arguments.at(function.parameters[1].index)))
                        edges.emplace_back(product_dependency{std::get<constant_string>((*product)->elements.at(0))});
                    else edges.emplace_back(local_dependency{string_argument(1)});
                    return {};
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
                auto answer = execute(owner, function.declaration, arguments, depth);
                if (!known(answer) && function.return_type != type_symbol::void_type) throw failure::operation;
                if (trace && trace->size() < 128 && known(answer)) trace->push_back({ *target, answer });
                return answer;
            }

            constant_value unary(const bound_operator& op, const constant_value& receiver) const {
                if (!op.property) return fold_unary(op, receiver);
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

            constant_value value(const function_body& file, node_id node, frame& locals, unsigned depth) {
                tick(depth);
                const auto* info = file.expression_for(node);
                if (!info || info->type == type_symbol::error) throw failure::invalid_source;
                const auto& bound = *info;
                if (during_binding && known(bound.constant)) return bound.constant;
                if (requires_runtime_memory(bound, result_class)) throw failure::dynamic;
                if (known(bound.constant) || bound.evaluated_void) return bound.constant;
                const auto& syntax = file.syntax.tree[node].value;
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
                if (const auto* array = std::get_if<array_expression>(&syntax)) {
                    auto result = std::make_shared<array_value>();
                    for (const auto element : array->elements) result->elements.push_back(expression(file, element, locals, depth + 1));
                    return result;
                }
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto array = expression(file, item->array, locals, depth + 1);
                    const auto index = expression(file, item->index, locals, depth + 1);
                    const auto base = file.expression_for(item->array)->type;
                    if (is_text(base)) {
                        if (auto result = fold_text_unit(base, array, index); known(result)) return result;
                        throw failure::operation;
                    }
                    if (auto result = fold_subscript(array, index); known(result)) return result;
                    const auto position = std::get<std::int32_t>(index);
                    const auto length = std::get<constant_array>(array)->elements.size();
                    throw evaluation_error{ file.source, file.syntax.tree[item->index].span, file.syntax.language(msg::array_bounds, std::to_string(position), std::to_string(length)) };
                }
                if (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax)) {
                    auto select = [&](const constant_value& value) {
                        auto result = value;
                        if (bound.narrowed_from != type_symbol::error) {
                            const auto& items = std::get<constant_array>(value)->elements;
                            if (items.empty()) throw empty_optional;
                            result = items.front();
                        }
                        return bound.operation && bound.operation->operation == token_kind::dot ? unary(*bound.operation, result) : result;
                    };
                    if (const auto ref = file.source.constant_references.find(node.index);
                        ref != file.source.constant_references.end()) {
                        const auto id = ref->second;
                        const auto& owner = context.files[id.file_index];
                        const auto& variable = std::get<variable_symbol>(context[id].value);
                        const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                        frame globals;
                        return expression(owner, decl.initializer, globals, depth + 1);
                    }
                    if (!file.symbol_for(node)) throw failure::dynamic;
                    const auto id = file.symbol_for(node).value();
                    const auto& owner = context.files[id.file_index];
                    if (&owner != &file.source) {
                        const auto& variable = std::get<variable_symbol>(context[id].value);
                        const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                        if (!decl.requires_constant && variable.type && mutable_contents(context.declarations, *variable.type)) throw failure::dynamic;
                        const auto* init = owner.expression_for(decl.initializer);
                        if (!init || !known(init->constant)) throw failure::invalid_source;
                        return select(init->converted_constant());
                    }
                    if (auto it = locals.find(id.index); it != locals.end()) return select(it->second);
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
                    return select(expression(file, decl.initializer, locals, depth + 1));
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    return expression(file, group->expression, locals, depth + 1);
                }
                if (const auto* op = std::get_if<unary_expression>(&syntax)) {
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
                        if (op->operation == token_kind::dot)
                            return std::make_shared<const std::string>(exception_text(context, value, static_cast<exception_property>(bound.operation->field_index)));
                        if (is_enum_type(bound.operation->exception_enum))
                            return (value.type == bound.operation->exception_enum) != (op->cast == cast_kind::negated_test);
                    }
                    auto result = unary(*bound.operation, operand);
                    if (!known(result)) throw failure::operation;
                    return result;
                }
                if (const auto* op = std::get_if<binary_expression>(&syntax)) {
                    if ((op->operation == token_kind::double_equals || op->operation == token_kind::bang_equals) &&
                        bound.operation && is_optional(bound.operation->operand_type)) {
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
                    auto result = binary(op->operation, left, right);
                    if (trace && op->expanded_fold && trace->size() < 128)
                        trace->push_back({ fold_step{ file.source.scope.file_index, node, left, right }, result });
                    return result;
                }
                if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
                    const auto& operation = file.expression_for(assign->target)->operation;
                    const auto* bits = operation && operation->bit_projection() ? &*operation : nullptr;
                    const auto storage = bits && bits->operation == token_kind::open_bracket ?
                        std::get<unary_expression>(file.syntax.tree[assign->target].value).operand : assign->target;
                    if (!file.symbol_for(storage)) throw failure::dynamic;
                    const auto id = file.symbol_for(storage).value();
                    if (!locals.contains(id.index)) throw failure::dynamic;
                    const auto& access = file.expression_for(storage)->operation;
                    if (access && is_struct_pointer(access->operand_type)) throw failure::dynamic;
                    const bool field = access && (is_machine_record(access->operand_type) || is_struct_type(access->operand_type));
                    auto next = expression(file, assign->value, locals, depth + 1);
                    auto before = field ? fold_unary(*access, locals.at(id.index)) : locals.at(id.index);
                    if (bits && bits->operation == token_kind::open_bracket)
                        before = fold_integer_cast(before, bits->result_type, bits->bit_offset);
                    if (bound.operation) next = binary(bound.operation->operation, before, next);
                    // Merge after evaluating the RHS, which can change adjacent bits or fields.
                    auto& local = locals.at(id.index);
                    if (field) {
                        const auto index = access->field_index;
                        auto updated = std::make_shared<array_value>(*std::get<constant_array>(local));
                        auto* part = &updated->elements[index];
                        if (access->storage_path) {
                            for (const auto& step : *access->storage_path) {
                                auto nested = std::make_shared<array_value>(*std::get<constant_array>(*part));
                                *part = nested;
                                part = &nested->elements.at(step.index);
                            }
                        }
                        *part = bits ? fold_bit_update(*bits, *part, next) : next;
                        if (is_machine_record(access->operand_type)) {
                            *part = field_value(context.record(access->operand_type), index, std::move(*part));
                            if (!bits) next = *part;
                        }
                        local = std::move(updated);
                    } else local = bits ? fold_bit_update(*bits, local, next) : next;
                    return assign->postfix ? before : next;
                }
                if (const auto* invocation = std::get_if<call_expression>(&syntax)) {
                    return call(file, node, *invocation, locals, depth + 1);
                }
                throw failure::dynamic;
            }

            constant_value expression(const function_body& file, node_id node, frame& locals, unsigned depth) {
                auto result = value(file, node, locals, depth);
                for (const auto& test : file.source.checks_for(node))
                    if (test.range()) check(test, [&](const auto&) -> const constant_value& { return result; });
                return file.expression_for(node)->convert(result);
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
                std::optional<exception_value> caught;
                for (;;) {
                    tick(depth);
                    const auto& block = graph.blocks[current.index];
                    try {
                        for (const auto node : block.operations) {
                            if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[node].value)) {
                                const auto& local = std::get<variable_symbol>(context[*file.symbol_for(node)].value);
                                // Descriptor uses were resolved during binding. There is no value to put in the interpreter frame.
                                if (local.type == type_symbol::reflection) continue;
                                if (local.borrowed_field) throw failure::dynamic;
                                if (std::holds_alternative<caught_value>(file.syntax.tree[var->initializer].value)) {
                                    locals[file.symbol_for(node)->index] = file.expression_for(var->initializer)->type == type_symbol::exception_type ? code(*caught) : caught.value().ordinal;
                                } else {
                                    locals[file.symbol_for(node)->index] = expression(file, var->initializer, locals, depth);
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
                            if (control) throw returned_value{ std::move(answer) };
                            return answer;
                        } else if (const auto* end = std::get_if<unreachable_terminator>(&block.terminator); end && end->trap) {
                            throw failure::operation;
                        } else {
                            return result;
                        }
                    } catch (returned_value& exit) {
                        if (control) throw;
                        return std::move(exit.value);
                    } catch (loop_jump& signal) {
                        const auto target = std::ranges::find_if(graph.loops, [&](const auto& loop) { return loop.owner.index == signal.loop.index; });
                        if (target == graph.loops.end()) throw;
                        if (signal.value && target->yields) yield(std::move(*signal.value));
                        current = signal.exits ? target->exit : target->resume;
                    } catch (exception_value raised) {
                        const auto handler = std::ranges::find_if(block.handlers, [&](const catch_target& target) {
                            return exception_pattern(context, file.source, target.pattern).contains(code(raised));
                        });
                        if (handler == block.handlers.end()) throw;
                        caught = raised;
                        current = handler->target;
                    }
                }
            }

        public:
            explicit interpreter(const compilation_context& context) : context(context), during_binding(true) {}
            interpreter(const compilation_context& context, const std::vector<bool>& valid, std::vector<evaluation_step>* trace) :
                context(context), valid(&valid), trace(trace) {}
            interpreter(const compilation_context& context, const machine_expansion& expansion) : context(context), expansion(&expansion) {}
            interpreter(const compilation_context& context, type_symbol result_class, dependency_map& dependencies) :
                context(context), result_class(result_class), dependencies(&dependencies) {}

            constant_value expand(symbol_id member, std::span<const constant_value> arguments) {
                const auto& fn = std::get<function_symbol>(context[member].value);
                frame locals;
                for (std::size_t i = 0; i < arguments.size(); ++i) {
                    locals.emplace(fn.parameters.at(i).index, arguments[i]);
                }
                if (context.function_syntax(member).is_instruction) std::get<machine_encoding>(expansion->stage).instruction(member);
                return execute(context.files[member.file_index], fn.declaration, locals, 0);
            }

            constant_value evaluate(const function_body& file, node_id node, frame locals) {
                if (std::holds_alternative<block_statement>(file.syntax.tree[node].value)) return execute(file, node, locals, 0);
                return value(file, node, locals, 0);
            }
        };

        class evaluator {
            compilation_context& context;
            std::vector<bool> valid;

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
                    auto value = interpreter(context, valid, trace ? &steps : nullptr)
                        .evaluate(function_body(file, result), node, parameters);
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
                if (instance_count >= 4096 || instances.size() >= 256) {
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
                    if (std::holds_alternative<noexcept_expression>(syntax) || std::holds_alternative<layout_expression>(syntax)) {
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

            void propagate(compilation_unit_result& source, evaluation_result& result, std::size_t first, std::size_t end) {
                if (!valid_source(source)) return;
                const function_body file(source, result);
                const auto& nodes = file.syntax.tree.nodes;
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
                    const bool member = bound->operation && bound->operation->operation == token_kind::dot;
                    // A constexpr operator can produce a record after binding. Its
                    // local has no runtime slot, so also fold reads of its fields.
                    const bool record = is_struct_type(member ? bound->operation->operand_type : bound->type);
                    if (!record && (native_memory(bound->type) || (bound->operation && native_memory(bound->operation->operand_type)))) continue;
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
                        if (!local && init->type != array_of(type_symbol::register_value)) continue;
                        auto value = *bound;
                        value.constant = member ? fold_unary(*bound->operation, init->converted_constant()) : init->converted_constant();
                        result.values.emplace(i, std::move(value));
                        continue;
                    }
                    // Revisit parents of late constants in postorder, without
                    // executing calls or assignments a second time.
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
                        if (!is_array_type(file.expression_for(item->array)->type)) continue;
                        if (auto issue = array_bounds_error(context, file, nodes, *item)) {
                            source.binding_diagnostics.push_back(std::move(*issue));
                            continue;
                        }
                        folded.constant = fold_subscript(file.expression_for(item->array)->constant, file.expression_for(item->index)->converted_constant());
                    } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                        if (!bound->operation) continue;
                        folded.constant = fold_unary(*bound->operation, file.expression_for(unary->operand)->converted_constant());
                    } else if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                        const auto left = file.expression_for(binary->left)->converted_constant();
                        const auto right = file.expression_for(binary->right)->converted_constant();
                        folded.constant = fold_binary(binary->operation, left, right, remaining_concat_bytes);
                    }
                    if (folded.evaluated_void || known(folded.constant)) result.values.emplace(i, std::move(folded));
                }
            }

            // Local calls can follow any of their nested bindings. Check the
            // whole file, and keep specialization and address publication serial.
            bool independent_constants(const compilation_unit_result& file, std::span<const required_expression> requests) const {
                if (!file.constant_references.empty() || !file.evaluated.values.empty() || !file.instruction_calls.empty()) return false;
                for (const auto& [node, id] : file.bindings)
                    if (id.file_index != file.scope.file_index) return false;
                for (const auto& request : requests) {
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
                    propagate(file, instance.evaluated, first, root.index);
                }
            }
        };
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

    build_result evaluate_build(const compilation_context& context, symbol_id entry, constant_value argument) {
        const auto& language = context.files[entry.file_index].syntax.language;
        const auto& function = std::get<function_symbol>(context[entry].value);
        try {
            std::map<constant_array, std::vector<build_dependency>> dependencies;
            auto value = interpreter(context, function.return_type, dependencies).expand(entry, { &argument, 1 });
            const auto& fields = std::get<constant_array>(value);
            return { fields, std::move(dependencies[fields]) };
        } catch (exception_value raised) {
            throw std::invalid_argument(language(msg::uncaught_exception, exception_name(context, raised)));
        } catch (const evaluation_error& error) {
            throw std::invalid_argument(error.message);
        } catch (failure reason) {
            throw std::invalid_argument(language(reason == failure::limit ? msg::constant_limit : msg::constant_operation));
        }
    }

    constant_value template_constant(const compilation_context& context, const compilation_unit_result& file, node_id node) {
        if (!valid_source(file)) return {};
        return probe_constant(context, file, node);
    }

    constant_value probe_constant(const compilation_context& context, const compilation_unit_result& file, node_id node) {
        try {
            return interpreter(context).evaluate(file, node, {});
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
