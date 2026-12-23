#include <code_analysis/binding/closures.h>
#include <code_analysis/flow/lowering.h>
#include <messages.h>

namespace mamba::detail {
    namespace {
        using enum type_symbol;

        type_symbol binding_type(const symbol& binding) {
            if (const auto* param = std::get_if<parameter_symbol>(&binding.value)) return param->type;
            if (const auto* var = std::get_if<variable_symbol>(&binding.value)) return var->type.value_or(error);
            return error;
        }

        bool can_capture(const declaration_index& declarations, type_symbol type) {
            type = optional_base(type);
            if (is_struct_type(type)) {
                const auto& definition = declarations.native_definition(type);
                // Capture fields are copied as values. A reference or a
                // hidden lifetime operation cannot be flattened into scalars.
                if (definition.recursive || definition.is_union || declarations.contains_reference(type) ||
                    declarations.indirect_result(type) || declarations.is_data_enum(type)) return false;
                return std::ranges::all_of(definition.fields, [&](const auto& field) { return can_capture(declarations, field.second); });
            }
            return type == boolean || is_enum_type(type) || (has_native_scalar_layout(type) && !is_pointer(type));
        }

        type_symbol parameter_type(const compilation_context& context, type_symbol type, std::size_t position) {
            const auto callable = context.declarations.callable_type(type);
            if (callable == error) return error;
            const auto& params = context.declarations.signature(callable).parameters;
            return position < params.size() ? params[position] : error;
        }
    }

