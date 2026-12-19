#include <code_analysis/binding/semantics.h>
#include <messages.h>

#include <code_analysis/binding/operators.h>

#include <algorithm>
#include <limits>
#include <utility>
#include <variant>

namespace mamba::detail {
    namespace {
        using enum type_symbol;
        using enum value_category;

        // The positive magnitude in -2147483648 cannot itself fit in int.
        constexpr auto minimum_magnitude = std::uint64_t{ 1 } << 31;

        class semantic_binder {
        public:
            semantic_binder(file_semantics& target, std::span<const syntax_node> nodes) :
                context(target.context), file(target.file), language(file.syntax.language), source(target.source), nodes(nodes),
                remaining_concat_bytes(target.remaining_concat_bytes) {}

            void bind(member_range member) {
                const auto& root = nodes[member.root.index];
                if (std::holds_alternative<function_declaration>(root.value)) {
                    const auto id = file.symbol_for(member.root);
                    if (!id) return; // Missing function name during syntax recovery.
                    return_type = std::get<function_symbol>(context[*id].value).return_type;
                }

                // The parser appends a parent after all of its children. This
                // order also puts each initializer before the variable it defines.
                for (std::size_t index = member.first; index <= member.root.index; ++index) {
                    const node_id node{ index };
                    const auto& value = nodes[index].value;
                    if (auto expression = bind_expression(node, value)) {
                        file.expressions[index] = std::move(expression);
                    } else {
                        check_statement(node, value);
                    }
                }
            }

        private:
            const compilation_context& context;
            compilation_unit_result& file;
            const language_pack& language;
            std::string_view source;
            std::span<const syntax_node> nodes;
            std::size_t& remaining_concat_bytes;
            std::optional<type_symbol> return_type;

            std::string_view spelling(type_symbol type) const { return context.declarations.spelling(type); }

            bound_expression& expression(node_id node) {
                return file.expressions.at(node.index).value();
            }

            void report(node_id node, std::string message) {
                file.binding_diagnostics.push_back({ nodes[node.index].span, std::move(message) });
            }

            void report_invalid_operator(source_span span, type_symbol left, std::optional<type_symbol> right = std::nullopt) {
                auto message = right ? language(msg::binary_operator, span.text(source), spelling(left), spelling(*right))
                                     : language(msg::unary_operator, span.text(source), spelling(left));
                file.binding_diagnostics.push_back({ span, std::move(message) });
            }

            struct argument_position {
                std::size_t number;
            };

            bool require_type(node_id node, type_symbol expected, std::variant<message_id<0>, argument_position> role) {
                auto& value = expression(node);
                if (value.type == error || expected == error) return false;

                const auto conversion = conversion_to(value.type, expected);
                if (!conversion) {
                    if (const auto* argument = std::get_if<argument_position>(&role)) {
                        report(node, language(msg::argument_type, std::to_string(argument->number), spelling(expected), spelling(value.type)));
                    } else {
                        const auto description = language(std::get<message_id<0>>(role));
                        report(node, language(msg::type_mismatch, description, spelling(expected), spelling(value.type)));
                    }
                    return false;
                }
                value.conversion = *conversion;
                return true;
            }

