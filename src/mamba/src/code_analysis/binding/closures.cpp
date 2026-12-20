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
            if (is_struct_type(type)) {
                const auto& definition = declarations.native_definition(type);
                if (definition.recursive || definition.is_union) return false;
                return std::ranges::all_of(definition.fields, [&](const auto& field) { return can_capture(declarations, field.second); });
            }
            return type == boolean || is_enum_type(type) || (has_native_scalar_layout(type) && !is_pointer(type));
        }

        type_symbol parameter_type(const compilation_context& context, type_symbol type, std::size_t position) {
            if (!is_function_pointer(type)) return error;
            const auto& params = context.declarations.signature(type).parameters;
            return position < params.size() ? params[position] : error;
        }
    }

    std::vector<callable_range> callable_ranges(const file_semantics& owner, std::span<const syntax_node> nodes, std::size_t first, node_id last) {
        const auto& file = owner.file;
        std::vector<callable_range> ranges;
        const auto candidate = file.closures.lower_bound(first);
        const bool addresses = !file.function_addresses.empty() && !owner.context.overloads.empty();
        if (!addresses && (candidate == file.closures.end() || candidate->first > last.index)) return ranges;
        auto overloaded = [&](node_id node) {
            if (!addresses) return false;
            const auto it = file.function_addresses.find(node.index);
            return it != file.function_addresses.end() && !owner.context.function_overloads(it->second).empty();
        };
        std::unordered_map<std::size_t, std::pair<node_id, std::size_t>> destinations;
        for (auto i = last.index + 1; i > first;) {
            const node_id node{ --i };
            const auto& syntax = nodes[i].value;
            auto destination = [&](node_id child, std::size_t argument = 0) {
                if (child.index >= nodes.size()) return;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[child.index].value)) child = group->expression;
                if (std::holds_alternative<lambda_expression>(nodes[child.index].value) || overloaded(child))
                    destinations.emplace(child.index, std::pair{ node, argument });
            };
            const auto* lambda = std::get_if<lambda_expression>(&syntax);
            if (lambda || overloaded(node)) {
                const auto begin = lambda ? lambda->body.index + 1 - lambda->body_nodes : i;
                auto& range = ranges.emplace_back(begin, node, std::nullopt);
                if (auto found = destinations.find(i); found != destinations.end()) {
                    range.destination = found->second.first;
                    range.argument = found->second.second;
                }
                i = begin;
            } else if (const auto* variable = std::get_if<variable_declaration>(&syntax)) destination(variable->initializer);
            else if (const auto* exit = std::get_if<return_statement>(&syntax); exit && exit->expression) destination(*exit->expression);
            else if (const auto* assign = std::get_if<assignment_expression>(&syntax)) destination(assign->value);
            else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                for (std::size_t j = 0; j < call->arguments.size(); ++j) destination(call->arguments[j], j);
            }
        }
        return ranges;
    }

    type_symbol expected_callable_type(const file_semantics& owner, std::span<const syntax_node> nodes, const callable_range& range, type_symbol result) {
        const auto& file = owner.file;
        const auto& context = owner.context;
        if (!range.destination) return file.closures.contains(range.expression.index) ? result : error;
        const auto parent = *range.destination;
        const auto& syntax = nodes[parent.index].value;
        if (std::holds_alternative<return_statement>(syntax)) return result;
        if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
            const auto* value = file.expression_for(assign->target);
            return value ? value->type : error;
        }
        const auto id = file.symbol_for(parent);
        if (std::holds_alternative<variable_declaration>(syntax)) return id ? binding_type(context[*id]) : error;
        const auto& call = std::get<call_expression>(syntax);
        if (call.invoke_value && range.argument) {
            const auto* target = file.expression_for(call.arguments.front());
            return target ? parameter_type(context, target->type, range.argument - 1) : error;
        }
        if (const auto it = file.indirect_calls.find(parent.index); it != file.indirect_calls.end() && it->second.binding)
            return parameter_type(context, binding_type(context[*it->second.binding]), range.argument);
        if (!id) {
            if (call.method && range.argument) {
                const auto* receiver = file.expression_for(call.arguments.front());
                if (!receiver) return error;
                const auto record = is_struct_pointer(receiver->type) ? pointee(receiver->type) : receiver->type;
                if (!is_struct_type(record)) return error;
                for (const auto& [name, type] : context.declarations.native_definition(record).fields)
                    if (name == call.name.text(owner.source)) return parameter_type(context, type, range.argument - 1);
                return error;
            }
            if (call.invoke_value || call.method || call.instruction != instruction_kind::none) return error;
            bool ambiguous = false;
            const auto type = context.declarations.resolve(file.scope, path_name(call.name.text(owner.source)), ambiguous);
            if (ambiguous || !is_struct_type(type)) return error;
            const auto& fields = context.declarations.native_definition(type).fields;
            return range.argument < fields.size() ? fields[range.argument].second : error;
        }
        const auto* fn = std::get_if<function_symbol>(&context[*id].value);
        if (!fn) return error;
        if (call.is_trailing_lambda(range.argument))
            return fn->parameters.empty() ? error : binding_type(context[fn->parameters.back()]);
        const auto positional = call.positional_count();
        if (range.argument >= positional) {
            const auto label = call.labels[range.argument - positional].text(owner.source);
            for (auto param : fn->parameters)
                if (context[param].name == label) return binding_type(context[param]);
            return error;
        }
        return range.argument < fn->parameters.size() ? binding_type(context[fn->parameters[range.argument]]) : error;
    }

    function_signature bind_lambda_parameters(file_semantics& owner, node_id node, std::optional<function_signature> expected) {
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
            auto& type = std::get<parameter_symbol>(param.value).type;
            auto& required = signature.parameters[i];
            if (!written.type.length) {
                type = required;
                if (type == error && i < expected_arity) report(written.name, msg::lambda_context, param.name);
            } else if (required != error && type != error && type != required) {
                report(written.type, msg::lambda_parameter, param.name, declarations.spelling(type), declarations.spelling(required));
                required = error;
                continue;
            }
            if (type != error && !function_value_type(type)) {
                report(written.type, msg::function_type_invalid, written.type.text(owner.source));
                type = error;
            }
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
            if (variable && variable->alias()) report(syntax.name, msg::address_escape);
            else if (param && param->by_address()) report(syntax.name, msg::lambda_borrow, original.name);
            else if (type != error && !can_capture(declarations, type)) report(syntax.name, msg::lambda_capture, original.name, declarations.spelling(type));
        }
        return signature;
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
                effects[id.file_index].collect(file, tree.nodes, { lambda.body.index + 1 - lambda.body_nodes, lambda.declaration });
            }
        }
    }
}