    expression_contexts collect_destinations(const file_semantics& owner, std::span<const syntax_node> nodes, std::size_t first, node_id last) {
        const auto& file = owner.file;
        expression_contexts result;
        std::unordered_map<std::size_t, value_destination> loop_results;
        const bool addresses = !file.function_addresses.empty() && !owner.context.overloads.empty();
        auto overloaded = [&](node_id node) {
            if (!addresses) return false;
            const auto it = file.function_addresses.find(node.index);
            return it != file.function_addresses.end() && !owner.context.function_overloads(it->second).empty();
        };
        for (auto i = last.index + 1; i > first;) {
            const node_id node{ --i };
            const auto& syntax = nodes[i].value;
            auto record = [&](node_id child, value_destination destination) {
                if (child.index >= nodes.size()) return;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[child.index].value)) child = group->expression;
                const auto& value = nodes[child.index].value;
                if (std::holds_alternative<lambda_expression>(value) || overloaded(child) ||
                    std::holds_alternative<match_statement>(value) || std::holds_alternative<control_expression>(value) ||
                    std::holds_alternative<try_expression>(value) || std::holds_alternative<array_expression>(value))
                    result.values.emplace(child.index, destination);
            };
            const auto* lambda = std::get_if<lambda_expression>(&syntax);
            if (lambda || overloaded(node)) {
                const auto begin = lambda ? lambda->body.index + 1 - lambda->body_nodes : i;
                auto& range = result.callables.emplace_back(begin, node, std::nullopt);
                if (const auto found = result.values.find(i); found != result.values.end() && !found->second.array_depth) {
                    range.destination = found->second.parent;
                    range.argument = found->second.argument;
                }
                i = begin;
            } else if (const auto* variable = std::get_if<variable_declaration>(&syntax)) record(variable->initializer, { node });
            else if (const auto* exit = std::get_if<return_statement>(&syntax); exit && exit->expression) record(*exit->expression, { node });
            else if (const auto* assign = std::get_if<assignment_expression>(&syntax)) record(assign->value, { node });
            else if (const auto* binary = std::get_if<binary_expression>(&syntax); binary && binary->operation == token_kind::coalesce)
                record(binary->right, { node });
            else if (const auto* exit = std::get_if<break_statement>(&syntax); exit && exit->expression) {
                if (const auto loop = file.loop_targets.find(i); loop != file.loop_targets.end()) {
                    const auto destination = loop_results.find(loop->second.index);
                    if (destination != loop_results.end()) record(*exit->expression, destination->second);
                }
            } else if (const auto* cast = std::get_if<unary_expression>(&syntax); cast && cast->operation == token_kind::open_parenthesis &&
                     (cast->cast == cast_kind::convert || cast->cast == cast_kind::checked)) {
                auto operand = cast->operand;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[operand.index].value)) operand = group->expression;
                if (overloaded(operand) || std::holds_alternative<lambda_expression>(nodes[operand.index].value))
                    record(operand, { node });
            } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                for (std::size_t j = 0; j < call->arguments.size(); ++j) record(call->arguments[j], { node, j });
            } else if (const auto found = result.values.find(i); found != result.values.end()) {
                auto destination = found->second;
                if (const auto* choice = std::get_if<match_statement>(&syntax)) {
                    for (const auto& arm : choice->arms) record(arm.body, destination);
                    if (choice->fallback) record(*choice->fallback, destination);
                } else if (const auto* attempt = std::get_if<try_expression>(&syntax); attempt && attempt->kind == try_kind::value) {
                    record(attempt->body, destination);
                    for (const auto& arm : attempt->handlers) record(arm.body, destination);
                } else if (const auto* block = std::get_if<control_expression>(&syntax); block && block->kind == control_kind::block) {
                    for (auto site : block_results(nodes, block->statement)) record({ site }, destination);
                } else if (const auto* loop = std::get_if<control_expression>(&syntax); loop && loop->kind == control_kind::loop) {
                    loop_results.emplace(loop->statement.index, destination);
                } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                    ++destination.array_depth;
                    for (auto item : array->elements) record(item, destination);
                }
            }
        }
        return result;
    }

    type_symbol destination_type(const file_semantics& owner, std::span<const syntax_node> nodes, node_id parent, std::size_t argument, type_symbol result) {
        const auto& file = owner.file;
        const auto& context = owner.context;
        const auto& syntax = nodes[parent.index].value;
        if (std::holds_alternative<return_statement>(syntax)) return result;
        if (const auto* binary = std::get_if<binary_expression>(&syntax); binary && binary->operation == token_kind::coalesce) {
            const auto* left = file.expression_for(binary->left);
            return left && is_optional(left->type) ? element_type(left->type) : error;
        }
        if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
            const auto* value = file.expression_for(assign->target);
            return value ? value->type : error;
        }
        const auto id = file.symbol_for(parent);
        if (std::holds_alternative<variable_declaration>(syntax)) return id ? binding_type(context[*id]) : error;
        const auto& call = std::get<call_expression>(syntax);
        if (call.invoke_value && argument) {
            const auto* target = file.expression_for(call.arguments.front());
            return target ? parameter_type(context, target->type, argument - 1) : error;
        }
        if (const auto it = file.indirect_calls.find(parent.index); it != file.indirect_calls.end() && it->second.binding)
            return parameter_type(context, optional_base(binding_type(context[*it->second.binding])), argument);
        if (!id) {
            if (call.method && argument) {
                const auto* receiver = file.expression_for(call.arguments.front());
                if (!receiver) return error;
                const auto record = is_struct_pointer(receiver->type) ? pointee(receiver->type) : receiver->type;
                if (!is_native_type(record)) return error;
                for (const auto& [name, type] : context.declarations.native_definition(record).fields)
                    if (name == call.name.text(owner.source)) return parameter_type(context, optional_base(type), argument - 1);
                return error;
            }
            if (call.invoke_value || call.method || call.instruction != instruction_kind::none) return error;
            bool ambiguous = false;
            const auto type = context.declarations.resolve(file.scope, path_name(call.name.text(owner.source)), ambiguous);
            if (ambiguous || !is_native_type(type)) return error;
            const auto& fields = context.declarations.native_definition(type).fields;
            if (call.is_trailing_lambda(argument)) return fields.empty() ? error : fields.back().second;
            const auto positional = call.positional_count();
            if (argument >= positional) {
                const auto name = call.labels[argument - positional].text(owner.source);
                for (const auto& field : fields)
                    if (field.first == name) return field.second;
                return error;
            }
            return argument < fields.size() ? fields[argument].second : error;
        }
        const auto* fn = std::get_if<function_symbol>(&context[*id].value);
        if (!fn) return error;
        if (call.is_trailing_lambda(argument))
            return fn->parameters.empty() ? error : binding_type(context[fn->parameters.back()]);
        const auto positional = call.positional_count();
        if (argument >= positional) {
            const auto label = call.labels[argument - positional].text(owner.source);
            for (auto param : fn->parameters)
                if (context[param].name == label) return binding_type(context[param]);
            return error;
        }
        return argument < fn->parameters.size() ? binding_type(context[fn->parameters[argument]]) : error;
    }

    bool closure_value_type(const declaration_index& declarations, type_symbol type, bool concrete) {
        // A statically bound closure can pass a plain record directly. Keep
        // indirect returns and borrowed fields out of the callback ABI.
        return function_value_type(type) || (concrete && is_struct_type(type) && can_capture(declarations, type));
    }

    function_signature bind_lambda_parameters(file_semantics& owner, node_id node, std::optional<function_signature> expected, bool concrete) {
        auto& file = owner.file;
        const auto& context = owner.context;
        const auto& declarations = context.declarations;
        const auto& closure = file.closures.at(node.index);
        const auto& fn = std::get<function_symbol>(context[closure.function].value);
        const auto& syntax = context.function_syntax(closure.function);
        auto report = [&](source_span site, auto message, auto... args) {
            file.binding_diagnostics.push_back({ site, file.syntax.language(message, args...) });
        };
        const auto expected_arity = expected ? expected->parameters.size() : syntax.parameters.size();
        function_signature signature;
        signature.result = error;
        if (expected) {
            signature = std::move(*expected);
            if (signature.parameters.size() != syntax.parameters.size())
                report(syntax.name, msg::lambda_arity, std::to_string(signature.parameters.size()), std::to_string(syntax.parameters.size()));
        }
        signature.parameters.resize(syntax.parameters.size(), error);
        for (std::size_t i = 0; i < syntax.parameters.size(); ++i) {
            auto& param = file.symbols[fn.parameters[i].index];
            const auto& written = syntax.parameters[i];
            auto& parameter = std::get<parameter_symbol>(param.value);
            auto& type = parameter.type;
            auto& required = signature.parameters[i];
            if (!written.type.length) {
                type = required;
                if (type == error && i < expected_arity) report(written.name, msg::lambda_context, param.name);
            } else if (required != error && type != error && type != required) {
                report(written.type, msg::lambda_parameter, param.name, declarations.spelling(type), declarations.spelling(required));
                required = error;
                continue;
            }
            if (type != error && !closure_value_type(declarations, type, concrete)) {
                report(written.type, msg::function_type_invalid, written.type.text(owner.source));
                type = error;
            }
            // The callback ABI lends class arguments, including when the
            // parameter type was inferred from the destination signature.
            parameter.implicit_borrow = is_class_type(type);
            required = type;
        }
        for (const auto& capture : closure.captures) {
            const auto& original = context[capture.source];
            const auto type = binding_type(original);
            auto& copy = file.symbols[capture.parameter.index];
            copy.scalar = original.scalar;
            std::get<parameter_symbol>(copy.value).type = type;
            const auto* param = std::get_if<parameter_symbol>(&original.value);
            const auto* variable = std::get_if<variable_symbol>(&original.value);
            if ((variable && variable->alias()) || (param && param->inline_block)) report(syntax.name, msg::address_escape);
            else if (param && param->by_address()) report(syntax.name, msg::lambda_borrow, original.name);
            else if (type != error && !can_capture(declarations, type)) report(syntax.name, msg::lambda_capture, original.name, declarations.spelling(type));
        }
        return signature;
    }

    type_symbol concrete_lambda_type(file_semantics& owner, node_id node, type_symbol signature) {
        auto& context = owner.context;
        auto& declarations = context.declarations;
        const auto& closure = owner.file.closures.at(node.index);
        const auto& name = context[closure.function].name;
        if (const auto found = declarations.types.find(name); found != declarations.types.end()) return found->second;

        // The record must have its final layout before a surrounding generic
        // record is instantiated. A function-valued capture with unknown
        // producers still needs the later, flow-dependent closure layout.
        native_type record{ name, closure.function.file_index, node.index, {} };
        record.closure_environment = true;
        record.closure_signature = signature;
        record.final_ = true;
        auto append = [&](this auto& self, type_symbol type) -> bool {
            if (type == error || is_function_pointer(optional_base(type))) return false;
            if (is_struct_type(type)) {
                for (const auto& field : declarations.native_definition(type).fields)
                    if (!self(field.second)) return false;
            } else {
                record.fields.emplace_back("$" + std::to_string(record.fields.size()), type);
            }
            return true;
        };
        for (const auto& input : closure.captures) {
            const auto type = binding_type(context[input.parameter]);
            if (!can_capture(declarations, type) || !append(type)) return signature;
        }
        if (record.fields.empty()) record.fields.emplace_back("$empty", boolean);
        record.access.resize(record.fields.size(), field_access::val);
        const auto type = static_cast<type_symbol>(first_struct_type + declarations.native_types.size());
        declarations.native_types.push_back(std::move(record));
        declarations.native_types.back().layout = declarations.layout_of(type);
        declarations.types.emplace(name, type);
        return type;
    }

    void publish_closures(compilation_context& context, std::span<file_effects> effects) {
        for (auto& file : context.files) {
            auto& tree = file.syntax.tree;
            for (const auto& [index, closure] : file.closures) {
                const auto& lambda = std::get<lambda_expression>(tree.nodes[index].value);
                const auto id = closure.function;
                const auto& fn = std::get<function_symbol>(context[id].value);
                if (!file.expression_for({ index }) || fn.return_type == error) continue;
                context.functions.emplace(context[id].name, id);
                if (fn.return_type == void_type && context.function_syntax(id).expression_body) {
                    const auto last = std::get<block_statement>(tree[lambda.body].value).statements.back();
                    auto& statement = tree.nodes[last.index].value;
                    if (const auto* exit = std::get_if<return_statement>(&statement); exit && exit->expression)
                        statement = expression_statement{ *exit->expression };
                }
                lower_function(file, tree.nodes, lambda.declaration);
                effects[id.file_index].collect(context, file, tree.nodes, { lambda.body.index + 1 - lambda.body_nodes, lambda.declaration });
            }
        }
    }
}