            void check_statement(node_id node, const syntax_value& statement) {
                if (const auto* variable = std::get_if<variable_declaration>(&statement)) {
                    check_variable(node, *variable);
                } else if (const auto* branch = std::get_if<if_statement>(&statement)) {
                    require_type(branch->condition, boolean, msg::if_condition);
                } else if (const auto* loop = std::get_if<while_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::while_condition);
                } else if (const auto* loop = std::get_if<do_while_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::do_condition);
                } else if (const auto* loop = std::get_if<for_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::for_condition);
                } else if (const auto* jump = std::get_if<return_statement>(&statement)) {
                    check_return(node, *jump);
                }
            }

            void check_variable(node_id node, const variable_declaration& declaration) {
                const auto id = file.symbol_for(node);
                if (!id) return;

                auto& variable = std::get<variable_symbol>(file.symbols[id->index].value);
                if (!variable.type) {
                    variable.type = expression(declaration.initializer).type;
                }
                if (*variable.type == void_type) {
                    report(node, language(msg::void_variable));
                    variable.type = error;
                    return;
                }
                require_type(declaration.initializer, *variable.type, msg::initializer);
            }

            void check_return(node_id node, const return_statement& jump) {
                if (!return_type) {
                    report(node, language(msg::outside_function));
                    return;
                }
                if (*return_type == error) return;

                if (*return_type == void_type) {
                    if (jump.expression) report(node, language(msg::void_return));
                } else if (!jump.expression) {
                    report(node, language(msg::missing_result, spelling(*return_type)));
                } else {
                    require_type(*jump.expression, *return_type, msg::return_value);
                }
            }

            std::optional<bound_expression> bind_expression(node_id node, const syntax_value& value) {
                if (const auto* literal = std::get_if<literal_expression>(&value)) return bind_literal(node, *literal);
                if (std::holds_alternative<name_expression>(value)) return bind_name(node);
                if (const auto* name = std::get_if<qualified_name_expression>(&value)) return bind_qualified_name(*name);
                if (const auto* group = std::get_if<parenthesized_expression>(&value)) {
                    const auto& inner = expression(group->expression);
                    return bound_expression{ inner.type, inner.category, inner.constant };
                }
                if (const auto* call = std::get_if<call_expression>(&value)) return bind_call(node, *call);
                if (const auto* unary = std::get_if<unary_expression>(&value)) return bind_unary_expression(*unary);
                if (const auto* binary = std::get_if<binary_expression>(&value)) return bind_binary_expression(*binary);
                if (const auto* assignment = std::get_if<assignment_expression>(&value)) return bind_assignment(*assignment);
                if (std::holds_alternative<error_expression>(value)) return bound_expression{};
                return std::nullopt;
            }

            bound_expression bind_literal(node_id node, const literal_expression& literal) {
                if (const auto* magnitude = std::get_if<std::uint64_t>(&literal.value)) {
                    if (*magnitude < minimum_magnitude) {
                        return { integer, prvalue, static_cast<std::int32_t>(*magnitude) };
                    }
                    if (*magnitude == minimum_magnitude && node.index + 1 < nodes.size()) {
                        const auto* parent = std::get_if<unary_expression>(&nodes[node.index + 1].value);
                        if (parent && parent->operation == token_kind::minus && parent->operand.index == node.index) {
                            return { integer, prvalue }; // Fold the signed value at the unary node.
                        }
                    }
                    report(node, language(msg::integer_range));
                    return {};
                }
                if (const auto* value = std::get_if<bool>(&literal.value)) {
                    return { boolean, prvalue, *value };
                }
                if (const auto* contents = std::get_if<source_span>(&literal.value)) {
                    return { string, lvalue, std::make_shared<const std::string>(contents->text(source)) };
                }
                return { string, lvalue, std::make_shared<const std::string>(std::get<std::string>(literal.value)) };
            }

            bound_expression bind_qualified_name(const qualified_name_expression& name) {
                const auto qualifier = path_name(name.qualifier.text(source));
                const auto member = name.member.text(source);
                bool ambiguous = false;
                const auto type = context.declarations.resolve(file.scope, qualifier, ambiguous);
                if (type == error) {
                    file.binding_diagnostics.push_back({ name.qualifier, language(ambiguous ? msg::ambiguous_name : msg::unknown_type, qualifier) });
                    return {};
                }
                if (member.empty()) return {};
                if (is_enum_type(type)) {
                    file.warn_qualified_name(name.qualifier, qualifier);
                    const auto& members = context.declarations.definition(type).members;
                    const auto found = std::ranges::find(members, member);
                    if (found != members.end()) return { type, prvalue, static_cast<std::int32_t>(found - members.begin()) };
                }
                file.binding_diagnostics.push_back({ name.member, language(msg::unknown_member, qualifier, member) });
                return {};
            }

            bound_expression bind_name(node_id node) {
                const auto id = file.symbol_for(node);
                if (!id) return {};

                const auto& declaration = context[*id].value;
                if (const auto* parameter = std::get_if<parameter_symbol>(&declaration)) {
                    return { parameter->type, lvalue };
                }

                const auto& variable = std::get<variable_symbol>(declaration);
                bound_expression result{ variable.type.value(), lvalue };
                if (variable.read_only && result.type != error) {
                    const auto& syntax = std::get<variable_declaration>(nodes[variable.declaration.index].value);
                    const auto& initializer = expression(syntax.initializer);
                    if (initializer.converted_type() == result.type) {
                        result.constant = initializer.converted_constant();
                    }
                }
                return result;
            }

            bound_expression bind_fence(const call_expression& call) {
                if (call.arguments.size() != 1) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, call.name.text(source), "1", std::to_string(call.arguments.size())) });
                    return {};
                }
                const auto operand = call.arguments.front();
                const auto type = expression(operand).type;
                if (type == error) return {};
                constexpr auto count = static_cast<std::size_t>(fence_order::sequentially_consistent) + 1;
                if (!is_enum_type(type) || context.declarations.definition(type).members.size() != count) {
                    report(operand, language(msg::invalid_intrinsic));
                    return {};
                }
                return { void_type, prvalue };
            }

            bound_expression bind_call(node_id node, const call_expression& call) {
                if (call.instruction == instruction_kind::fence) return bind_fence(call);
                const auto id = file.symbol_for(node);
                if (!id) return {};

                const auto& function = std::get<function_symbol>(context[*id].value);
                // Name binding has already reported arity mismatches.
                const auto count = std::min(call.arguments.size(), function.parameters.size());
                for (std::size_t i = 0; i < count; ++i) {
                    const auto& parameter = std::get<parameter_symbol>(context[function.parameters[i]].value);
                    require_type(call.arguments[i], parameter.type, argument_position{ i + 1 });
                }
                return { function.return_type, prvalue };
            }

            bound_expression bind_unary_expression(const unary_expression& unary) {
                const auto& operand = expression(unary.operand);
                if (operand.type == error) return {};

                const auto operation = bind_unary(unary.operation, operand.type);
                if (!operation) {
                    report_invalid_operator(unary.operator_span, operand.type);
                    return {};
                }
                constant_value constant = fold_unary(unary.operation, operand.constant);
                if (unary.operation == token_kind::minus && operand.type == integer) {
                    const auto* literal = std::get_if<literal_expression>(&nodes[unary.operand.index].value);
                    if (literal && std::get<std::uint64_t>(literal->value) == minimum_magnitude) {
                        constant = std::numeric_limits<std::int32_t>::min();
                    }
                }
                return { operation->result_type, prvalue, std::move(constant), operation };
            }

            bound_expression bind_binary_expression(const binary_expression& binary) {
                auto& left = expression(binary.left);
                auto& right = expression(binary.right);
                if (left.type == error || right.type == error) return {};

                const auto operation = bind_binary(binary.operation, left.type, right.type);
                if (!operation) {
                    report_invalid_operator(binary.operator_span, left.type, right.type);
                    return {};
                }
                require_type(binary.left, operation->operand_type, msg::left_operand);
                require_type(binary.right, operation->operand_type, msg::right_operand);
                auto constant = fold_binary(binary.operation, left.converted_constant(), right.converted_constant(),
                                            remaining_concat_bytes);
                return { operation->result_type, prvalue, std::move(constant), operation };
            }

            bound_expression bind_assignment(const assignment_expression& assignment) {
                const auto id = file.symbol_for(assignment.target);
                if (!id || !std::holds_alternative<name_expression>(nodes[assignment.target.index].value)) {
                    return {}; // Syntax or name binding already diagnosed the target.
                }
                const auto& target = context[*id];
                const auto* variable = std::get_if<variable_symbol>(&target.value);
                if (variable && variable->read_only) {
                    report(assignment.target, language(msg::readonly_variable, target.name));
                    return {};
                }

                const auto destination = expression(assignment.target).type;
                const auto source_type = expression(assignment.value).type;
                if (destination == error || source_type == error) return {};

                if (assignment.operation == token_kind::equals) {
                    if (!require_type(assignment.value, destination, msg::assignment)) return {};
                    return { destination, lvalue };
                }

                const auto binary = compound_operation(assignment.operation);
                const auto operation = bind_binary(binary, destination, source_type);
                if (!operation || operation->result_type != destination) {
                    report_invalid_operator(assignment.operator_span, destination, source_type);
                    return {};
                }
                require_type(assignment.value, operation->operand_type, msg::right_operand);
                return { destination, lvalue, {}, operation };
            }
        };
    } // namespace

    void file_semantics::bind(std::span<const syntax_node> nodes, member_range member) {
        if (file.expressions.size() < nodes.size()) {
            file.expressions.resize(nodes.size());
        }
        semantic_binder(*this, nodes).bind(member);
    }
} // namespace mamba::detail
