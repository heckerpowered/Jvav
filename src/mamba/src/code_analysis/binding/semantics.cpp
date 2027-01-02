#include <library_roles.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/text_members.h>
#include <code_analysis/binding/access.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/atomics.h>
#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/assembly.h>
#include <messages.h>
#include "type_constraints.h"

#include <code_analysis/binding/operators.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <variant>

namespace mamba::detail {
    std::optional<unsigned> storage_qualifiers(const symbol& binding, std::span<const syntax_node> nodes) {
        if (const auto* var = std::get_if<variable_symbol>(&binding.value)) {
            if (var->declaration.index >= nodes.size()) return {};
            const auto* decl = std::get_if<variable_declaration>(&nodes[var->declaration.index].value);
            if (!decl || decl->requires_constant) return {};
            return var->read_only;
        }
        const auto* param = std::get_if<parameter_symbol>(&binding.value);
        if (!param || param->requires_constant) return {};
        return param->view_type || param->borrowed_handle() || param->borrow != borrow_kind::mut;
    }

    // Streaming binding sees local declarations while the parser still owns
    // the node buffer. Use that buffer until the complete tree is published.
    static const function_declaration& function_syntax_at(const compilation_context& context, const compilation_unit_result& file, std::span<const syntax_node> nodes, symbol_id id) {
        if (&context.files[id.file_index] != &file || !file.syntax.tree.nodes.empty()) return context.function_syntax(id);
        const auto declaration = std::get<function_symbol>(context[id].value).declaration;
        return std::get<function_declaration>(nodes[declaration.index].value);
    }

    enum class path_access { writable, read_only, view };

    static path_access access_path(const compilation_context& context, const compilation_unit_result& file, std::span<const syntax_node> nodes, node_id root) {
        std::vector<node_id> alternatives;
        auto path = [&](node_id node) {
            for (;;) {
                const auto& syntax = (node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node]).value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    node = group->expression;
                    continue;
                }
                if (const auto* member = std::get_if<unary_expression>(&syntax)) {
                    if (member->operation == token_kind::star) {
                        const auto* operand = file.expression_for(member->operand);
                        return operand && is_pointer(operand->type) && points_to_const(operand->type)
                            ? path_access::read_only : path_access::writable;
                    }
                    if (member->operation != token_kind::dot && member->operation != token_kind::unwrap &&
                        member->operation != token_kind::safe_unwrap && member->operation != token_kind::safe_chain &&
                        member->operation != token_kind::open_parenthesis && !member->payload_index && !member->case_projection)
                        return path_access::writable;
                    node = member->operand;
                    continue;
                }
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    if (const auto* base = file.expression_for(item->array)) {
                        const auto ptr = is_pointer(base->type) ? base->type : context.declarations.span_pointer(base->type);
                        if (ptr != type_symbol::error && points_to_const(ptr)) return path_access::read_only;
                    }
                    node = item->array;
                    continue;
                }
                if (visit_alternatives(file, node, syntax, [&](node_id value) { alternatives.push_back(value); }))
                    return path_access::writable;
                if (file.constant_references.contains(node.index)) return path_access::view;
                const auto id = file.binding_for(node);
                if (!id) return path_access::writable;
                if (const auto* param = std::get_if<parameter_symbol>(&context[*id].value)) {
                    if (param->requires_constant && (is_array_type(optional_base(param->type)) || is_class_type(optional_base(param->type)))) return path_access::view;
                    const auto& decl = function_syntax_at(context, file, nodes, param->function);
                    if (decl.has_receiver() && context[*id].name == "this")
                        return decl.receiver_access == borrow_kind::view ? path_access::view : path_access::writable;
                    if (param->borrow == borrow_kind::view && !param->reference) return path_access::view;
                    // A receiver closure refers to the handle. Its identity stays
                    // fixed while configuration can update the object's var fields.
                    if (decl.is_lambda && param->borrowed_handle() && !param->view_type && context[*id].name == "this")
                        return path_access::writable;
                    return param->borrow == borrow_kind::mut ? path_access::writable : path_access::read_only;
                }
                if (const auto* var = std::get_if<variable_symbol>(&context[*id].value)) {
                    if (var->restricted_view) return path_access::view;
                    return var->read_only_path ? path_access::read_only : path_access::writable;
                }
                return function_syntax_at(context, file, nodes, *id).result_reference == borrow_kind::view ? path_access::read_only : path_access::writable;
            }
        };
        auto result = path(root);
        while (!alternatives.empty() && result != path_access::view) {
            const auto node = alternatives.back();
            alternatives.pop_back();
            const auto* value = file.expression_for(node);
            if (value && !value->noreturn) result = std::max(result, path(node));
        }
        return result;
    }

    std::optional<unsigned> storage_qualifiers(const compilation_context& context, const compilation_unit_result& file, std::span<const syntax_node> nodes, node_id node, bool writing_bits) {
        auto bound = [&](node_id id) { return id.index < file.expressions.size() && file.expressions[id.index].has_value(); };
        if (!bound(node)) return {};
        const auto& projection = file.expressions[node.index]->operation;
        if (projection && projection->bit_projection()) {
            if (!writing_bits) return {};
            if (projection->mapped_access == field_access::val) return 1;
            if (projection->operation == token_kind::open_bracket) {
                const auto& syntax = (node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node]).value;
                const auto base = std::get<unary_expression>(syntax).operand;
                return storage_qualifiers(context, file, nodes, base);
            }
        }
        auto place = [&](node_id operand) { return storage_qualifiers(context, file, nodes, operand); };
        auto named_place = [&]() -> std::optional<unsigned> {
            const auto id = file.binding_for(node);
            if (!id) return {};
            return storage_qualifiers(context[*id], nodes);
        };
        const auto& syntax = (node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node]).value;
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return place(group->expression);
        if (const auto* op = std::get_if<unary_expression>(&syntax); op && (op->operation == token_kind::safe_unwrap || op->operation == token_kind::unwrap))
            return place(op->operand);
        if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == token_kind::star) {
            if (!bound(op->operand)) return {};
            return qualifiers(file.expressions[op->operand.index]->type);
        }
        if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
            if (!bound(item->array)) return {};
            const auto type = file.expressions[item->array.index]->type;
            if (is_fixed_array(type)) return place(item->array);
            if (is_array_type(type)) {
                // A fixed binding owns a shared handle. A view also restricts its elements.
                return !scalar_array_element(element_type(type)) || access_path(context, file, nodes, item->array) == path_access::view;
            }
            if (is_pointer(type)) return qualifiers(type);
            if (const auto ptr = context.declarations.span_pointer(type); ptr != type_symbol::error) return qualifiers(ptr);
        }
        if (file.expressions[node.index]->reference_result) {
            const auto id = file.symbol_for(node);
            if (id) return function_syntax_at(context, file, nodes, *id).result_reference == borrow_kind::view;
        }
        const auto& access = file.expressions[node.index]->operation;
        if (access && access->operation == token_kind::dot) {
            const auto receiver = access->operand_type;
            const auto record = is_struct_pointer(receiver) ? pointee(receiver) : receiver;
            if (is_class_type(record)) {
                const auto& definition = context.declarations.native_definition(record);
                if (definition.cpp_object) return {};
                const auto field = access->mapped_access ? *access->mapped_access : definition.access.at(access->field_index);
                if (field == field_access::mut_var) return 0;
                return field == field_access::val || access_path(context, file, nodes, node) != path_access::writable;
            }
            if (!is_struct_type(record)) return {};
            std::optional<unsigned> cv;
            if (is_struct_pointer(receiver)) cv = qualifiers(receiver);
            else if (const auto* member = std::get_if<unary_expression>(&syntax)) cv = place(member->operand);
            else cv = named_place();
            if (!cv) return {};
            switch (access->mapped_access ? *access->mapped_access : context.declarations.native_definition(record).access.at(access->field_index)) {
                case field_access::ref:
                case field_access::val: *cv |= 1; break;
                case field_access::mut_ref:
                case field_access::var: break;
                case field_access::mut_var: *cv &= ~1u; break;
            }
            return cv;
        }
        if (!std::holds_alternative<name_expression>(syntax)) return {};
        return named_place();
    }

    static bool literal_argument(const compilation_context& context, const compilation_unit_result& file, node_id node) {
        const auto& tree = file.syntax.tree;
        while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
        const auto& syntax = tree[node].value;
        if (const auto* literal = std::get_if<literal_expression>(&syntax)) return literal->written;
        if (std::holds_alternative<null_expression>(syntax)) return true;
        if (!std::holds_alternative<name_expression>(syntax)) return false;
        const auto id = file.binding_for(node);
        const auto* param = id ? std::get_if<parameter_symbol>(&context[*id].value) : nullptr;
        return param && param->origin == argument_origin::literal;
    }

    static bool mutable_adapter(const compilation_context& context, const syntax_node& syntax, const bound_expression& value) {
        return !value.designates_storage() && is_struct_type(value.type) &&
            std::holds_alternative<call_expression>(syntax.value) &&
            std::ranges::contains(context.declarations.native_definition(value.type).access, field_access::mut_ref);
    }

    argument_origin forwarding_origin(const compilation_context& context, const compilation_unit_result& file, node_id node) {
        const auto& tree = file.syntax.tree;
        const auto* value = file.expression_for(node);
        if (!value || value->type == type_symbol::error || tree[node].move_prefix ||
            context.declarations.deferred_result(value->type) != type_symbol::error) return argument_origin::ordinary;
        if (literal_argument(context, file, node)) return argument_origin::literal;
        if (value->scalar || (!native_field_type(value->type) && !is_fixed_array(value->type) && !is_string_view(value->type)))
            return argument_origin::ordinary;
        while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) {
            node = group->expression;
            if (tree[node].move_prefix) return argument_origin::ordinary;
        }
        if (std::holds_alternative<name_expression>(tree[node].value)) {
            if (const auto id = file.symbol_for(node)) {
                const auto* param = std::get_if<parameter_symbol>(&context[*id].value);
                if (param && (param->origin == argument_origin::temporary || param->origin == argument_origin::adapter)) return param->origin;
            }
        }
        if (is_class_type(value->type))
            return access_path(context, file, tree.nodes, node) == path_access::writable ? argument_origin::writable : argument_origin::read_only;
        const auto cv = storage_qualifiers(context, file, tree.nodes, node);
        // A val array can lend its elements without lending its handle for replacement.
        if (is_array_type(value->type) && cv == 1 && access_path(context, file, tree.nodes, node) != path_access::view)
            return argument_origin::ordinary;
        if (cv && !(*cv & 2)) return *cv ? argument_origin::read_only : argument_origin::writable;
        if (!cv && mutable_adapter(context, tree[node], *value)) return argument_origin::adapter;
        return argument_origin::temporary;
    }

    // Follow immutable bindings and constant indices to the selected row.
    // Its length can be known even when an element is a run-time value.
    std::optional<std::size_t> known_length(const compilation_context& context, const function_body& file, std::span<const syntax_node> nodes, node_id array) {
        std::vector<std::size_t> indices;
        for (;;) {
            const auto& syntax = nodes[array.index].value;
            const auto& value = *file.expression_for(array);
            if (const auto* op = std::get_if<unary_expression>(&syntax); op &&
                (op->operation == token_kind::unwrap || op->operation == token_kind::safe_unwrap)) {
                array = op->operand;
                continue;
            }
            if (!std::holds_alternative<std::monostate>(value.constant)) {
                const auto* known = &value.constant;
                auto type = value.type;
                auto index = indices.rbegin();
                for (;;) {
                    if (const auto* text = std::get_if<constant_string>(known); text && index == indices.rend())
                        return (*text)->size() / stride(text_unit(type));
                    const auto* items = std::get_if<constant_array>(known);
                    if (!items) return std::nullopt;
                    if (is_optional(type)) {
                        // The zero or one entry of an optional describes
                        // presence. Only its payload can supply the length.
                        if ((*items)->elements.empty()) return std::nullopt;
                        known = &(*items)->elements.front();
                    } else {
                        if (!is_array_type(type)) return std::nullopt;
                        if (index == indices.rend()) return (*items)->elements.size();
                        if (*index >= (*items)->elements.size()) return std::nullopt;
                        known = &(*items)->elements[*index++];
                    }
                    type = element_type(type);
                }
            }
            if (const auto* call = std::get_if<call_expression>(&syntax); call && call->instruction == instruction_kind::array_construct && indices.empty() && call->arguments.size() == 1) {
                const auto count = file.expression_for(call->arguments.front())->converted_constant();
                if (const auto* n = std::get_if<std::int32_t>(&count); n && *n >= 0) return static_cast<std::size_t>(*n);
                if (const auto* n = std::get_if<sized_integer>(&count)) return n->low_bits();
                return std::nullopt;
            }
            if (const auto* literal = std::get_if<array_expression>(&syntax)) {
                if (indices.empty()) return literal->elements.size();
                if (indices.back() >= literal->elements.size()) return std::nullopt;
                array = literal->elements[indices.back()];
                indices.pop_back();
            } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                array = group->expression;
            } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                const auto index = file.expression_for(item->index)->converted_constant();
                const auto* position = std::get_if<std::int32_t>(&index);
                if (!position || *position < 0) return std::nullopt;
                indices.push_back(*position);
                array = item->array;
            } else {
                if (!std::holds_alternative<name_expression>(syntax)) return std::nullopt;
                const auto id = file.symbol_for(array);
                if (!id || &context.files[id->file_index] != &file.source) return std::nullopt;
                const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                if (!variable || !variable->read_only) return std::nullopt;
                array = std::get<variable_declaration>(nodes[variable->declaration.index].value).initializer;
            }
        }
    }

    std::optional<binding_diagnostic> array_bounds_error(const compilation_context& context, const function_body& file, std::span<const syntax_node> nodes, const subscript_expression& item) {
        const auto index = file.expression_for(item.index)->converted_constant();
        const auto* position = std::get_if<std::int32_t>(&index);
        if (!position) return std::nullopt;
        const auto length = known_length(context, file, nodes, item.array);
        if (!length || (*position >= 0 && static_cast<std::size_t>(*position) < *length)) return std::nullopt;
        auto issue = binding_diagnostic::at(nodes[item.index.index].span, file.syntax.language, msg::array_bounds, std::to_string(*position), std::to_string(*length));
        issue.detail = binding_diagnostic::index_range{item.index, *length};
        return issue;
    }

    static bool map_arguments(file_semantics& caller, const call_expression& call, std::size_t fixed, std::span<const parameter> parameters, auto name_at, std::vector<std::size_t>& order, bool diagnose) {
        const auto source = caller.source;
        auto& file = caller.file;
        const auto& language = file.syntax.language;
        const auto count = call.arguments.size();
        const auto receiver = static_cast<std::size_t>(call.method && fixed != 0);
        auto wrong_count = [&] {
            if (diagnose) file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, call.name.text(source),
                std::to_string(fixed - receiver), std::to_string(count - receiver)) });
            return false;
        };
        // Streaming binding only sees complete positional signatures.
        if (count < receiver + call.labels.size() + call.trailing_lambda) return wrong_count();
        const auto positional = call.positional_count();
        if (positional > fixed) return wrong_count();
        std::vector<bool> supplied(fixed);
        for (std::size_t i = 0; i < count; ++i) {
            auto index = i;
            if (call.is_trailing_lambda(i)) {
                if (fixed <= receiver || supplied[fixed - 1]) return wrong_count();
                index = fixed - 1;
            } else if (i >= positional) {
                const auto label = call.labels[i - positional];
                const auto name = label.text(source);
                index = receiver;
                while (index < fixed && name_at(index) != name) ++index;
                if (index == fixed || supplied[index]) {
                    if (!diagnose) return false;
                    file.binding_diagnostics.push_back({ label, language(index == fixed ? msg::unknown_argument : msg::duplicate_argument, name) });
                    // A replacement must leave later named arguments and the trailing lambda intact.
                    binding_diagnostic::argument_names names;
                    const auto remaining = std::span(call.labels).subspan(i - positional + 1);
                    for (auto j = receiver; j < fixed; ++j) {
                        if (supplied[j] || (call.trailing_lambda && j + 1 == fixed)) continue;
                        const auto candidate = name_at(j);
                        if (candidate.empty() || std::ranges::any_of(remaining, [&](auto other) { return other.text(source) == candidate; })) continue;
                        names.available.emplace_back(candidate);
                    }
                    file.binding_diagnostics.back().detail = std::move(names);
                    return false;
                }
            }
            supplied[index] = true;
            order.push_back(index);
        }
        for (std::size_t i = positional; i < fixed; ++i) {
            if (supplied[i]) continue;
            if (i >= parameters.size() || !parameters[i].default_value) {
                if (call.labels.empty() && std::ranges::none_of(parameters, [](const auto& p) { return p.default_value.has_value(); }))
                    return wrong_count();
                if (diagnose) file.binding_diagnostics.push_back({ call.name, language(msg::missing_argument, name_at(i)) });
                return false;
            }
            order.push_back(i);
        }
        return true;
    }

    // Map source arguments to parameters without changing the call.
    // Only the chosen overload can reorder arguments or evaluate defaults.
    bool file_semantics::argument_order(const call_expression& call, symbol_id id, std::vector<std::size_t>& order, bool diagnose) {
        const auto& fn = std::get<function_symbol>(context[id].value);
        const auto fixed = fn.parameters.size() - fn.variadic;
        const auto count = call.arguments.size();
        const auto& owner = context.files[id.file_index];
        if (call.labels.empty() && (count == fixed || (fn.variadic && count >= fixed))) return true;
        const auto parameters = owner.syntax.tree.nodes.empty() ? std::span<const parameter>{} :
            std::span<const parameter>(context.function_syntax(id).parameters);
        std::vector<parameter> inherited;
        if (!fn.inherited_defaults.empty()) {
            inherited.assign(parameters.begin(), parameters.end());
            for (const auto [i, parent] : fn.inherited_defaults)
                inherited[i].default_value = context.function_syntax(parent).parameters.at(i).default_value;
        }
        return map_arguments(*this, call, fixed, inherited.empty() ? parameters : std::span<const parameter>(inherited), [&](std::size_t i) -> std::string_view {
            return context[fn.parameters[i]].name;
        }, order, diagnose);
    }

    namespace {
        using enum type_symbol;
        using enum value_category;

        // The positive magnitude in -2147483648 cannot itself fit in int.
        constexpr auto minimum_magnitude = std::uint64_t{ 1 } << 31;

        bound_expression literal_value(std::span<const syntax_node> nodes, std::string_view source, node_id node, const literal_expression& literal) {
            if (literal.c_string) {
                const auto unit = literal.string_width == 8 ? char8 : literal.string_width == 16 ? char16 : char32;
                return { pointer_to(unit, 1), prvalue, std::make_shared<const std::string>(std::get<std::string>(literal.value)) };
            }
            if (const auto* ch = std::get_if<character_value>(&literal.value)) {
                const auto type = type_of(literal);
                return { type, prvalue, sized_integer{ type, std::to_string(ch->unit) } };
            }
            if (const auto* value = std::get_if<float>(&literal.value)) return { single, prvalue, *value };
            if (const auto* value = std::get_if<double>(&literal.value)) return { real, prvalue, *value };
            if (const auto* reg = std::get_if<register_literal>(&literal.value)) return { register_value, prvalue, *reg };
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
            }
            if (std::holds_alternative<std::uint64_t>(literal.value) || std::holds_alternative<wide_integer_literal>(literal.value)) {
                return bind_large_integer(nodes[node.index].span.text(source));
            }
            if (const auto* value = std::get_if<bool>(&literal.value)) {
                return { boolean, prvalue, *value };
            }
            if (const auto* contents = std::get_if<source_span>(&literal.value)) {
                return { string, lvalue, std::make_shared<const std::string>(contents->text(source)) };
            }
            return { type_of(literal), lvalue, std::make_shared<const std::string>(std::get<std::string>(literal.value)) };
        }

        // A closed literal has no callable destinations, flow refinements or
        // dependencies. Only commit when ordinary binding would accept the
        // exact integer value without consulting an overload or diagnosing it.
        bool bind_integer_constant(compilation_unit_result& file, std::span<const syntax_node> nodes, member_range member) {
            const auto* declaration = std::get_if<variable_declaration>(&nodes[member.root.index].value);
            if (!declaration || !declaration->requires_constant || declaration->explicit_alias || declaration->iteration_parameter ||
                declaration->initializer.index + 1 != member.root.index) return false;
            const auto& input = nodes[member.first];
            const auto* literal = std::get_if<literal_expression>(&input.value);
            if (!literal || input.query) return false;
            const auto* value = std::get_if<std::uint64_t>(&literal->value);
            if (!value || *value > std::numeric_limits<std::int64_t>::max()) return false;

            const auto id = file.symbol_for(member.root);
            if (!id) return false;
            auto& symbol = file.symbols[id->index];
            auto& variable = std::get<variable_symbol>(symbol.value);
            const auto initializer = declaration->initializer;
            const bool negative = initializer.index != member.first;
            if (negative) {
                // The operand and the unary result are separate queryable nodes.
                // Leave the special signed minimum and contextual casts to the binder.
                const auto* unary = std::get_if<unary_expression>(&nodes[initializer.index].value);
                if (!unary || unary->operation != token_kind::minus || unary->operand.index != member.first ||
                    nodes[initializer.index].query || *value >= minimum_magnitude || variable.type.value_or(integer) != integer) return false;
            }
            const auto natural = *value < minimum_magnitude ? integer : integer_type(64);
            const auto type = variable.type.value_or(natural);
            const auto limit = integer_limit(type, "max_value");
            if (!limit || *value > limit->magnitude) return false;

            if (file.expressions.size() < nodes.size()) file.expressions.resize(nodes.size());
            auto& bound = file.expressions[initializer.index].emplace();
            bound.type = type;
            if (negative) {
                auto& operand = file.expressions[member.first].emplace();
                operand.type = integer;
                operand.constant = static_cast<std::int32_t>(*value);
                bound.operation = bind_unary(token_kind::minus, integer);
                bound.constant = fold_unary(*bound.operation, operand.constant);
            } else if (type == integer) bound.constant = static_cast<std::int32_t>(*value);
            else bound.constant = sized_integer{ type, std::to_string(*value) };
            // A contextual fit changes the literal type. A same-type
            // initializer records an identity conversion in require_type.
            if (type == natural) bound.apply_conversion(implicit_conversion::identity, type);
            if (!variable.type) {
                variable.type = type;
                symbol.scalar.reset();
            }
            return true;
        }

        struct return_site {
            node_id node;
            type_symbol type;
            std::optional<std::size_t> scalar;
        };

        bool software_float(const declaration_index& types, type_symbol type) {
            return is_struct_type(type) && types.floating_format(type).has_value();
        }

        bool bitfloat_conversion(const declaration_index& types, type_symbol from, type_symbol to) {
            if (from == to) return false;
            return (software_float(types, from) && (is_integer(to) || types.floating_format(to))) ||
                   (software_float(types, to) && (is_integer(from) || is_floating(from)));
        }

        // A larger encoding can still have fewer precision bits or a
        // narrower exponent range. Check both before permitting promotion.
        bool lossless_bitfloat(const declaration_index& types, type_symbol from, type_symbol to,
                               const constant_value& value = {}) {
            if (!bitfloat_conversion(types, from, to)) return false;
            const auto dst = types.floating_format(to);
            if (!dst) return false;
            const auto precision = dst->width - dst->exponent;
            const auto maximum = (std::int64_t{1} << (dst->exponent - 1)) - 1;
            if (const auto src = types.floating_format(from)) {
                if (src->exponent <= dst->exponent && src->width - src->exponent <= precision) return true;
                if (!is_floating(from)) return false;
                double x;
                if (const auto* number = std::get_if<float>(&value)) x = *number;
                else if (const auto* number = std::get_if<double>(&value)) x = *number;
                else return false;
                if (!std::isfinite(x) || x == 0) return true;
                int exponent;
                const auto mantissa = static_cast<std::uint64_t>(std::ldexp(std::frexp(std::abs(x), &exponent), 53));
                const auto bits = 53 - std::countr_zero(mantissa);
                return exponent - 1 <= maximum && bits <= precision && exponent - bits >= 2 - maximum - precision;
            }
            const auto width = static_cast<int>(integer_width(from)) - !is_unsigned_integer(from);
            if (width <= precision && static_cast<int>(integer_width(from)) - 1 <= maximum) return true;
            std::uint64_t magnitude;
            if (const auto* n = std::get_if<std::int32_t>(&value)) magnitude = std::abs(static_cast<std::int64_t>(*n));
            else if (const auto* n = std::get_if<sized_integer>(&value); n && integer_width(from) <= 64) {
                magnitude = n->low_bits();
                if (n->decimal.starts_with('-')) magnitude = 0 - magnitude;
            } else return false;
            const auto bits = static_cast<int>(std::bit_width(magnitude));
            return bits - 1 <= maximum && bits - std::countr_zero(magnitude) <= precision;
        }

        // Use the type join, not the operand promotion of a particular
        // arithmetic operator. Jvav can represent e.g. uint32 and int in
        // bitint(33). A signed result needs one extra bit for an unsigned input.
        type_symbol join_results(const declaration_index& types, type_symbol a, type_symbol b) {
            if (a == b) return a;
            if (is_integer(a) && is_integer(b)) {
                const bool unsigned_result = is_unsigned_integer(a) && is_unsigned_integer(b);
                const auto bits = [&](type_symbol type) { return integer_width(type) + (!unsigned_result && is_unsigned_integer(type)); };
                return integer_type(std::max(bits(a), bits(b)), unsigned_result);
            }
            if (is_pointer(a) && is_pointer(b)) {
                const auto element = pointee(a) == pointee(b) ? pointee(a) : void_type;
                const auto common = pointer_to(element, qualifiers(a) | qualifiers(b));
                return conversion_to(a, common) && conversion_to(b, common) ? common : error;
            }
            if (lossless_bitfloat(types, a, b)) return b;
            if (lossless_bitfloat(types, b, a)) return a;
            if (value_conversion(types, a, b)) return b;
            if (value_conversion(types, b, a)) return a;
            return error;
        }

        class semantic_binder {
        public:
            semantic_binder(file_semantics& target, std::span<const syntax_node> nodes, const substitutions* bindings) :
                target(target), bindings(bindings),
                context(target.context), file(target.file), language(file.syntax.language), source(target.source), nodes(nodes),
                remaining_concat_bytes(target.remaining_concat_bytes), instruction_candidates(target.instruction_candidates) {}

            bound_expression common_return_type() {
                std::vector<return_site> sites;
                for (std::size_t i = 0; i < file.expressions.size(); ++i) {
                    const auto& value = *file.expressions[i];
                    sites.push_back({ node_id{ i }, value.type, value.scalar });
                }
                return common_result(sites);
            }

            type_symbol bind_initializer(std::optional<type_symbol> owner, substitutions& scope) {
                if (owner) {
                    const auto& record = context.declarations.native_definition(*owner);
                    const auto& tree = context.files[record.file_index].syntax.tree;
                    access_owner = std::get<native_type_declaration>(tree[node_id{ record.node_index }].value).name;
                    caller = context.find_function(method_key(record.name, constructor_name));
                    in_constructor = true;
                }
                const node_id result{ nodes.size() - 1 };
                bind_range(0, result, &scope);
                const auto* value = file.expression_for(result);
                return value ? value->type : error;
            }

            void bind(member_range member, node_id through) {
                const auto& root = nodes[member.root.index];
                bool resumable = false;
                if (std::holds_alternative<function_declaration>(root.value)) {
                    const auto id = file.symbol_for(member.root);
                    if (!id) return; // Missing function name during syntax recovery.
                    caller = id;
                    return_scalar = context[*id].scalar;
                    return_type = std::get<function_symbol>(context[*id].value).return_type;
                    const auto& function = std::get<function_declaration>(root.value);
                    resumable = function.resumable();
                    if (resumable) return_type = context.declarations.body_result(*return_type);
                    expression_body = function.expression_body;
                    result_reference = function.result_reference;
                    if (!function.extension) access_owner = function.owner;
                    in_constructor = function.constructor != constructor_kind::none && function.constructor != constructor_kind::field_defaults;
                    binding_condition = through.index != member.root.index;
                    if (function.deduce_result) {
                        deducing = *id;
                        auto& signature = std::get<function_symbol>(file.symbols[id->index].value);
                        if (signature.result == result_state::deferred) signature.result = result_state::deducing;
                    }
                    if (function.external() && function.external()->fallback) import_owner = *id;
                    // Defaults belong to the call. Their expressions are
                    // checked separately from the callee's body.
                    for (const auto& p : function.parameters)
                        if (p.default_value) member.first = std::max(member.first, p.default_value->index + 1);
                    if (function.has_receiver()) method = *id;
                    if (!function.machine_target.empty()) machine_body = &function;
                }

                bind_range(member.first, through);
                if (resumable) check_guard_scopes(member.first, through);
                if (deducing && member.root.index == through.index) finish_result(*deducing);
            }

            bool lock_guard_type(type_symbol type) const {
                type = optional_base(type);
                if (!is_struct_type(type)) return false;
                const auto& record = context.declarations.native_definition(type);
                return detail::model(context, record, "handle_policy") == "guard";
            }

            // Nodes are in postorder. A guard lives from the end of its
            // initializer to the end of its enclosing block, including inner blocks.
            void check_guard_scopes(std::size_t begin, node_id through) {
                std::optional<node_id> suspension;
                for (auto i = begin; i <= through.index; ++i) {
                    const auto& syntax = nodes[i].value;
                    if (const auto* op = std::get_if<unary_expression>(&syntax)) {
                        if (op->operation == token_kind::await_expression || op->operation == token_kind::yield_pause || op->operation == token_kind::yield_value)
                            suspension = node_id{ i };
                    }
                    if (!suspension) continue;
                    const auto* block = std::get_if<block_statement>(&syntax);
                    if (!block) continue;
                    for (auto statement : block->statements) {
                        if (statement.index >= suspension->index) break;
                        const auto* var = std::get_if<variable_declaration>(&nodes[statement.index].value);
                        if (!var) continue;
                        const auto* value = file.expression_for(var->initializer);
                        if (value && lock_guard_type(value->type)) {
                            report(*suspension, language(msg::lock_suspension));
                            file.binding_diagnostics.back().detail = binding_diagnostic::suspended_lock{statement, *suspension, node_id{i}};
                            return;
                        }
                    }
                }
            }

            // A trial initializer has no function or persistent local symbols.
            // Introduce each local after its initializer, and restore shadowed
            // bindings when its block ends. The actual body is checked normally.
            struct initializer_local {
                std::string name;
                std::optional<bound_expression> previous;
            };

            void update_initializer_scope(substitutions& scope, std::map<std::size_t, initializer_local>& locals, node_id node) {
                const auto& syntax = nodes[node.index].value;
                if (const auto* local = std::get_if<variable_declaration>(&syntax)) {
                    const auto* input = file.expression_for(local->initializer);
                    if (!input || !local->name.length) return;
                    const std::string name(local->name.text(source));
                    auto type = input->converted_type();
                    if (local->type) {
                        bool ambiguous = false;
                        type = scope.resolve(target, path_name(local->type->text(source)), ambiguous);
                        if (ambiguous) type = error;
                    }
                    auto& saved = locals[node.index];
                    saved.name = name;
                    if (const auto it = scope.values.find(name); it != scope.values.end()) saved.previous = it->second;
                    scope.values.insert_or_assign(name, bound_expression{ type, lvalue });
                } else if (const auto* block = std::get_if<block_statement>(&syntax)) {
                    for (auto statement : std::views::reverse(block->statements)) {
                        const auto saved = locals.find(statement.index);
                        if (saved == locals.end()) continue;
                        const auto& binding = saved->second;
                        if (binding.previous) scope.values.insert_or_assign(binding.name, *binding.previous);
                        else scope.values.erase(binding.name);
                    }
                }
            }

            void bind_range(std::size_t begin, node_id through, substitutions* initializer = nullptr) {
                // Each closure has its own parameters, proofs and match subjects.
                // Analyze them once their symbols are available to this binder.
                present = present_reads(target, nodes, begin, through, type_tests);
                for (auto i = begin; i <= through.index; ++i) {
                    if (const auto* test = std::get_if<binary_expression>(&nodes[i].value); test && test->match_label)
                        match_inputs.emplace(test->right.index, test->left);
                }
                std::map<std::size_t, initializer_local> locals;
                destinations = collect_destinations(target, nodes, begin, through, return_type == void_type ? implicit_return : std::nullopt);
                auto& callables = destinations.callables;
                std::map<std::size_t, std::vector<callable_range>> deferred;
                // The parser appends a parent after all of its children. This
                // order also puts each initializer before the variable it defines.
                for (std::size_t index = begin; index <= through.index; ++index) {
                    if (!target.layout_type_ranges.empty()) {
                        const auto range = target.layout_type_ranges.find(index);
                        if (range != target.layout_type_ranges.end()) {
                            index = range->second;
                            continue;
                        }
                    }
                    if (!callables.empty() && callables.back().first == index) {
                        const auto range = callables.back();
                        callables.pop_back();
                        index = range.expression.index;
                        if (range.destination && target.templates) {
                            const auto parent = *range.destination;
                            const auto* call = std::get_if<call_expression>(&nodes[parent.index].value);
                            const bool lambda_argument = call && call->method && range.argument == 1 && call->arguments.size() == 2 &&
                                call->arguments.back().index == range.expression.index && std::holds_alternative<lambda_expression>(nodes[range.expression.index].value) &&
                                call->instruction == instruction_kind::none && call->labels.empty() && target.templates->has_interface_default(call->name.text(source));
                            if (lambda_argument || (call && call->is_trailing_lambda(range.argument) && iteration_instruction(call->instruction))) {
                                if (bind_short_block(parent, *call, range)) continue;
                                call = std::get_if<call_expression>(&nodes[parent.index].value);
                            }
                            const auto callee = file.symbol_for(parent);
                            if (call) resolve_receiver_function(parent);
                            if (call && !file.indirect_calls.contains(parent.index) && needs_callable_context(*call, callee, range.argument)) {
                                // Defer a complete argument only. Skipping a branch
                                // would also skip its siblings and their common type.
                                auto argument = call->arguments[range.argument];
                                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[argument.index].value))
                                    argument = group->expression;
                                if (argument.index == range.expression.index) {
                                    deferred[parent.index].push_back(range);
                                    index = call->arguments[range.argument].index;
                                    continue;
                                }
                            }
                        }
                        const auto bound = bind_callable(range);
                        file.expressions[index] = bound;
                        continue;
                    }
                    const node_id node{ index };
                    if (target.templates && !target.probing() &&
                        (std::holds_alternative<name_expression>(nodes[index].value) || std::holds_alternative<qualified_name_expression>(nodes[index].value)))
                        resolve_initializer(node);
                    if (const auto address = file.function_addresses.find(index); address != file.function_addresses.end())
                        resolve_result(node, address->second);
                    std::span<const callable_range> pending;
                    if (!deferred.empty() && deferred.begin()->first == index) pending = deferred.begin()->second;
                    const auto first = file.binding_diagnostics.size();
                    const auto& value = nodes[index].value;
                    if (auto expression = bind_expression(node, value, pending)) {
                        if (std::holds_alternative<call_expression>(nodes[index].value)) {
                            const auto id = file.symbol_for(node);
                            if (id && resolve_result(node, *id)) {
                                const auto& callee = context[*id];
                                expression->type = std::get<function_symbol>(callee.value).return_type;
                                expression->scalar = callee.scalar;
                            }
                        }
                        file.expressions[index] = std::move(expression);
                    } else {
                        check_statement(node, value);
                        if (initializer) update_initializer_scope(*initializer, locals, node);
                    }
                    if (!pending.empty()) deferred.erase(deferred.begin());
                    if (file.binding_diagnostics.size() > first)
                        explain_errors(node, std::span(file.binding_diagnostics).subspan(first));
                }
                for (auto index : pending_predicates) report({ index }, language(msg::predicate_context));
                for (auto index : pending_inline_arrays) report({ index }, language(msg::fixed_value));
            }

            void bind_defaults(symbol_id id) {
                const auto& fn = context.function_syntax(id);
                const auto& signature = std::get<function_symbol>(context[id].value);
                for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
                    const auto& p = fn.parameters[i];
                    if (!p.default_value) continue;
                    const auto root = *p.default_value;
                    const auto& param = context[signature.parameters[i]];
                    const auto type = std::get<parameter_symbol>(param.value).type;
                    if (p.default_from) {
                        const auto previous = signature.parameters[*p.default_from];
                        const auto& input = std::get<parameter_symbol>(context[previous].value);
                        if (input.borrow == borrow_kind::none && input.requires_constant == p.requires_constant &&
                            can_copy_default(previous, signature.parameters[i])) {
                            file.bindings.emplace(root.index, previous);
                            file.expressions[root.index] = bind_name(root);
                        }
                        continue;
                    }
                    // Fold closed expressions directly. Everything else is
                    // bound as a body in the declaration's lexical scope.
                    const auto first = root.index + 1 - p.default_nodes;
                    if (!fn.patterns.empty() && !std::holds_alternative<literal_expression>(nodes[root.index].value) &&
                        !std::holds_alternative<null_expression>(nodes[root.index].value)) continue;
                    const auto closed = std::ranges::all_of(nodes.subspan(first, p.default_nodes), [&](const auto& node) {
                        const auto& value = node.value;
                        if (const auto* path = std::get_if<qualified_name_expression>(&value)) {
                            bool ambiguous = false;
                            const auto qualifier = path_name(path->qualifier.text(source));
                            const auto type = resolve_type(qualifier, ambiguous);
                            if (integer_limit(type, path->member.text(source)) && !context.declarations.scalar(file.scope, qualifier)) return true;
                            return is_enum_type(type) && std::ranges::contains(context.declarations.definition(type).members,
                                path->member.text(source));
                        }
                        // A literal receiver can still need an extension getter
                        // (for example 30.seconds). Bind it after publication.
                        if (const auto* unary = std::get_if<unary_expression>(&value)) return unary->operation != token_kind::dot;
                        return std::holds_alternative<literal_expression>(value) || std::holds_alternative<null_expression>(value) ||
                            std::holds_alternative<parenthesized_expression>(value) || std::holds_alternative<binary_expression>(value) ||
                            std::holds_alternative<layout_expression>(value);
                    });
                    if (!closed) continue;
                    for (auto j = first; j <= root.index; ++j)
                        file.expressions[j] = bind_expression({ j }, nodes[j].value);
                    if (expression(root).type != error && expression(root).type != null_pointer &&
                        std::holds_alternative<std::monostate>(expression(root).constant)) {
                        file.expressions[root.index].reset();
                    } else if (type != error) require_type(root, type, msg::initializer, param.scalar);
                }
            }

        private:
            file_semantics& target;
            const substitutions* bindings;
            const compilation_context& context;
            compilation_unit_result& file;
            const language_pack& language;
            std::string_view source;
            std::span<const syntax_node> nodes;
            std::size_t& remaining_concat_bytes;
            const decltype(file_semantics::instruction_candidates)& instruction_candidates;
            std::optional<type_symbol> return_type;
            std::optional<std::size_t> return_scalar;
            std::optional<symbol_id> deducing;
            bool expression_body = false;
            borrow_kind result_reference = borrow_kind::none;
            std::optional<node_id> implicit_return;
            std::set<std::size_t> present;
            std::map<std::size_t, node_id> match_inputs;
            std::map<std::size_t, node_id> type_tests;
            bool binding_condition = false;
            const function_declaration* machine_body = nullptr;
            std::optional<symbol_id> caller;
            std::optional<symbol_id> method;
            source_span access_owner{};
            bool in_constructor = false;
            std::optional<symbol_id> import_owner;
            // Binding is postorder. Only an enclosing assumption can consume
            // a memory predicate, which has no runtime Boolean query.
            std::set<std::size_t> pending_predicates;
            std::set<std::size_t> pending_inline_arrays;
            expression_contexts destinations;
            std::set<std::size_t> namespace_prefixes;
            std::map<std::size_t, subscript_expression> overloaded_indices;
            struct property_target { node_id receiver; source_span name; };
            std::map<std::size_t, property_target> property_writes;

            type_symbol resolve_type(std::string_view name, bool& ambiguous) const {
                if (bindings) return bindings->resolve(target, name, ambiguous);
                return context.declarations.resolve(file.scope, name, ambiguous);
            }

            type_symbol resolve_storage(std::string_view name) const {
                bool ambiguous = false;
                if (!bindings && context.declarations.scalar(file.scope, name)) return type_symbol::error;
                if (target.templates && name.contains('<') && !function_type_spelling(name)) return target.templates->record_type(target, name, bindings, ambiguous);
                return resolve_type(name, ambiguous);
            }

            std::string spelling(type_symbol type) const {
                if (is_machine_record(type)) return context.record(type).syntax.id.text;
                if (const auto result = context.declarations.deferred_result(type); result != error) return "defer " + spelling(result);
                return context.declarations.spelling(type);
            }

            bound_expression& expression(node_id node) {
                return file.expressions.at(node.index).value();
            }

            void explain_errors(node_id node, std::span<binding_diagnostic> errors) const {
                if (bindings) {
                    const auto it = bindings->expansion_steps.find(node.index);
                    if (it != bindings->expansion_steps.end() && it->second < bindings->pack_sources.size()) {
                        for (auto& diagnostic : errors) {
                            if (!diagnostic.instance && !diagnostic.argument)
                                diagnostic.argument = bindings->pack_sources[it->second];
                        }
                    }
                }
                const auto* call = std::get_if<call_expression>(&nodes[node.index].value);
                const auto id = file.symbol_for(node);
                if (!call || !id || !std::holds_alternative<function_symbol>(context[*id].value)) return;
                // A streaming caller can see the signature before the owning
                // file has published its syntax. Such calls have no overloads.
                if (context.files[id->file_index].syntax.tree.nodes.empty()) return;
                const auto& fn = context.function_syntax(*id);
                if (!fn.owner.length && fn.machine_target.empty() && fn.patterns.empty() && !fn.template_origin &&
                    context.function_overloads(*id).empty()) return;
                for (auto& diagnostic : errors) {
                    if (!diagnostic.instance && !diagnostic.selected && diagnostic.candidates.empty())
                        diagnostic.selected = context.function_source(*id);
                }
            }

            bool require_complete(node_id node, type_symbol type) {
                if (!context.declarations.incomplete(type)) return true;
                report(node, language(msg::incomplete_structure, spelling(type)));
                return false;
            }

            void report(node_id node, std::string message, type_symbol numeric_cast = error) {
                const auto span = node.index < nodes.size() ? nodes[node.index].span : file.syntax.tree[node].span;
                binding_diagnostic diagnostic{ span, std::move(message) };
                diagnostic.numeric_cast = numeric_cast;
                file.binding_diagnostics.push_back(std::move(diagnostic));
            }

            using source_problem = binding_diagnostic::source_problem;

            void report(node_id node, message_id<0> message) {
                report(node, language(message));
                file.binding_diagnostics.back().reason = {message.first};
            }

            void report(node_id node, std::string message, source_problem::kind reason) {
                report(node, std::move(message));
                file.binding_diagnostics.back().detail = source_problem{reason, node};
            }

            void report_invalid_operator(source_span span, type_symbol left, std::optional<type_symbol> right = std::nullopt) {
                auto message = right ? language(msg::binary_operator, span.text(source), spelling(left), spelling(*right))
                                     : language(msg::unary_operator, span.text(source), spelling(left));
                file.binding_diagnostics.push_back({ span, std::move(message) });
                file.binding_diagnostics.back().detail = binding_diagnostic::invalid_operator{left, right};
            }

            struct argument_position {
                std::size_t number;
            };

            // A known integer may take the other operand's type when its
            // value fits. Keep run-time conversions range preserving.
            bool fit_constant(bound_expression& value, type_symbol target) {
                if (!is_integer(value.type) || value.type == target) return false;
                if (std::holds_alternative<std::monostate>(value.constant)) return false;
                if (is_floating(target)) {
                    const auto checked = fold_checked_cast(value.constant, target);
                    const auto* result = std::get_if<constant_array>(&checked);
                    if (!result || (*result)->elements.empty()) return false;
                    value.type = target;
                    value.constant = (*result)->elements.front();
                    return true;
                }
                if (!is_integer(target)) return false;
                auto converted = resize_integer(value.constant, target);
                if (std::holds_alternative<std::monostate>(converted)) return false;
                value.type = target;
                value.constant = std::move(converted);
                return true;
            }

            // A mixed operation already fixes the floating format. For an
            // integer whose full type is too wide, the flow pass must prove
            // exactness at this use. A constraint probe has no flow facts.
            bool needs_precision_proof(const bound_expression& value, type_symbol format) const {
                return is_floating(format) && is_integer(value.type) && integer_width(value.type) <= 64 &&
                    !conversion_to(value.type, format) && std::holds_alternative<std::monostate>(value.constant) &&
                    !machine_body && !target.probing();
            }

            std::optional<bound_operator> numeric_operation(token_kind op, const bound_expression& left, const bound_expression& right) const {
                if (needs_precision_proof(left, right.type)) return bind_binary(op, right.type, right.type);
                if (needs_precision_proof(right, left.type)) return bind_binary(op, left.type, left.type);
                return bind_binary(op, left.converted_type(), right.type);
            }

            void fit_integer_operands(bound_expression& left, bound_expression& right) {
                if (is_floating(left.type)) fit_constant(right, left.type);
                if (is_floating(right.type)) fit_constant(left, right.type);
                if (left.type == right.type || !is_integer(left.type) || !is_integer(right.type)) return;
                if (right.type == integer || std::holds_alternative<std::monostate>(left.constant)) fit_constant(right, left.type);
                if (left.type != right.type) fit_constant(left, right.type);
            }

            std::string type_name(type_symbol type, std::optional<std::size_t> scalar) const {
                return scalar ? context.declarations.scalars[*scalar].name : spelling(type);
            }

            void result_conflict(const return_site& first, const return_site& other) {
                const auto left = type_name(first.type, first.scalar);
                const auto right = type_name(other.type, other.scalar);
                binding_diagnostic issue{ nodes[other.node.index].span, language(msg::return_type_conflict, left, right) };
                issue.notes.push_back({ nodes[first.node.index].span, language(msg::return_type_source, left) });
                if (!first.scalar && !other.scalar && first.type != void_type && first.type != null_pointer && other.type != void_type)
                    issue.detail = binding_diagnostic::expected_value{other.node, first.type};
                file.binding_diagnostics.push_back(std::move(issue));
            }

            type_symbol parameter_context(node_id parent, const call_expression& call, std::size_t argument, type_symbol desired) {
                auto id = file.symbol_for(parent);
                auto constructor = error;
                if (!id && !call.invoke_value && call.instruction == instruction_kind::none) {
                    const auto path = path_name(call.name.text(source));
                    if (call.method && argument) {
                        const auto* receiver = file.expression_for(call.arguments.front());
                        if (!receiver) return error;
                        // Mirror member_receiver during inference. Only bind_call emits the checked unwrap.
                        const auto payload = optional_base(receiver->type);
                        const auto type = is_struct_pointer(payload) ? pointee(payload) : payload;
                        if (is_native_type(type)) {
                            // Keep the overload group for the argument and enum-member filters below.
                            const auto method = context.functions.find(method_key(context.declarations.native_definition(type).name, path));
                            if (method != context.functions.end()) id = method->second;
                        }
                        if (!id && call.uses_ordinary_lookup()) {
                            // Callable fields take precedence over extensions during call binding.
                            const auto field = destination_type(target, nodes, parent, argument, return_type.value_or(error));
                            if (field != error) return field;
                            bool ambiguous = false;
                            id = context.lookup_extension(file.scope, payload, receiver->scalar, path, ambiguous);
                            if (!id || ambiguous) return error;
                        }
                    } else if (!call.method && !call.assemble_fields && !call.delegation) {
                        bool ambiguous = false;
                        if (target.templates && target.templates->has_record(file.scope, path)) {
                            if (call.template_arguments.empty() && desired == error) return error;
                            // An explicit application takes precedence over the
                            // destination. Use the same template lookup as the
                            // final call, including aliases and namespaces.
                            const auto prior = file.binding_diagnostics.size();
                            type_argument applied{ error, {} };
                            constructor = target.templates->construct(target, call, bindings, applied, desired);
                            file.binding_diagnostics.erase(file.binding_diagnostics.begin() + prior, file.binding_diagnostics.end());
                            nodes = file.syntax.tree.nodes;
                        } else constructor = context.declarations.resolve(file.scope, path, ambiguous);
                        if (ambiguous || !is_native_type(constructor)) return error;
                        const auto& record = context.declarations.native_definition(constructor);
                        id = context.find_function(method_key(record.name, constructor_name));
                        if (!id) {
                            std::vector<std::size_t> order;
                            if (!map_arguments(target, call, record.fields.size(), {}, [&](std::size_t i) { return record.fields[i].first; }, order, false)) return error;
                            return record.fields[order[argument]].second;
                        }
                    }
                }
                if (!id || !std::holds_alternative<function_symbol>(context[*id].value))
                    return destination_type(target, nodes, parent, argument, return_type.value_or(error));

                // Discard only alternatives contradicted by independent inputs.
                // The unresolved argument receives the common remaining type.
                auto common = error;
                const auto group = context.function_overloads(*id);
                for (const auto callee : group.empty() ? std::span<const symbol_id>(&*id, 1) : group) {
                    const bool generic = !function_syntax_at(context, file, nodes, callee).patterns.empty();
                    if (generic && !target.templates) return error;
                    auto type = error;
                    if (generic && constructor == error) {
                        type = target.templates->parameter_context(target, call, callee, argument, bindings, desired).type;
                        nodes = file.syntax.tree.nodes;
                    } else {
                        std::vector<std::size_t> order;
                        if (!target.argument_order(call, callee, order, false)) continue;
                        const auto position = order.empty() ? argument : order[argument];
                        if (generic) {
                            const auto parameters = target.templates->method_parameters(constructor, callee);
                            nodes = file.syntax.tree.nodes;
                            if (!parameters || position >= parameters->size()) return error;
                            type = (*parameters)[position].type;
                        } else {
                            const auto& params = std::get<function_symbol>(context[callee].value).parameters;
                            if (position >= params.size()) continue;
                            if (!group.empty() && !compatible_inputs(call, argument, params, order)) continue;
                            type = std::get<parameter_symbol>(context[params[position]].value).type;
                        }
                    }
                    if (!group.empty() && type != error) {
                        const auto* entry = std::get_if<qualified_name_expression>(&nodes[call.arguments[argument].index].value);
                        if (entry && entry->contextual_enum()) {
                            const auto base = optional_base(type);
                            if (!is_enum_type(base) || !std::ranges::contains(context.declarations.definition(base).members, entry->member.text(source))) continue;
                            type = base;
                        }
                    }
                    if (type == error || (common != error && type != common)) return error;
                    common = type;
                }
                return common;
            }

            bool compatible_inputs(const call_expression& call, std::size_t missing, std::span<const symbol_id> params, const std::vector<std::size_t>& order) {
                for (std::size_t i = call.method; i < call.arguments.size(); ++i) {
                    const auto index = order.empty() ? i : order[i];
                    if (i == missing || index >= params.size()) continue;
                    const auto& param = std::get<parameter_symbol>(context[params[index]].value);
                    const auto actual = known_input(target, nodes, call.arguments[i]);
                    // Aggregate conversions and reference bindings require full binding.
                    auto primitive = [](type_symbol type) { return is_integer(type) || is_floating(type) || type == boolean; };
                    if (!primitive(actual.type) || !primitive(param.type) || param.borrow != borrow_kind::none) continue;
                    if (!argument_rank(call.arguments[i], param, false, false, actual)) return false;
                }
                return true;
            }

            type_symbol expected_value(node_id node) {
                const auto* found = destinations.destination(node);
                if (!found) return error;
                // Follow the enclosing calls until a destination is known.
                // Project that result down through the corresponding formal
                // parameters, independently of the source evaluation order.
                std::vector<value_destination> path;
                auto cursor = found;
                while (cursor) {
                    const auto parent = cursor->parent;
                    path.push_back(*cursor);
                    if (parent.index <= node.index || (!std::holds_alternative<call_expression>(nodes[parent.index].value) &&
                        !std::holds_alternative<match_statement>(nodes[parent.index].value))) break;
                    node = parent;
                    cursor = destinations.destination(node);
                }
                // Parent indices strictly increase. Each destination depends
                // only on its enclosing type, so one outside-in pass suffices.
                auto type = error;
                for (const auto& destination : std::views::reverse(path)) type = project_destination(destination, type);
                return type;
            }

            type_symbol project_destination(value_destination destination, type_symbol outer) {
                const auto [parent, argument, depth] = destination;
                const auto& syntax = nodes[parent.index].value;
                if (const auto* assign = std::get_if<assignment_expression>(&syntax); assign && assign->operation != token_kind::equals) return error;
                auto type = error;
                if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    const auto request = *call;
                    type = parameter_context(parent, request, argument, outer);
                } else if (const auto* binary = std::get_if<binary_expression>(&syntax); binary && binary->operation != token_kind::coalesce) {
                    // Shifts and pointer arithmetic have asymmetric operands.
                    // Only propagate a built-in homogeneous operand type.
                    if (is_shift(binary->operation)) return error;
                    if (binary->operation == token_kind::double_ampersand || binary->operation == token_kind::double_pipe) return boolean;
                    const auto peer = known_input(target, nodes, argument ? binary->left : binary->right).type;
                    if ((binary->operation == token_kind::double_equals || binary->operation == token_kind::bang_equals) && is_enum_type(optional_base(peer)))
                        type = optional_base(peer);
                    else if ((is_integer(peer) || is_floating(peer) || peer == boolean) && bind_binary(binary->operation, peer, peer))
                        type = peer;
                } else if (const auto* choice = std::get_if<match_statement>(&syntax)) {
                    type = outer;
                    if (type == error) {
                        std::vector<bound_expression> inputs;
                        auto include = [&](node_id arm) {
                            auto value = known_input(target, nodes, arm);
                            if (value.type != error && value.type != null_pointer && !value.noreturn) inputs.push_back(std::move(value));
                        };
                        for (const auto& arm : choice->arms) include(arm.body);
                        if (choice->fallback) include(*choice->fallback);
                        if (!inputs.empty()) type = target.common_return_type(inputs).type;
                    }
                } else type = destination_type(target, nodes, parent, argument, return_type.value_or(error));
                for (std::size_t i = 0; i < depth; ++i) {
                    type = optional_base(type);
                    if (is_array_type(type)) type = element_type(type);
                    else if (is_fixed_array(type)) type = fixed_element(type);
                    else return error;
                }
                return type;
            }

            bound_expression common_result(std::span<const return_site> sites, type_symbol expected = error) {
                if (sites.empty()) return { void_type };
                if (expected != error && expected != void_type && !is_fixed_array(expected)) return { expected };
                if (std::ranges::contains(sites, null_pointer, &return_site::type)) {
                    std::vector<return_site> present;
                    for (const auto& site : sites) if (site.type != null_pointer) present.push_back(site);
                    if (present.empty()) return { pointer_to(void_type) };
                    auto result = common_result(present);
                    if (result.type == error || conversion_to(null_pointer, result.type)) return result;
                    result.type = optional_of(result.type);
                    if (result.type == error) result_conflict(present.front(), *std::ranges::find(sites, null_pointer, &return_site::type));
                    return result;
                }
                if (target.templates && std::ranges::any_of(sites, [&](const auto& site) { return context.declarations.is_variant(site.type); })) {
                    std::vector<type_symbol> types;
                    for (auto site : sites) types.push_back(site.type);
                    const auto common = target.templates->common_enum(types);
                    if (common != error) return { common };
                }
                // Check a floating result against each original operand.
                // Merging two integral arms first can synthesize a wider
                // integer that no longer has a conversion to double.
                auto floating = std::ranges::find(sites, real, &return_site::type);
                if (floating == sites.end()) floating = std::ranges::find(sites, single, &return_site::type);
                for (auto it = sites.begin(); it != sites.end(); ++it) {
                    if (software_float(context.declarations, it->type) &&
                        (floating == sites.end() || lossless_bitfloat(context.declarations, floating->type, it->type))) floating = it;
                }
                const auto& first = floating == sites.end() ? sites.front() : *floating;
                bound_expression result{ first.type };
                result.scalar = first.scalar;
                // Prefer the common range of non-constant arms. A literal
                // such as the zero in "ready ? size : 0" need only fit that
                // range, even when it occurs before the typed operand.
                if (std::ranges::all_of(sites, [](const auto& site) { return is_integer(site.type); })) {
                    auto range = error;
                    for (const auto& site : sites) {
                        if (!std::holds_alternative<std::monostate>(expression(site.node).constant)) continue;
                        range = range == error ? site.type : join_results(context.declarations, range, site.type);
                    }
                    if (range != error) result.type = range;
                }
                for (const auto& site : sites) {
                    if (result.scalar != site.scalar) result.scalar.reset();
                    if (is_integer(site.type) && (is_integer(result.type) || is_floating(result.type))) {
                        auto& value = expression(site.node);
                        if (fit_constant(value, result.type) || needs_precision_proof(value, result.type)) continue;
                    }
                    if (lossless_bitfloat(context.declarations, site.type, result.type, expression(site.node).constant)) continue;
                    if (context.declarations.reference_conversion(site.type, result.type)) continue;
                    if (context.declarations.reference_conversion(result.type, site.type)) result.type = site.type;
                    else result.type = join_results(context.declarations, result.type, site.type);
                    if (result.type == error) {
                        const auto conflict = std::ranges::find_if(sites, [&](const auto& prior) {
                            return join_results(context.declarations, prior.type, site.type) == error;
                        });
                        result_conflict(conflict == sites.end() ? first : *conflict, site);
                        return {};
                    }
                }
                if (result.type == null_pointer) result.type = pointer_to(void_type);
                if (is_fixed_array(result.type)) {
                    report(first.node, language(msg::fixed_value));
                    return {};
                }
                return result;
            }

            // A definition can adopt a platform callback convention. A value
            // already stored in a function pointer retains its declared ABI.
            bool callback_conversion(node_id node, type_symbol from, type_symbol to) const {
                if (!is_function_pointer(from) || !is_function_pointer(to)) return false;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[node.index].value))
                    node = group->expression;
                const auto address = file.function_addresses.find(node.index);
                if (address != file.function_addresses.end() && context.function_syntax(address->second).external()) return false;
                const auto& required = context.declarations.signature(to);
                const auto& actual = context.declarations.signature(from);
                if (actual.receiver != required.receiver || (address == file.function_addresses.end() && actual.abi != required.abi) ||
                    !context.declarations.reference_conversion(actual.result, required.result) ||
                    actual.parameters.size() != required.parameters.size()) return false;
                for (std::size_t i = 0; i < required.parameters.size(); ++i)
                    if (!context.declarations.reference_conversion(required.parameters[i], actual.parameters[i])) return false;
                return true;
            }

            bool can_borrow(type_symbol from, type_symbol to, bool writable) const {
                if (from == to) return true;
                if (context.declarations.erased(to)) return context.declarations.subtype(from, to);
                if (writable) return false;
                return context.declarations.derives(from, to);
            }

            bool erase(node_id node, type_symbol type, bool borrowed) {
                auto& value = expression(node);
                const auto from = value.type;
                if (context.declarations.erased(from)) {
                    if (from != type) value.apply_conversion(implicit_conversion::upcast, type);
                    return true;
                }
                if (!borrowed && (!context.declarations.can_copy(from) || context.declarations.contains_reference(from))) {
                    report(node, language(msg::object_copy));
                    return false;
                }
                if (target.templates && is_native_type(from) && !target.templates->prepare_destructor(target, nodes[node.index].span, from)) {
                    report(node, language(msg::invalid_destructor));
                    return false;
                }
                value.apply_conversion(borrowed ? implicit_conversion::borrow_erased : implicit_conversion::interface_wrap, type);
                return true;
            }

            // A demand is a real invocation. Ownership, exception inference and
            // construction into a supplied destination all see the same call.
            void demand(node_id node, type_symbol expected = error) {
                const auto* input = file.expression_for(node);
                if (!input || input->type == expected) return;
                const auto type = input->type;
                const auto result = context.declarations.deferred_result(type);
                if (result == error) return;
                const auto site = syntax_at(node).span;
                const auto child = move_operand(node);
                call_expression call{site, {child}};
                call.invoke_value = true;
                replace_operator(node, std::move(call));
                file.syntax.tree.mutable_node(node).move_prefix = false;
                file.syntax.tree.mutable_node(child).move_prefix = false;
                file.indirect_calls.emplace(node.index, indirect_call{type, {}, {}});
                file.expressions[node.index] = bound_expression{result, prvalue};
            }

            bool require_type(node_id node, type_symbol expected, std::variant<message_id<0>, argument_position> role,
                              std::optional<std::size_t> scalar = {}) {
                if (expected != error) demand(node, expected);
                auto& value = expression(node);
                if (value.type == error || expected == error) return false;
                if (value.noreturn) {
                    value.conversion_target = expected;
                    return true;
                }

                if (context.declarations.accepts_variant(is_optional(expected) ? element_type(expected) : expected, value.type)) {
                    value.apply_conversion(implicit_conversion::variant_wrap, expected);
                    return true;
                }
                if (value.type != expected && context.declarations.can_erase(value.type, expected))
                    return erase(node, expected, false);
                if (value.type != expected && is_class_type(expected) && context.declarations.derives(value.type, expected)) {
                    value.apply_conversion(implicit_conversion::upcast, expected);
                    return true;
                }
                if (is_optional(expected)) {
                    const auto payload = element_type(expected);
                    if (is_class_type(payload) && context.declarations.derives(value.type, payload)) {
                        value.apply_conversion(implicit_conversion::optional_wrap, expected);
                        return true;
                    }
                    if (lossless_bitfloat(context.declarations, value.type, payload, value.constant)) {
                        if (!promote_bitfloat(node, payload)) return false;
                        expression(node).apply_conversion(implicit_conversion::optional_wrap, expected);
                        return true;
                    }
                    fit_constant(value, payload);
                }
                if (lossless_bitfloat(context.declarations, value.type, expected, value.constant))
                    return promote_bitfloat(node, expected);
                if (fit_constant(value, expected)) return true;
                if (needs_precision_proof(value, expected)) {
                    value.apply_conversion(expected == single ? implicit_conversion::integer_to_float : implicit_conversion::integer_to_double, expected);
                    return true;
                }
                if (is_struct_type(value.type) && is_function_pointer(expected) &&
                    context.declarations.callable_type(value.type) == expected) {
                    const auto& record = context.declarations.native_definition(value.type);
                    const auto& closure = context.files[record.file_index].closures.at(record.node_index);
                    if (closure.captures.empty() && std::holds_alternative<name_expression>(syntax_at(node).value)) {
                        file.bindings.erase(node.index);
                        file.function_addresses.emplace(node.index, closure.function);
                    } else {
                        // Keep evaluation of the source separate. Closure flow
                        // packs this snapshot into the receiving signature.
                        const auto child = move_operand(node);
                        replace_operator(node, parenthesized_expression{ child });
                    }
                    file.expressions[node.index] = bound_expression{ expected, prvalue };
                    return true;
                }
                if (value.type != expected && callback_conversion(node, value.type, expected)) {
                    value.type = expected;
                    return true;
                }
                const auto conversion = value_conversion(context.declarations, value.type, expected);
                if (!conversion) {
                    bool ambiguous = false;
                    if (const auto id = user_conversion(node, expected, false, ambiguous)) {
                        if (!apply_user_conversion(node, *id, expected)) return false;
                        auto& converted = expression(node);
                        if (converted.type == expected) return true;
                        if (const auto tail = value_conversion(context.declarations, converted.type, expected)) {
                            converted.apply_conversion(*tail, expected);
                            return true;
                        }
                        if (is_class_type(expected) && context.declarations.derives(converted.type, expected)) {
                            converted.apply_conversion(implicit_conversion::upcast, expected);
                            return true;
                        }
                        return false;
                    }
                    if (ambiguous) {
                        report(node, language(msg::conversion_ambiguous, spelling(value.type), spelling(expected)));
                        return false;
                    }
                    if (is_distinct_type(value.type) || is_distinct_type(expected)) {
                        report(node, language(msg::distinct_mismatch, type_name(value.type, value.scalar), type_name(expected, scalar)));
                        if (!machine_body && !value.scalar && !scalar) file.binding_diagnostics.back().detail = binding_diagnostic::expected_value{node, expected};
                        return false;
                    }
                    const bool numeric = (is_floating(expected) && (is_integer(value.type) || is_floating(value.type))) ||
                        (is_integer(expected) && is_floating(value.type));
                    const auto cast = numeric && !machine_body && !scalar && !value.scalar ? expected : error;
                    if (is_integer(expected) && is_integer(value.type) && !std::holds_alternative<std::monostate>(value.constant)) {
                        report(node, language(msg::integer_value_range, spelling(expected)));
                    } else if (const auto* argument = std::get_if<argument_position>(&role)) {
                        report(node, language(msg::argument_type, std::to_string(argument->number), spelling(expected), spelling(value.type)), cast);
                    } else {
                        const auto description = language(std::get<message_id<0>>(role));
                        report(node, language(msg::type_mismatch, description, spelling(expected), spelling(value.type)), cast);
                    }
                    if (!machine_body && !scalar && !value.scalar && expected == boolean && is_integer(value.type))
                        file.binding_diagnostics.back().detail = binding_diagnostic::integer_to_boolean{node};
                    else if (!machine_body && !scalar && !value.scalar) file.binding_diagnostics.back().detail = binding_diagnostic::expected_value{node, expected};
                    return false;
                }
                value.apply_conversion(*conversion, expected);
                return true;
            }

            // Prefer a receiver's own method over an inline interface default,
            // just as for a call with an explicit argument list.
            bool bind_short_block(node_id parent, call_expression call, const callable_range& range) {
                const auto input = call.arguments.front();
                const auto receiver = expression(input).type;
                const auto owner = is_struct_pointer(receiver) ? pointee(receiver) : receiver;
                const auto name = call.name.text(source);
                auto declares = [&](const auto& table) {
                    const auto group = table.find(owner);
                    return group != table.end() && group->second.contains(name);
                };
                const bool declared = declares(context.methods) || declares(context.method_templates) ||
                    (is_native_type(owner) && context.functions.contains(method_key(context.declarations.native_definition(owner).name, name)));
                const auto inline_block = declared ? std::nullopt : target.templates->block_input(target, owner, call.name);
                nodes = file.syntax.tree.nodes;
                if (!inline_block) {
                    call.instruction = instruction_kind::none;
                    replace_operator(parent, std::move(call));
                    return false;
                }

                const auto item = range.expression;
                const auto lambda = std::get<lambda_expression>(nodes[item.index].value);
                const auto& fn = std::get<function_declaration>(nodes[lambda.declaration.index].value);
                const auto& statements = std::get<block_statement>(nodes[lambda.body.index].value).statements;
                if (fn.parameters.size() != 1) {
                    report(item, language(msg::vector_iteration));
                    call.instruction = instruction_kind::none;
                    replace_operator(parent, std::move(call));
                    return false;
                }
                const bool simple = fn.expression_body && statements.size() == 1;
                const auto implicit = fn.expression_body ? std::optional{statements.back()} : std::nullopt;
                const auto body = simple ? *std::get<return_statement>(nodes[statements.front().index].value).expression :
                    append_bound(nodes[item.index].span, control_expression{lambda.body, control_kind::callback}, {});
                const auto parameter = fn.parameters.front().name;
                const auto annotation = fn.parameters.front().type;
                const auto& closure = file.closures.at(item.index);
                const auto argument = std::get<function_symbol>(context[closure.function].value).parameters.front();
                const auto written = std::get<parameter_symbol>(context[argument].value).type;
                diagnose_unresolved_names(target, closure);
                restore_block_bindings(item, lambda, closure, argument, parameter);
                file.closures.erase(item.index);
                variable_declaration declaration{ token_kind::val_keyword, parameter, {}, input, false, true, call.name };
                replace_operator(item, declaration);
                call.arguments = { item, body };
                call.instruction = instruction_kind::trailing_block;
                call.trailing_lambda = false;
                replace_operator(parent, std::move(call));
                const bool returns_void = inline_block->returns_void;
                check_variable(item, declaration, inline_block);
                const auto element = expression(item).type;
                if (const auto kind = descriptor_kind(element)) file.reflection_bindings.push_back({parameter, nodes[lambda.body.index].span, *kind});
                if (written != error && element != error && written != element) {
                    file.binding_diagnostics.push_back({ annotation, language(msg::lambda_parameter,
                        parameter.text(source), spelling(written), spelling(element)) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::lambda_parameter{parameter, element};
                }
                semantic_binder nested(target, file.syntax.tree.nodes, bindings);
                nested.caller = caller;
                nested.access_owner = access_owner;
                if (simple) {
                    nested.bind_range(range.first, body);
                } else {
                    // Returns leave this invocation, including those inside a
                    // nested value expression. A nested lambda owns its returns.
                    for (auto i = lambda.body.index; i > range.first;) {
                        const node_id statement{--i};
                        const auto& syntax = nodes[i].value;
                        if (const auto* inner = std::get_if<lambda_expression>(&syntax)) {
                            i = inner->body.index + 1 - inner->body_nodes;
                            continue;
                        }
                        const auto* exit = std::get_if<return_statement>(&syntax);
                        if (!exit) continue;
                        if (returns_void && implicit && implicit->index == i) {
                            replace_operator(statement, expression_statement{*exit->expression});
                            continue;
                        }
                        if (returns_void && exit->expression) report(statement, language(msg::void_return));
                        replace_operator(statement, break_statement{exit->expression});
                        file.loop_targets.insert_or_assign(i, body);
                    }
                    nested.bind_range(range.first, lambda.body);
                    file.expressions[body.index] = nested.bind_control(body, std::get<control_expression>(file.syntax.tree[body].value));
                }
                nodes = nested.nodes;
                return true;
            }

            void restore_block_bindings(node_id item, const lambda_expression& lambda, const closure_info& closure,
                                        symbol_id argument, source_span parameter) {
                const symbol_id local{ argument.file_index, file.symbols.size() };
                file.symbols.push_back({ parameter.length ? std::string(parameter.text(source)) : "it", parameter,
                                         variable_symbol{ item, true, {} } });
                file.bindings.emplace(item.index, local);

                // The inline body uses the enclosing bindings directly. Restore only
                // this scope, including the sources of any nested closures.
                auto restore = [&](symbol_id& use) {
                    if (use == argument) use = local;
                    else if (auto capture = std::ranges::find(closure.captures, use, &closure_capture::parameter);
                             capture != closure.captures.end()) use = capture->source;
                };
                visit_closure_bindings(file, nodes, lambda, restore);
                for (auto i = lambda.body.index + 1 - lambda.body_nodes; i < lambda.body.index; ++i) {
                    if (auto scope = file.query_scopes.find(i); scope != file.query_scopes.end())
                        for (auto& [name, binding] : scope->second) restore(binding);
                }
            }

            bool needs_callable_context(const call_expression& call, std::optional<symbol_id> id, std::size_t argument) const {
                if (id && std::holds_alternative<function_symbol>(context[*id].value))
                    return !context.function_syntax(*id).patterns.empty() || !context.function_overloads(*id).empty();
                // Explicit constructors resolve like overloaded functions. Their
                // callback parameter can differ from every stored field.
                if (!call.method && !call.invoke_value && !call.assemble_fields && call.instruction == instruction_kind::none) {
                    bool ambiguous = false;
                    const auto type = context.declarations.resolve(file.scope, path_name(call.name.text(source)), ambiguous);
                    if (!ambiguous && is_native_type(type)) {
                        const auto& record = context.declarations.native_definition(type);
                        return context.functions.contains(method_key(record.name, constructor_name));
                    }
                }
                // Method lookup happens after the receiver is typed. A callable
                // field already has a fixed signature and can be bound directly.
                if (!call.method || !argument || call.invoke_value || call.instruction != instruction_kind::none) return false;
                const auto* value = file.expression_for(call.arguments.front());
                if (!value) return false;
                const auto owner = is_struct_pointer(value->type) ? pointee(value->type) : value->type;
                if (is_struct_type(owner) || is_class_type(owner)) {
                    const auto& fields = context.declarations.native_definition(owner).fields;
                    for (const auto& [name, type] : fields)
                        if (name == call.name.text(source) && context.declarations.callable_type(optional_base(type)) != error) return false;
                }
                return true;
            }

            bool lock_block(symbol_id callee, const call_expression& call) const {
                return call.method && detail::operation(context, callee, "handle_policy") == "critical_section";
            }

            void bind_callable_arguments(node_id node, symbol_id callee, std::span<const callable_range> arguments, const substitutions* enclosing = nullptr) {
                // A nested call can instantiate a template and move the syntax tree.
                const auto call = std::get<call_expression>(syntax_at(node).value);
                for (const auto& range : arguments) {
                    std::optional<function_signature> expected;
                    bool concrete = false;
                    if (!context.function_syntax(callee).patterns.empty()) {
                        auto hint = target.templates->parameter_context(target, call, callee, range.argument, bindings, expected_value(node), enclosing);
                        expected = std::move(hint.callback);
                        concrete = hint.concrete;
                        nodes = file.syntax.tree.nodes;
                    }
                    // Only a concrete, nonescaping critical section directly accesses
                    // its argument. An erased callback still takes a value.
                    const bool critical = concrete && lock_block(callee, call);
                    const auto bound = bind_callable(range, std::move(expected), concrete, critical);
                    auto argument = call.arguments[range.argument];
                    while (argument.index != range.expression.index) {
                        file.expressions[argument.index] = bound;
                        argument = std::get<parenthesized_expression>(nodes[argument.index].value).expression;
                    }
                    file.expressions[argument.index] = bound;
                }
            }

            bound_expression bind_callable(const callable_range& range, std::optional<function_signature> expected = {}, bool concrete = false, bool critical = false) {
                const auto node = range.expression;
                if (!expected) {
                    auto type = error;
                    if (range.destination) {
                        const auto& parent = nodes[range.destination->index].value;
                        auto direct = [&](node_id input) {
                            while (const auto* group = std::get_if<parenthesized_expression>(&nodes[input.index].value))
                                input = group->expression;
                            return input.index == node.index;
                        };
                        // A mutable binding or a branch join can receive more
                        // than one body and needs the ordinary signature flow.
                        if (const auto* local = std::get_if<variable_declaration>(&parent))
                            concrete = !local->type && local->keyword == token_kind::val_keyword && direct(local->initializer);
                        else if (const auto* exit = std::get_if<return_statement>(&parent))
                            concrete = deducing && expression_body && exit->expression && direct(*exit->expression);
                        const auto* cast = std::get_if<unary_expression>(&nodes[range.destination->index].value);
                        if (cast) type = resolve_storage(path_name(cast->operator_span.text(source)));
                        else if (std::holds_alternative<call_expression>(parent) && file.symbol_for(*range.destination)) {
                            // Overload resolution has already selected a callback
                            // signature. Do not reopen the other candidates.
                            type = destination_type(target, nodes, *range.destination, range.argument, return_type.value_or(error));
                        } else type = expected_value(node);
                    } else if (destinations.destination(node)) type = expected_value(node);
                    else if (file.closures.contains(node.index)) type = return_type.value_or(error);
                    type = optional_base(type);
                    if (is_function_pointer(type)) expected = context.declarations.signature(type);
                }
                if (file.function_addresses.contains(node.index)) return bind_overloaded_address(node, expected);
                const auto syntax = std::get<lambda_expression>(nodes[node.index].value);
                if (syntax.deferred) {
                    concrete = true;
                    expected.reset();
                }
                const auto& closure = file.closures.at(node.index);
                auto signature = bind_lambda_parameters(target, node, std::move(expected), concrete);
                const auto& parameters = std::get<function_symbol>(context[closure.function].value).parameters;
                for (std::size_t i = 0; i < std::min(parameters.size(), signature.parameters.size()); ++i) {
                    if (const auto kind = descriptor_kind(signature.parameters[i]))
                        file.reflection_bindings.push_back({context[parameters[i]].name_span, nodes[syntax.body.index].span, *kind});
                }
                if (critical) {
                    // A synchronous lock block cannot escape. Access writable
                    // locals so assignments update the enclosing storage.
                    for (const auto& capture : closure.captures) {
                        auto* local = std::get_if<variable_symbol>(&file.symbols[capture.source.index].value);
                        if (!local || local->read_only || local->alias() || local->restricted_view) continue;
                        auto& input = std::get<parameter_symbol>(file.symbols[capture.parameter.index].value);
                        if (pointer_to(input.type) == error) continue;
                        input.borrow = borrow_kind::mut;
                        input.reference = true;
                        input.view_type = false;
                        local->reassigned = true;
                    }
                }
                if (critical && signature.parameters.size() == 1) {
                    const auto& params = std::get<function_symbol>(context[closure.function].value).parameters;
                    if (!params.empty()) {
                        auto& input = std::get<parameter_symbol>(file.symbols[params.front().index].value);
                        input.borrow = borrow_kind::mut;
                        input.reference = true;
                        input.implicit_borrow = false;
                    }
                }
                if (machine_body || target.probing()) report(node, language(msg::lambda_static));
                if (!closure.captures.empty() && signature.abi != external_abi::c)
                    report(node, language(msg::lambda_native));
                semantic_binder nested(target, nodes, bindings);
                nested.return_type = signature.result;
                nested.caller = critical ? std::nullopt : caller;
                nested.access_owner = access_owner;
                const auto& declaration = context.function_syntax(closure.function);
                if (declaration.expression_body) {
                    const auto& statements = std::get<block_statement>(nodes[syntax.body.index].value).statements;
                    nested.implicit_return = statements.back();
                }
                if (signature.result == error) nested.deducing = closure.function;
                nested.bind_range(range.first, syntax.body);
                nodes = nested.nodes;
                auto& fn = std::get<function_symbol>(file.symbols[closure.function.index].value);
                if (nested.deducing) {
                    nested.finish_result(closure.function);
                    signature.result = fn.return_type;
                    if (!syntax.deferred && signature.result != error && signature.result != void_type && !function_value_type(signature.result)) {
                        report(syntax.body, language(msg::lambda_result, spelling(signature.result)));
                        signature.result = error;
                    }
                }
                fn.return_type = signature.result;
                if (signature.result == error || std::ranges::contains(signature.parameters, error)) return {};
                const auto type = target.context.declarations.intern_signature(std::move(signature));
                if (!concrete) return { type, prvalue };
                const auto closure_type = concrete_lambda_type(target, node, type);
                if (syntax.deferred && closure_type == type) return {};
                return { closure_type, prvalue };
            }

            void check_statement(node_id node, const syntax_value& statement) {
                if (const auto* effect = std::get_if<expression_statement>(&statement)) {
                    const auto* value = file.expression_for(effect->expression);
                    if (value && value->type == reflection) report(effect->expression, language(msg::reflection_value));
                    // A standalone call must establish success by returning normally,
                    // including when an adapter carries the output reference.
                    if (effect->declares_arguments && value && value->type != void_type && value->type != error)
                        report(effect->expression, msg::argument_scope);
                } else if (const auto* raised = std::get_if<throw_statement>(&statement)) {
                    const auto type = expression(raised->expression).type;
                    if (type != error && type != exception_type && !is_enum_type(type)) report(raised->expression, language(msg::exception_type), source_problem::exception_type);
                } else if (const auto* variable = std::get_if<variable_declaration>(&statement)) {
                    check_variable(node, *variable);
                } else if (const auto* block = std::get_if<block_statement>(&statement); block && block->requires_constant) {
                    lower_constant_block(file, nodes, node);
                } else if (const auto* branch = std::get_if<if_statement>(&statement)) {
                    require_type(branch->condition, boolean, msg::if_condition);
                } else if (const auto* selection = std::get_if<match_statement>(&statement)) {
                    check_match(node, *selection);
                } else if (const auto* loop = std::get_if<while_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::while_condition);
                } else if (const auto* loop = std::get_if<do_while_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::do_condition);
                } else if (const auto* range = std::get_if<range_initializer>(&statement)) {
                    check_range(*range);
                } else if (const auto* loop = std::get_if<for_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::for_condition);
                } else if (const auto* jump = std::get_if<return_statement>(&statement)) {
                    check_return(node, *jump);
                }
            }

            void check_match(node_id node, const match_statement& selection) {
                const auto input = selection.subject
                    ? std::get<variable_declaration>(nodes[selection.subject->index].value).initializer : node;
                const auto type = selection.subject ? expression(input).type : void_type;
                // Compare constants after the same conversions as ==. A guard
                // can fail, so its labels only exclude repeats in that arm.
                using label_key = std::variant<bool, std::int32_t, std::string, double>;
                std::set<label_key> covered;
                for (const auto& arm : selection.arms) {
                    if (arm.guard) require_type(*arm.guard, boolean, msg::match_guard);
                    std::set<label_key> labels;
                    for (const auto test : arm.tests) {
                        if (!selection.subject) {
                            require_type(test, boolean, msg::match_condition);
                            continue;
                        }
                        const auto* comparison = std::get_if<binary_expression>(&nodes[test.index].value);
                        if (!comparison || comparison->operation != token_kind::double_equals || expression(test).type == error) continue;
                        const auto value = expression(comparison->right).converted_constant();
                        label_key key;
                        if (const auto variant = expression(comparison->right).variant_index) key = static_cast<std::int32_t>(*variant);
                        else if (const auto* flag = std::get_if<bool>(&value)) key = *flag;
                        else if (const auto* number = std::get_if<std::int32_t>(&value)) key = *number;
                        else if (const auto* wide = std::get_if<sized_integer>(&value)) key = wide->decimal;
                        else if (const auto* text = std::get_if<constant_string>(&value)) key = **text;
                        else if (const auto* f = std::get_if<float>(&value); f && !std::isnan(*f)) key = static_cast<double>(*f);
                        else if (const auto* real_value = std::get_if<double>(&value); real_value && !std::isnan(*real_value)) key = *real_value;
                        else continue;
                        if (covered.contains(key) || !labels.insert(key).second) {
                            report(comparison->right, language(msg::match_duplicate));
                            file.binding_diagnostics.back().detail = source_problem{source_problem::duplicate_case, node};
                        }
                    }
                    if (!arm.guard) covered.merge(labels);
                }
                if (selection.has_total_arm() || type == error) return;
                auto missing = [&](std::string label, bool simple) {
                    report(input, language(msg::match_missing, label));
                    file.binding_diagnostics.back().detail = binding_diagnostic::missing_case{node, simple ? std::move(label) : std::string{}};
                };
                if (type == boolean) {
                    for (const bool flag : { false, true })
                        if (!covered.contains(flag)) missing(flag ? "true" : "false", true);
                } else if (is_enum_type(type)) {
                    const auto& members = context.declarations.definition(type).members;
                    for (std::size_t i = 0; i < members.size(); ++i)
                        if (!covered.contains(static_cast<std::int32_t>(i)))
                            missing(spelling(type) + "." + members[i], true);
                } else if (context.declarations.is_data_enum(type)) {
                    const auto& variants = context.declarations.native_definition(type).variants;
                    for (std::size_t i = 0; i < variants.size(); ++i)
                        if (!covered.contains(static_cast<std::int32_t>(i)))
                            missing(spelling(type) + "." + variants[i].name, false);
                } else if (context.declarations.is_variant(type)) {
                    const auto index = context.declarations.native_definition(type).variant_index;
                    if (!covered.contains(static_cast<std::int32_t>(index))) missing(spelling(type), false);
                } else if (selection.form != match_form::statement) {
                    report(input, language(msg::match_result_else));
                    file.binding_diagnostics.back().detail = binding_diagnostic::missing_case{node, {}};
                }
            }

            // Type-check every arm first. Remove impossible paths from the
            // bound selection before collecting loop exits, effects and drops.
            // A guard or a binding can itself have observable effects.
            void fold_selection(node_id node, const match_statement& selection, bound_expression& result) {
                if (selection.subject) return;
                const auto& arms = selection.arms;
                std::optional<match_statement> reduced;
                for (std::size_t i = 0; i < arms.size(); ++i) {
                    const auto& arm = arms[i];
                    std::optional<bool> hit = false;
                    for (auto test : arm.tests) {
                        const auto* known = std::get_if<bool>(&expression(test).constant);
                        if (!known) {
                            hit.reset();
                            break;
                        }
                        if (*known) {
                            hit = true;
                            break;
                        }
                    }
                    if (!hit || arm.tests.empty() || (*hit && (arm.guard || !arm.bindings.empty()))) {
                        if (reduced) reduced->arms.push_back(arm);
                        continue;
                    }
                    if (!reduced) {
                        reduced.emplace(match_statement{ selection.form, {}, {}, selection.fallback });
                        reduced->arms.assign(arms.begin(), arms.begin() + i);
                    }
                    if (*hit) {
                        reduced->fallback = arm.body;
                        break;
                    }
                }
                if (!reduced) return;
                result.noreturn = (!reduced->fallback || expression(*reduced->fallback).noreturn) &&
                    std::ranges::all_of(reduced->arms, [&](const auto& arm) { return expression(arm.body).noreturn; });
                replace_operator(node, std::move(*reduced));
            }

            bound_expression bind_match_value(node_id node, const match_statement& selection) {
                check_match(node, selection);
                if (selection.arms.empty() && !selection.fallback) return {};
                std::vector<return_site> sites;
                auto include = [&](node_id body) {
                    const auto& value = expression(body);
                    if (!value.noreturn) sites.push_back({ body, value.type, value.scalar });
                };
                for (const auto& arm : selection.arms) include(arm.body);
                if (selection.fallback) include(*selection.fallback);
                if (std::ranges::contains(sites, error, &return_site::type)) return {};
                if (sites.empty()) {
                    bound_expression bottom{ void_type };
                    bottom.noreturn = true;
                    fold_selection(node, selection, bottom);
                    return bottom;
                }
                auto result = common_result(sites, expected_value(node));
                if (result.type == void_type) {
                    report(sites.front().node, language(msg::match_void));
                    return {};
                }
                for (const auto& arm : selection.arms) require_type(arm.body, result.type, msg::match_value, result.scalar);
                if (selection.fallback) require_type(*selection.fallback, result.type, msg::match_value, result.scalar);
                fold_selection(node, selection, result);
                return result;
            }

            void check_range(const range_initializer& range) {
                const auto counter = file.symbol_for(range.counter);
                const auto limit = file.symbol_for(range.limit);
                if (!counter || !limit) return;
                const auto first = std::get<variable_declaration>(nodes[range.counter.index].value).initializer;
                const auto last = std::get<variable_declaration>(nodes[range.limit.index].value).initializer;
                auto& left = expression(first);
                auto& right = expression(last);
                auto type = error;
                if (is_integer(left.type) && is_integer(right.type)) {
                    // Use the same conversions as a comparison, including
                    // fitting a literal zero to an unsigned upper bound.
                    fit_integer_operands(left, right);
                    if (const auto op = bind_binary(token_kind::less, left.type, right.type)) {
                        type = op->operand_type;
                        require_type(first, type, msg::left_operand);
                        require_type(last, type, msg::right_operand);
                    }
                }
                if (type == error && left.type != error && right.type != error) {
                    const auto site = file.symbols[limit->index].name_span;
                    file.binding_diagnostics.push_back({ site, language(msg::for_range_type, type_name(left.type, left.scalar), type_name(right.type, right.scalar)) });
                }
                for (const auto id : { *counter, *limit }) {
                    auto& local = file.symbols[id.index];
                    local.scalar.reset();
                    std::get<variable_symbol>(local.value).type = type;
                }
            }

            // A mut parameter can read its input even when the call eventually
            // fails. Give it real initialized storage, never an uninitialized slot.
            void initialize_output(node_id node, symbol_id id, node_id initial) {
                auto type = std::get<variable_symbol>(file.symbols[id.index].value).type.value_or(error);
                if (type == error) {
                    const node_id argument{ node.index + 1 };
                    if (const auto* site = destinations.destination(argument)) {
                        const auto* call = std::get_if<call_expression>(&syntax_at(site->parent).value);
                        if (call) type = parameter_context(site->parent, call_expression(*call), site->argument, error);
                    }
                    std::get<variable_symbol>(file.symbols[id.index].value).type = type;
                    if (type == error) {
                        report(node, msg::argument_inference);
                        return;
                    }
                }
                auto& value = file.syntax.tree.mutable_node(initial).value;
                if (type == boolean) value = literal_expression{ false };
                // Zero promotes exactly into every software floating format.
                else if (type == single || software_float(context.declarations, type)) value = literal_expression{ 0.0f };
                else if (type == real) value = literal_expression{ 0.0 };
                else if (type == string) value = literal_expression{ std::string{} };
                else if (is_character(type)) value = literal_expression{ character_value{ static_cast<unsigned>(context.declarations.value_layout(type).size * 8), 0 } };
                else if (is_optional(type) || is_pointer(type)) {
                    value = null_expression{};
                    file.expressions[initial.index] = bound_expression{ null_pointer, prvalue };
                    return;
                } else if (!is_integer(type)) {
                    report(node, msg::argument_initial_value);
                    std::get<variable_symbol>(file.symbols[id.index].value).type = error;
                    return;
                }
                file.expressions[initial.index] = bind_literal(initial, std::get<literal_expression>(value));
            }

            void check_variable(node_id node, const variable_declaration& declaration, std::optional<template_registry::inline_callback> block = {}) {
                const auto id = file.symbol_for(node);
                if (!id) return;
                if (declaration.argument_storage) initialize_output(node, *id, declaration.initializer);

                auto& variable = std::get<variable_symbol>(file.symbols[id->index].value);
                if (!declaration.iteration_parameter && expression(declaration.initializer).type != reflection &&
                    target.reflections.contains(declaration.initializer.index) && (!declaration.requires_constant || declaration.type))
                    report(node, language(msg::reflection_value));
                if (declaration.requires_constant && !declaration.type && is_descriptor(expression(declaration.initializer).type) && target.templates) {
                    const auto input = declaration.initializer;
                    auto value = target.templates->evaluate_constant(file, input);
                    nodes = file.syntax.tree.nodes;
                    const auto* handle = std::get_if<constant_array>(&value);
                    if (handle && (*handle)->descriptor) {
                        target.record_reflection(input, *(*handle)->descriptor);
                        expression(input).constant = std::move(value);
                        std::get<variable_symbol>(file.symbols[id->index].value).type = reflection;
                        return;
                    }
                }
                if (expression(declaration.initializer).type == reflection) {
                    if (!declaration.requires_constant || declaration.type) report(node, language(msg::reflection_value));
                    variable.type = reflection;
                    return;
                }
                if (declaration.iteration_parameter) {
                    const auto input = expression(declaration.initializer).type;
                    // Rebinding an already lowered block needs its signature again.
                    if (!block && input != error && target.templates)
                        block = target.templates->block_input(target, input, declaration.block_method);
                    const auto element = block ? block->input : error;
                    std::get<variable_symbol>(file.symbols[id->index].value).type = element;

                    file.expressions[node.index] = bound_expression{ element, lvalue };
                    return;
                }
                if (!variable.type && declaration.type && machine_body) {
                    const auto name = declaration.type->text(source);
                    variable.type = machine::lookup_record(context, machine_body->machine_target, name);
                    if (*variable.type == error) file.binding_diagnostics.push_back({ *declaration.type, language(msg::unknown_type, name) });
                } else if (!variable.type) {
                    variable.type = expression(declaration.initializer).type;
                    file.symbols[id->index].scalar = expression(declaration.initializer).scalar;
                }
                if (declaration.deferred && declaration.type) {
                    const auto actual = expression(declaration.initializer).type;
                    const auto result = context.declarations.deferred_result(actual);
                    if (result != error) {
                        if (result != *variable.type) {
                            report(declaration.initializer, language(msg::type_mismatch, language(msg::initializer), spelling(*variable.type), spelling(result)));
                            variable.type = error;
                            return;
                        }
                        variable.type = actual;
                    }
                }
                if (*variable.type == null_pointer) variable.type = pointer_to(void_type);
                if (is_fixed_array(*variable.type) && (!declaration.type || !std::holds_alternative<array_expression>(nodes[declaration.initializer.index].value))) {
                    report(node, language(msg::fixed_value));
                    return;
                }
                if (*variable.type == void_type) {
                    if (!declaration.type && !declaration.explicit_alias && !declaration.requires_constant && return_type &&
                        expression(declaration.initializer).noreturn) return;
                    report(node, language(msg::void_variable), source_problem::void_variable);
                    variable.type = error;
                    return;
                }
                if (declaration.explicit_alias && expression(declaration.initializer).type != *variable.type) {
                    if (!can_borrow(expression(declaration.initializer).type, *variable.type, !variable.read_only)) {
                        report(declaration.initializer, language(msg::invalid_borrow));
                        file.binding_diagnostics.back().detail = binding_diagnostic::local_reference{node};
                        return;
                    }
                    if (context.declarations.erased(*variable.type) && !erase(declaration.initializer, *variable.type, true)) return;
                } else if (!require_type(declaration.initializer, *variable.type, msg::initializer, file.symbols[id->index].scalar)) return;
                const auto type = *variable.type;
                if (is_native_type(optional_base(type)) || is_array_type(optional_base(type))) {
                    const bool frozen = declaration.requires_constant && (is_array_type(optional_base(type)) || is_class_type(optional_base(type)));
                    const auto path = frozen ? path_access::view : access_path(context, file, nodes, declaration.initializer);
                    variable.read_only_path = path != path_access::writable;
                    variable.restricted_view = path == path_access::view;
                }
                if (((declaration.binding_source && is_struct_type(type)) ||
                     (declaration.match_subject && (context.declarations.is_data_enum(type) || context.declarations.is_variant(type)))) &&
                    place(declaration.initializer) && !syntax_at(declaration.initializer).move_prefix) {
                    auto& saved = std::get<variable_declaration>(file.syntax.tree.mutable_node(node).value);
                    saved.explicit_alias = true;
                    variable.read_only = declaration.binding_source || *place(declaration.initializer) != 0;
                }
                if (!declaration.explicit_alias) return;
                if (bit_selection(declaration.initializer)) {
                    report(declaration.initializer, language(msg::bit_field_address));
                    return;
                }
                auto input = declaration.initializer;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[input.index].value)) input = group->expression;
                const auto cv = place(input);
                if (!return_type || machine_body || declaration.requires_constant || (cv && (*cv & 2)) ||
                    (!variable.read_only && cv && (*cv & 1)) || syntax_at(input).move_prefix || syntax_at(input).ref_prefix) {
                    report(input, language(msg::invalid_borrow));
                    if (return_type && !machine_body) file.binding_diagnostics.back().detail = binding_diagnostic::local_reference{node};
                    return;
                }
                variable.read_only_path |= variable.read_only;
                if (const auto origin = file.symbol_for(input); origin && origin->file_index == id->file_index && cv &&
                    expression(input).type == type &&
                    expression(input).narrowed_from == error && !expression(input).operation &&
                    std::holds_alternative<name_expression>(nodes[input.index].value)) {
                    variable.borrowed_from = origin;
                    if (!variable.read_only) {
                        require_write_access(input);
                        if (auto* owner = std::get_if<variable_symbol>(&file.symbols[origin->index].value)) owner->reassigned = true;
                    }
                } else {
                    variable.borrowed_field = declaration.initializer;
                    if (!variable.read_only) require_write_access(input);
                }
            }

            void resolve_initializer(node_id node) {
                const auto constant = file.constant_references.find(node.index);
                const auto id = constant == file.constant_references.end() ? file.symbol_for(node) : std::optional{ constant->second };
                if (!id) return;
                const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                if (!variable) return;
                const auto& owner = context.files[id->file_index];
                const auto* decl = std::get_if<variable_declaration>(&owner.syntax.tree[variable->declaration].value);
                if (!decl || owner.expression_for(decl->initializer)) return;
                // A result requested by an earlier caller can refer to a
                // constant in a file whose ordinary binding pass is pending.
                if (!target.templates->resolve_result(*id)) report(node, language(msg::return_type_depth, context[*id].name));
                nodes = file.syntax.tree.nodes;
            }

            // A call supplies enough information to select an instance.
            // Finish its result before visiting the enclosing expression.
            // This boundary holds IDs only: appending a specialization may
            // relocate both the syntax and the symbol vector.
            bool resolve_result(node_id site, symbol_id id) {
                if (!target.templates || target.probing()) return false;
                const auto* callee = std::get_if<function_symbol>(&context[id].value);
                if (!callee) return false;
                // Compile-time predicates also need callees with explicit result
                // types, including nested calls in a consteval function.
                const bool needs_body = (binding_condition || target.mode == file_semantics::binding_mode::constraint) && callee->result == result_state::complete &&
                    context.files[id.file_index].function_arguments.contains(id.index) &&
                    context.function_syntax(id).evaluation != evaluation_policy::ordinary;
                if (callee->result == result_state::complete && !needs_body) return false;
                auto name = [&] { return context[id].name_span.text(source); };
                if (callee->result == result_state::deferred || needs_body) {
                    if (!target.templates->resolve_result(id, needs_body)) {
                        report(site, language(msg::return_type_depth, context[id].name));
                        file.binding_diagnostics.back().detail = binding_diagnostic::inferred_result{id};
                        return false;
                    }
                    nodes = file.syntax.tree.nodes;
                    return true;
                }
                // Look at all independently typed returns before committing
                // to a recursive signature, including those after this call.
                if (callee->result == result_state::deducing) {
                    const auto inferred = target.templates->infer_result(id);
                    nodes = file.syntax.tree.nodes;
                    auto& symbol = target.context.files[id.file_index].symbols[id.index];
                    auto& signature = std::get<function_symbol>(symbol.value);
                    signature.result = result_state::recursive;
                    signature.return_type = inferred.type;
                    symbol.scalar = inferred.scalar;
                    if (inferred.type == error) {
                        report(site, language(msg::return_type_recursive, id.file_index == file.scope.file_index ? name() : std::string_view(context[id].name)));
                        file.binding_diagnostics.back().detail = binding_diagnostic::inferred_result{id};
                    }
                }
                return true;
            }

            void finish_result(symbol_id id) {
                const auto annotation = context.function_syntax(id).deferred_result;
                std::vector<return_site> sites;
                for (const auto node : target.pending_returns[id.index]) {
                    const auto expr = std::get<return_statement>(nodes[node.index].value).expression;
                    if (expr) {
                        const auto& value = expression(*expr);
                        sites.push_back({ *expr, value.type, value.scalar });
                    } else sites.push_back({ node, void_type, {} });
                }
                target.pending_returns.erase(id.index);
                bound_expression result;
                if (!std::ranges::contains(sites, error, &return_site::type)) result = common_result(sites);
                if (annotation && result.type != error) {
                    const auto site = *annotation;
                    const auto expected = resolve_storage(path_name(site.text(source)));
                    nodes = file.syntax.tree.nodes;
                    const auto produced = context.declarations.deferred_result(result.type);
                    const auto actual = produced == error ? result.type : produced;
                    if (expected == error) {
                        file.binding_diagnostics.push_back({site, language(msg::unknown_type, site.text(source))});
                        result = {};
                    } else if (actual != expected) {
                        file.binding_diagnostics.push_back({site, language(msg::type_mismatch, language(msg::return_value), spelling(expected), spelling(actual))});
                        result = {};
                    }
                }
                auto& symbol = file.symbols[id.index];
                auto& signature = std::get<function_symbol>(symbol.value);
                const auto& fn = context.function_syntax(id);
                if (result.type != error && signature.result == result_state::recursive &&
                    (signature.return_type != result.type || symbol.scalar != result.scalar)) {
                    file.binding_diagnostics.push_back({ fn.name, language(msg::return_type_recursive, fn.name.text(source)) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::inferred_result{id};
                    result = {};
                }
                signature.result = result_state::complete;
                signature.return_type = result.type;
                symbol.scalar = result.scalar;
                if (result.type == error) return;
                if (fn.contracts.nodiscard && result.type == void_type) {
                    file.binding_diagnostics.push_back({ fn.name, language(msg::discard_void) });
                    file.binding_diagnostics.back().detail = source_problem{source_problem::discard_void, signature.declaration};
                }
                if (!is_integer(result.type) || integer_width(result.type) > 64) {
                    for (const auto& clause : fn.contracts.conditions) {
                        if (std::holds_alternative<result_operand>(clause.left) || std::holds_alternative<result_operand>(clause.right))
                            file.binding_diagnostics.push_back({ clause.span, language(msg::contract_operand) });
                    }
                }
                if (result.type != void_type) {
                    for (const auto& site : sites) require_type(site.node, result.type, msg::return_value, result.scalar);
                }
            }

            void check_return(node_id node, const return_statement& jump) {
                if (jump.expression && expression(*jump.expression).type == reflection) {
                    report(*jump.expression, language(msg::reflection_value));
                    return;
                }
                if (!return_type) {
                    report(node, language(msg::outside_function), source_problem::outside_function);
                    return;
                }
                if (result_reference != borrow_kind::none && jump.expression && !expression(*jump.expression).noreturn) {
                    const auto source = *jump.expression;
                    const auto cv = place(source);
                    const auto type = expression(source).type;
                    // A read-only result may designate the same base subobject
                    // as a local ref. Erasing a concrete value would instead
                    // return the address of a descriptor local to this call.
                    const bool same_storage = type == *return_type || (result_reference == borrow_kind::view &&
                        (context.declarations.derives(type, *return_type) || context.declarations.reference_conversion(type, *return_type)));
                    const bool compatible = cv && !(*cv & 2) && (!*cv || result_reference != borrow_kind::mut) && same_storage;
                    if (!syntax_at(source).ref_prefix || !compatible) {
                        report(source, language(msg::invalid_ref_return));
                        // A by-value parameter or local would still escape its lifetime.
                        const auto id = file.symbol_for(source);
                        const auto* parameter = id ? std::get_if<parameter_symbol>(&context[*id].value) : nullptr;
                        if (compatible && parameter && parameter->reference && !syntax_at(source).move_prefix &&
                            !syntax_at(source).unsafe_prefix && std::holds_alternative<name_expression>(syntax_at(source).value))
                            file.binding_diagnostics.back().detail = source_problem{source_problem::reference_return, source};
                        else if (type != error && type == *return_type)
                            file.binding_diagnostics.back().detail = binding_diagnostic::transfer_error{binding_diagnostic::transfer_error::local_return, source};
                    }
                    if (result_reference == borrow_kind::mut) require_write_access(source);
                    return;
                }
                if (jump.expression && expression(*jump.expression).noreturn) {
                    if (*return_type != error) expression(*jump.expression).conversion_target = *return_type;
                    return;
                }
                if (deducing) {
                    auto& returns = target.pending_returns[deducing->index];
                    returns.push_back(node);
                    return;
                }
                if (*return_type == error) return;

                if (*return_type == void_type) {
                    if (implicit_return && implicit_return->index == node.index) return;
                    if (jump.expression && expression(*jump.expression).type != void_type)
                        report(node, language(msg::void_return), source_problem::void_return);
                } else if (!jump.expression) {
                    report(node, language(msg::missing_result, spelling(*return_type)));
                    if (!return_scalar && result_reference == borrow_kind::none)
                        file.binding_diagnostics.back().detail = binding_diagnostic::missing_return{node, *return_type};
                } else {
                    require_type(*jump.expression, *return_type, msg::return_value, return_scalar);
                }
            }

            void bind_registers(node_id node, const assembly_expression& code) {
                const auto& op = code.instructions.front();
                const auto& name = op.mnemonic;
                const bool arm = code.target == instruction_set::aarch64;
                const auto count = register_operand_count(code.target, name);
                auto invalid = [&] {
                    report(node, language(msg::native_operand, name));
                    file.binding_diagnostics.back().detail = binding_diagnostic::native_operands{node};
                };
                if (!count || op.operands.size() != count) return invalid();
                unsigned width = 0;
                bool control = false;
                for (std::size_t i = 0; i < op.operands.size(); ++i) {
                    const auto item = file.instruction_values.find({node.index, i});
                    if (item == file.instruction_values.end()) {
                        const auto& reg = op.operands[i];
                        if (arm || control || name != "mov" ||
                            (reg != "cr0" && reg != "cr2" && reg != "cr3" && reg != "cr4" && reg != "cr8")) return invalid();
                        control = true;
                        continue;
                    }
                    const auto& symbol = context[item->second];
                    if (symbol.scalar) return invalid();
                    if (!i) {
                        const auto* var = std::get_if<variable_symbol>(&symbol.value);
                        if (!var || var->read_only) {
                            report(node, language(msg::native_writable));
                            file.binding_diagnostics.back().detail = binding_diagnostic::native_operands{node};
                            return;
                        }
                    }
                    const auto bits = register_operand_width(symbol, op.mnemonic);
                    if (!bits || (width && bits != width)) return invalid();
                    width = bits;
                }
                if (!width || (control && width != 64)) return invalid();
                if (control && !nodes[node.index].unsafe_context) report(node, language(msg::native_privilege, name));
            }

            node_id append_bound(source_span site, syntax_value syntax, bound_expression result) {
                auto& tree = file.syntax.tree;
                const auto id = tree.append_default(site, std::move(syntax));
                file.expressions.emplace_back(std::move(result));
                return id;
            }

            const syntax_node& syntax_at(node_id node) const {
                return node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node];
            }

            void replace_operator(node_id node, syntax_value replacement) {
                auto& tree = file.syntax.tree;
                auto& syntax = tree.mutable_node(node).value;
                tree.remember(node);
                syntax = std::move(replacement);
            }

            std::vector<symbol_id> operator_candidates(token_kind op, std::size_t arity, std::span<const type_symbol> operands) {
                if (machine_body || !context.declarations.overloaded_operators.contains(op) || operator_name(op, arity).empty()) return {};
                target.operator_lookups.insert(operator_key(op, arity));
                return context.lookup_operators(file.scope, op, arity, operands, &target.associated_lookups);
            }

            std::optional<template_registry::call_signature> operator_signature(symbol_id id, source_span site, std::span<const node_id> operands, type_symbol desired = error) {
                if (!target.templates) return {};
                call_expression call{ site, std::vector<node_id>(operands.begin(), operands.end()) };
                call.method = context.function_syntax(id).has_receiver();
                if (call.method && (operands.empty() || !is_native_type(expression(operands.front()).type))) return {};
                auto result = target.templates->probe_signature(target, call, id, bindings, desired);
                nodes = file.syntax.tree.nodes;
                if (!result || result->parameters.size() != operands.size()) return {};
                return result;
            }

            struct conversion_choice {
                symbol_id id;
                type_symbol result;
                unsigned input_rank;
            };

            // Conversion operands use only standard conversions. This also
            // enforces the single user conversion limit during overload ranking.
            std::vector<conversion_choice> conversions(node_id node, type_symbol desired, bool allow_explicit) {
                const auto from = expression(node).type;
                if ((!is_native_type(from) && !is_native_type(desired)) || is_optional(from) || from == desired) return {};
                std::vector<conversion_choice> choices;
                const type_symbol types[]{ from, desired };
                for (const auto id : operator_candidates(token_kind::conversion_operator, 1, types)) {
                    const auto& decl = context.function_syntax(id);
                    if (!allow_explicit && decl.explicit_conversion) continue;
                    std::optional<template_registry::call_signature> signature;
                    if (!decl.patterns.empty()) {
                        signature = operator_signature(id, syntax_at(node).span, { &node, 1 }, desired);
                        if (!signature) continue;
                    }
                    const auto& fn = std::get<function_symbol>(context[id].value);
                    const auto result = signature ? signature->result.type : fn.return_type;
                    if (fn.parameters.size() != 1 || result == error || result == from) continue;
                    const auto rank = argument_rank(node, fn.parameters.front(), true, false, signature ? &signature->parameters.front() : nullptr);
                    if (rank) choices.push_back({ id, result, static_cast<unsigned>(*rank) });
                }
                return choices;
            }

            std::optional<symbol_id> user_conversion(node_id node, type_symbol desired, bool explicit_cast, bool& ambiguous) {
                if (!context.declarations.overloaded_operators.contains(token_kind::conversion_operator)) return {};
                std::optional<symbol_id> best;
                std::pair<unsigned, bool> rank;
                for (const auto& choice : conversions(node, desired, explicit_cast)) {
                    const bool exact = choice.result == desired;
                    if (!exact && (explicit_cast || (!value_conversion(context.declarations, choice.result, desired) &&
                        !(is_class_type(desired) && context.declarations.derives(choice.result, desired))))) continue;
                    const auto score = std::pair{ choice.input_rank, !exact };
                    if (!best || score < rank) {
                        best = choice.id;
                        rank = score;
                        ambiguous = false;
                    } else if (score == rank) ambiguous = true;
                }
                return ambiguous ? std::nullopt : best;
            }

            // The source stays an ordinary child of the synthesized call. All
            // later passes see the same ownership, effect and evaluation order
            // as if that call had been written explicitly.
            node_id move_operand(node_id node) {
                auto& tree = file.syntax.tree;
                const auto syntax = syntax_at(node);
                const auto child = append_bound(syntax.span, syntax.value, expression(node));
                tree.mutable_node(child) = syntax;
                auto relocate = [&](auto& table) {
                    if (auto entry = table.extract(node.index)) {
                        entry.key() = child.index;
                        table.insert(std::move(entry));
                    }
                };
                relocate(file.bindings);
                relocate(file.access_overloads);
                relocate(file.constant_references);
                relocate(file.function_addresses);
                relocate(file.indirect_calls);
                relocate(file.reflection_kinds);
                relocate(file.reflection_queries);
                relocate(file.record_constructors);
                relocate(file.substituted_types);
                relocate(file.control_flow);
                relocate(file.closures);
                return child;
            }

            // The destination supplies To through ordinary result deduction.
            // Keep the source as a single child even for checked conversions.
            bound_expression convert_bitfloat(node_id node, source_span site, node_id input, type_symbol result, bool checked) {
                const auto function = target.templates ? target.templates->protocol_template(library_roles::binary_float, checked ? "exact" : "convert") : std::nullopt;
                if (!function) {
                    report(node, language(msg::invalid_cast, spelling(expression(input).type), spelling(result)));
                    return {};
                }
                return bind_selected_operator(node, site, {input}, *function, result);
            }

            bool promote_bitfloat(node_id node, type_symbol result) {
                const auto input = move_operand(node);
                const auto converted = convert_bitfloat(node, syntax_at(input).span, input, result, false);
                file.expressions[node.index] = converted;
                return converted.type == result;
            }

            bool apply_user_conversion(node_id node, symbol_id id, type_symbol desired = error, std::optional<symbol_id> reader = {}) {
                const auto child = move_operand(node);
                const auto converted = bind_selected_operator(node, syntax_at(child).span, { child }, id, desired, reader);
                file.expressions[node.index] = converted;
                return converted.type != error;
            }

            bool implicit_operands(token_kind op, source_span site, node_id left, std::optional<node_id> right = {}) {
                if (!context.declarations.overloaded_operators.contains(token_kind::conversion_operator)) return true;
                const auto a = expression(left).type;
                const auto b = right ? expression(*right).type : error;
                if (!is_native_type(a) && !is_native_type(b)) return true;
                if (right ? bind_binary(op, a, b).has_value() : bind_unary(op, a).has_value()) return true;
                if (operator_name(op, right ? 2 : 1).empty() || op == token_kind::three_way) return true;

                struct operand {
                    type_symbol type;
                    std::optional<symbol_id> conversion;
                    unsigned rank;
                };
                auto candidates = [&](node_id input) {
                    std::vector<operand> result{ { expression(input).type, {}, 0 } };
                    for (const auto& choice : conversions(input, error, false))
                        if (!is_native_type(choice.result)) result.push_back({ choice.result, choice.id, choice.input_rank + 1 });
                    return result;
                };
                const auto first = candidates(left);
                const auto second = right ? candidates(*right) : std::vector<operand>{ { error, {}, 0 } };
                std::optional<std::pair<operand, operand>> best;
                std::pair<unsigned, unsigned> score;
                bool ambiguous = false;
                for (const auto& x : first) for (const auto& y : second) {
                    if (!x.conversion && !y.conversion) continue;
                    auto lhs = x.conversion ? bound_expression{ x.type } : expression(left);
                    auto rhs = y.conversion || !right ? bound_expression{ y.type } : expression(*right);
                    if (right && !is_shift(op)) fit_integer_operands(lhs, rhs);
                    const auto match = right ? numeric_operation(op, lhs, rhs) : bind_unary(op, lhs.type);
                    if (!match) continue;
                    const auto rank = std::pair{ x.rank + y.rank, static_cast<unsigned>(lhs.type != match->operand_type) +
                        static_cast<unsigned>(right && rhs.type != match->operand_type) };
                    if (!best || rank < score) {
                        best = { x, y };
                        score = rank;
                        ambiguous = false;
                    } else if (rank == score) ambiguous = true;
                }
                if (ambiguous) {
                    file.binding_diagnostics.push_back({ site, language(msg::ambiguous_name, site.text(source)) });
                    return false;
                }
                if (!best) return true;
                if (best->first.conversion && !apply_user_conversion(left, *best->first.conversion)) return false;
                if (best->second.conversion && !apply_user_conversion(*right, *best->second.conversion)) return false;
                return true;
            }

            std::optional<symbol_id> select_operator(token_kind op, source_span site, std::span<const node_id> operands, bool& ambiguous, std::optional<symbol_id>* reader = nullptr) {
                if (!context.declarations.overloaded_operators.contains(op)) return {};
                std::vector<type_symbol> types;
                for (auto arg : operands) types.push_back(expression(arg).type);
                if (std::ranges::contains(types, error) || !std::ranges::any_of(types, [](auto type) { return is_native_type(type); })) return {};
                // Keep a read alternative only for projections of the same
                // type. Ordinary overload ranking still decides all indices.
                const bool projection = reader && ((op == token_kind::star && operands.size() == 1) || op == token_kind::index_get);
                std::vector<viable_overload> viable;
                for (const auto id : operator_candidates(op, operands.size(), types)) {
                    const auto& fn = context.function_syntax(id);
                    if (fn.parameters.size() != operands.size()) continue;
                    const auto receiver = fn.has_receiver();
                    std::optional<template_registry::call_signature> signature;
                    if (!fn.patterns.empty()) {
                        signature = operator_signature(id, site, operands);
                        if (!signature) continue;
                    }
                    const auto params = std::get<function_symbol>(context[id].value).parameters;
                    if (params.size() != operands.size()) continue;
                    viable_overload candidate{ id, {}, 0, signature.has_value() };
                    for (std::size_t i = 0; i < operands.size(); ++i) {
                        const auto* specialized = signature ? &signature->parameters[i] : nullptr;
                        const auto& p = std::get<parameter_symbol>(context[params[i]].value);
                        if (i == 0 && receiver) {
                            const auto owner = specialized ? specialized->type : p.type;
                            if (!can_borrow(types[i], owner, false)) break;
                            const auto access = context.function_syntax(id).receiver_access;
                            if (projection && access == borrow_kind::mut) {
                                const bool writable = is_class_type(owner) ? access_path(context, file, nodes, operands[i]) == path_access::writable
                                                                           : !(place(operands[i]).value_or(0) & 1);
                                if (!writable) break;
                            }
                            const auto exact = projection && access == borrow_kind::view ? match_rank::read_reference : match_rank::exact;
                            candidate.ranks.push_back(types[i] == owner ? exact : match_rank::implicit);
                            continue;
                        }
                        const bool read_ref = p.reference && p.borrow == borrow_kind::view;
                        const auto rank = argument_rank(operands[i], params[i], true, true, specialized);
                        if (!rank) break;
                        candidate.ranks.push_back(read_ref && *rank == match_rank::exact ? match_rank::read_reference : *rank);
                    }
                    if (candidate.ranks.size() != operands.size()) continue;
                    viable.push_back(std::move(candidate));
                }
                const viable_overload* best = nullptr;
                for (const auto& candidate : viable) {
                    if (std::ranges::any_of(viable, [&](const auto& other) { return other.better_than(candidate); })) continue;
                    if (best) {
                        ambiguous = true;
                        file.binding_diagnostics.push_back({ site, language(msg::ambiguous_name, site.text(source)) });
                        return {};
                    }
                    best = &candidate;
                }
                if (!best) return {};
                if (!projection || viable.size() == 1) return best->id;
                const auto& writer = context.function_syntax(best->id);
                const auto& first = writer.parameters.front();
                if (writer.external() || writer.result_reference != borrow_kind::mut ||
                    (writer.has_receiver() ? writer.receiver_access != borrow_kind::mut : !first.reference || first.borrow != borrow_kind::mut))
                    return best->id;

                // Permission cannot break a tie between different index types
                // or between a template and an unrelated ordinary overload.
                for (const auto& candidate : viable) {
                    if (candidate.ranks.front() != match_rank::read_reference || candidate.deduced != best->deduced ||
                        !std::equal(candidate.ranks.begin() + 1, candidate.ranks.end(), best->ranks.begin() + 1)) continue;
                    const auto& fn = context.function_syntax(candidate.id);
                    if (fn.has_receiver() != writer.has_receiver() || fn.external() || fn.result_reference != borrow_kind::view) continue;
                    if (!candidate.deduced && !matching_access_overloads(candidate.id, best->id)) continue;
                    const auto owner = fn.has_receiver() ? types.front() : error;
                    if (!check_access(fn.visibility, candidate.id.file_index, fn.owner, site, {}, fn.friends, owner, false, fn.name)) continue;
                    if (*reader) {
                        ambiguous = true;
                        file.binding_diagnostics.push_back({ site, language(msg::ambiguous_name, site.text(source)) });
                        return {};
                    }
                    *reader = candidate.id;
                }
                if (*reader && !check_access(writer.visibility, best->id.file_index, writer.owner, site, {}, writer.friends,
                                             writer.has_receiver() ? types.front() : error, false, writer.name)) {
                    // The visible read overload still denotes read-only storage.
                    const auto selected = *reader;
                    reader->reset();
                    return selected;
                }
                return best->id;
            }

            bound_expression bind_selected_operator(node_id node, source_span site, std::vector<node_id> operands, symbol_id selected, type_symbol desired = error, std::optional<symbol_id> reader = {}) {
                call_expression call{ site, std::move(operands) };
                call.method = context.function_syntax(selected).has_receiver();
                file.bindings.insert_or_assign(node.index, selected);
                replace_operator(node, std::move(call));
                return bind_direct_call(node, std::get<call_expression>(syntax_at(node).value), selected, desired, error, reader);
            }

            std::optional<bound_expression> bind_operator_call(node_id node, token_kind op, source_span site, std::vector<node_id> operands) {
                bool ambiguous = false;
                std::optional<symbol_id> reader;
                if (const auto selected = select_operator(op, site, operands, ambiguous, &reader))
                    return bind_selected_operator(node, site, std::move(operands), *selected, error, reader);
                if (ambiguous) return bound_expression{};
                return {};
            }

            // Keep the suspension as an await node. The adapter is an ordinary
            // call, so its operand is evaluated once and its effects are visible.
            node_id await_input(node_id input, source_span site) {
                const auto type = expression(input).type;
                if (type == error || context.declarations.awaited_type(type) != error) return input;
                bool ambiguous = false;
                const auto adapter = select_operator(token_kind::await_expression, site, { &input, 1 }, ambiguous);
                if (!adapter) return input;
                const auto converted = append_bound(syntax_at(input).span, error_expression{}, {});
                file.syntax.tree.mutable_node(converted).unsafe_context = syntax_at(input).unsafe_context;
                const auto result = bind_selected_operator(converted, site, { input }, *adapter);
                file.expressions[converted.index] = result;
                return converted;
            }

            std::optional<bound_expression> derived_comparison(node_id node, binary_expression comparison) {
                using enum token_kind;
                const auto op = comparison.operation;
                if (op != bang_equals && op != less && op != greater && op != less_equals && op != greater_equals) return {};
                const auto base = op == bang_equals ? double_equals : three_way;
                if (!context.declarations.overloaded_operators.contains(base)) return {};
                const auto site = comparison.operator_span;
                bool ambiguous = false;
                std::vector args{ comparison.left, comparison.right };
                const auto id = select_operator(base, site, args, ambiguous);
                if (ambiguous) return bound_expression{};
                if (!id) return {};
                const auto input = append_bound(site, error_expression{}, {});
                const auto result = bind_selected_operator(input, site, std::move(args), *id);
                file.expressions[input.index] = result;
                if (result.type == error) return bound_expression{};
                const auto predicate = op == bang_equals ? bang : op;
                replace_operator(node, unary_expression{ predicate, input, site });
                return bound_expression{ boolean, prvalue, {}, bound_operator{ predicate, result.type, boolean } };
            }

            bound_expression bind_default_hash(node_id node, const call_expression& call) {
                const auto type = expression(call.arguments.front()).type;
                if (!is_struct_type(type) || context.declarations.erased(type) || return_type != usize_type) {
                    report(node, language(msg::invalid_default_hash));
                    return {};
                }
                std::optional<symbol_id> function;
                if (call.protocol_member == "$base_hash") {
                    const auto parent = context.declarations.native_definition(type).base;
                    if (parent == error) {
                        replace_operator(node, literal_expression{ std::uint64_t{} });
                        return { usize_type, prvalue, sized_integer{ usize_type, "0" } };
                    }
                    function = context.find_function(method_key(spelling(parent), library_roles::default_hash));
                } else if (target.templates) {
                    function = target.templates->protocol_template(library_roles::hash_fields, "hash_fields");
                }
                if (!function) {
                    report(node, language(msg::invalid_default_hash));
                    return {};
                }
                file.bindings.insert_or_assign(node.index, *function);
                const auto result = bind_direct_call(node, call, *function);
                if (result.type != usize_type && result.type != error) report(node, language(msg::invalid_default_hash));
                return result;
            }

            bound_expression default_equality(node_id node, binary_expression equality) {
                using enum token_kind;
                const auto type = expression(equality.left).type;
                const auto site = equality.operator_span;
                if (!is_native_type(type) || type != expression(equality.right).type || context.declarations.erased(type)) {
                    report(node, language(msg::invalid_operator_header));
                    return {};
                }
                const auto record = context.declarations.native_definition(type);
                std::optional<node_id> comparison;
                auto compare_part = [&](type_symbol part, std::optional<std::size_t> field, std::string_view name) {
                    auto project = [&](node_id input) {
                        const auto operation = field ? dot : plus;
                        bound_operator op{ operation, type, part };
                        if (field) op.field_index = *field;
                        return append_bound(site, unary_expression{ operation, input, site }, { part, lvalue, {}, op });
                    };
                    const auto left = project(equality.left);
                    const auto right = project(equality.right);
                    const binary_expression binary{ left, double_equals, right, site };
                    const auto check = append_bound(site, binary, {});
                    auto value = bind_operator_call(check, double_equals, site, { left, right });
                    if (!value && bind_binary(double_equals, part, part)) value = bind_binary_expression(binary);
                    if (!value || value->type != boolean) {
                        file.binding_diagnostics.push_back({ site, language(msg::field_not_comparable, name) });
                        return false;
                    }
                    file.expressions[check.index] = *value;
                    if (!comparison) comparison = check;
                    else comparison = append_bound(site, binary_expression{ *comparison, double_ampersand, check, site },
                        { boolean, prvalue, {}, bound_operator{ double_ampersand, boolean, boolean } });
                    return true;
                };
                if (record.base != error && !compare_part(record.base, {}, spelling(record.base))) return {};
                for (std::size_t i = 0; i < record.fields.size(); ++i) {
                    if (!check_field_access(record, i, site, type)) return {};
                    if (!compare_part(record.fields[i].second, i, record.fields[i].first)) return {};
                }
                if (!comparison) {
                    replace_operator(node, literal_expression{ true });
                    return { boolean, prvalue, true };
                }
                replace_operator(node, parenthesized_expression{ *comparison });
                return { boolean, prvalue };
            }

            bound_expression bind_control(node_id node, const control_expression& control) {
                bound_expression result{ void_type };
                if (control.kind == control_kind::transfer) {
                    result.noreturn = true;
                    return result;
                }
                auto graph = lower_value(file, nodes, node);
                std::vector<return_site> sites;
                for (const auto& block : graph.blocks) {
                    if (!block.reachable) continue;
                    block.for_each_result([&](node_id site) {
                        const auto& value = expression(site);
                        if (value.type == reflection) {
                            report(site, language(msg::reflection_value));
                            sites.push_back({site, error, {}});
                        } else if (!value.noreturn) sites.push_back({site, value.type, value.scalar});
                    });
                }
                if (!sites.empty()) {
                    if (std::ranges::contains(sites, error, &return_site::type)) return {};
                    const bool deferred = sites.size() == 1 && context.declarations.deferred_result(sites.front().type) != error;
                    auto expected = control.kind == control_kind::callback || deferred ? error : expected_value(node);
                    if (control.kind == control_kind::callback && graph.has_empty_exit) {
                        report(node, language(msg::missing_return, "lambda"));
                        return {};
                    }
                    if (graph.has_empty_exit) expected = is_optional(expected) ? element_type(expected) : error;
                    result = common_result(sites, expected);
                    for (const auto& site : sites) require_type(site.node, result.type, msg::match_value, result.scalar);
                    if (graph.has_empty_exit && result.type != void_type && result.type != error) {
                        result.type = optional_of(result.type);
                        result.optional_exit = true;
                        if (result.type == error) report(node, language(msg::optional_value));
                    }
                } else result.noreturn = !graph.can_fall_through();
                file.control_flow.insert_or_assign(node.index, std::move(graph));
                return result;
            }

            std::optional<bound_expression> bind_expression(node_id node, const syntax_value& value, std::span<const callable_range> pending = {}) {
                if (const auto* control = std::get_if<control_expression>(&value)) return bind_control(node, *control);
                if (const auto* selection = std::get_if<match_statement>(&value); selection && selection->form == match_form::value)
                    return bind_match_value(node, *selection);
                if (const auto* code = std::get_if<assembly_expression>(&value)) {
                    if (!return_type) report(node, language(msg::instruction_context));
                    if (code->bound_operands) bind_registers(node, *code);
                    for (const auto& statement : code->instructions) {
                        const auto* op = find_opcode(code->target, statement.mnemonic);
                        if (!op || !op->restriction) continue;
                        const auto reason = language(*op->restriction);
                        file.binding_diagnostics.push_back({ statement.span, language(msg::managed_instruction, op->mnemonic, reason) });
                    }
                    return bound_expression{ void_type, prvalue };
                }
                if (const auto* query = std::get_if<unevaluated_expression>(&value)) {
                    if (query->query == unevaluated_expression::nonthrowing) return bound_expression{ boolean };
                    if (!query->property.length) require_type(query->operand, boolean, msg::proof_condition);
                    if (query->message) {
                        if (const auto text = assertion_text(*query->message))
                            file.assertion_messages.insert_or_assign(node.index, assertion_message{text, {}});
                    }
                    return bound_expression{ void_type, prvalue };
                }
                if (const auto* caught = std::get_if<caught_value>(&value)) {
                    if (!caught->type.length) return bound_expression{ exception_type };
                    bool ambiguous = false;
                    const auto type = resolve_type(path_name(caught->type.text(source)), ambiguous);
                    return bound_expression{ type };
                }
                if (const auto* attempt = std::get_if<try_expression>(&value)) {
                    const bool statement = attempt->kind == try_kind::statement;
                    auto type = statement ? void_type : expression(attempt->body).converted_type();
                    bool bottom = attempt->kind == try_kind::forced && expression(attempt->body).noreturn;
                    if (attempt->kind == try_kind::value) {
                        std::vector<return_site> sites;
                        auto include = [&](node_id body) {
                            const auto& arm = expression(body);
                            if (!arm.noreturn) sites.push_back({ body, arm.type, arm.scalar });
                        };
                        include(attempt->body);
                        for (const auto& handler : attempt->handlers) include(handler.body);
                        bottom = sites.empty();
                        if (!sites.empty() && !std::ranges::contains(sites, error, &return_site::type)) {
                            type = common_result(sites, expected_value(node)).type;
                            require_type(attempt->body, type, msg::try_result);
                        }
                    }
                    for (const auto& handler : attempt->handlers) {
                        handler.for_each_pattern([&](auto member) {
                            if (!member) return;
                            const auto& pattern = expression(*member);
                            if (pattern.type != error && !(handler.binding && pattern.type == exception_type) && (!is_enum_type(pattern.type) ||
                                (!handler.binding && !std::holds_alternative<std::int32_t>(pattern.constant)))) {
                                report(*member, language(msg::exception_type), source_problem::exception_type);
                            }
                        });
                        if (handler.guard) require_type(*handler.guard, boolean, msg::match_guard);
                        if (!statement) require_type(handler.body, type, msg::try_result);
                    }
                    if (statement) return std::nullopt;
                    if (attempt->kind == try_kind::optional && type == void_type) return bound_expression{ void_type };
                    if (attempt->kind == try_kind::optional && type != error) {
                        const auto wrapped = optional_of(type);
                        if (wrapped == error) {
                            report(node, language(msg::optional_value), source_problem::invalid_optional);
                            return bound_expression{};
                        }
                        type = wrapped;
                    }
                    bound_expression result{type};
                    result.noreturn = bottom;
                    return result;
                }
                if (const auto found = file.constant_references.find(node.index); found != file.constant_references.end()) {
                    // Copy the value, never a storage binding from a different file.
                    const auto id = found->second;
                    const auto& owner = context.files[id.file_index];
                    const auto& variable = std::get<variable_symbol>(context[id].value);
                    const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                    const auto* initial = owner.expression_for(decl.initializer);
                    if (!initial) {
                        report(node, language(msg::constant_required));
                        return bound_expression{};
                    }
                    bound_expression result{ initial->converted_type(), prvalue, initial->converted_constant() };
                    result.scalar = context[id].scalar;
                    if (const auto* path = std::get_if<qualified_name_expression>(&value); path && path->qualifier.text(source) == context[id].name) {
                        const auto site = path->member;
                        const auto input = append_bound(path->qualifier, name_expression{}, result);
                        file.constant_references.erase(node.index);
                        file.constant_references.emplace(input.index, id);
                        replace_operator(node, unary_expression{ token_kind::dot, input, site });
                        return bind_member(node, expression(input), site);
                    }
                    return result;
                }
                if (const auto found = file.function_addresses.find(node.index); found != file.function_addresses.end())
                    return bind_function_address(node, found->second);
                if (std::holds_alternative<null_expression>(value)) return bound_expression{ null_pointer, prvalue };
                if (const auto* layout = std::get_if<layout_expression>(&value)) {
                    const bool by_value = layout->operand && !layout->type.length;
                    const bool pack_type = layout->reflect && by_value && bindings && bindings->elements.contains(layout->operand->index) &&
                        nodes[layout->operand->index].span.text(source) == bindings->pack_name;
                    const auto type = pack_type ? bindings->pack.at(bindings->elements.at(layout->operand->index)).type :
                        by_value ? expression(*layout->operand).type : resolve_storage(path_name(layout->type.text(source)));
                    if (layout->reflect) {
                        if (type == error) {
                            if (!by_value) report(node, language(msg::unknown_type, layout->type.text(source)));
                            return bound_expression{};
                        }
                        target.record_reflection(node, reflection_value{ reflection_value::kind::type, type });
                        return bound_expression{ reflection };
                    }
                    if (by_value && type == error) return bound_expression{};
                    if (!require_complete(node, type)) return bound_expression{};
                    if (layout->field.length) return bind_offset(node, type, layout->field);
                    const auto storage = context.declarations.value_layout(type);
                    if (!storage.size) {
                        report(node, language(msg::storage_required));
                        return bound_expression{};
                    }
                    const auto bytes = layout->alignment ? storage.alignment : storage.size;
                    return bound_expression{ usize_type, prvalue, sized_integer{ usize_type, std::to_string(bytes) } };
                }
                if (nodes[node.index].query && target.templates) {
                    const bool result = target.templates->check_query(target, node, bindings);
                    std::get<literal_expression>(file.syntax.tree.nodes[node.index].value).value = result;
                    return bound_expression{ boolean, prvalue, result };
                }
                if (const auto* literal = std::get_if<literal_expression>(&value)) return bind_literal(node, *literal);
                if (const auto* ref = std::get_if<name_expression>(&value)) {
                    if (ref->contract_result) {
                        bound_expression result{ return_type.value_or(error) };
                        result.scalar = return_scalar;
                        return result;
                    }
                    if (machine_body && !file.symbol_for(node)) {
                        const auto span = nodes[node.index].span;
                        if (auto storage = bind_register_storage(node, span)) return *storage;
                        report(node, language(msg::undeclared_name, span.text(source)));
                        return bound_expression{};
                    }
                    auto value = bind_name(node);
                    if (is_optional(value.type) && present.contains(node.index)) narrow(value);
                    refine_type(node, value);
                    return value;
                }
                if (const auto* array = std::get_if<array_expression>(&value)) return bind_array(node, *array);
                if (const auto* item = std::get_if<subscript_expression>(&value)) {
                    demand(item->array);
                    demand(item->index);
                    for (auto index : item->additional) demand(index);
                    const auto receiver = expression(item->array).type;
                    if (is_native_type(receiver) && (context.declarations.overloaded_operators.contains(token_kind::index_get) ||
                        context.declarations.overloaded_operators.contains(token_kind::index_set))) {
                        const auto entry = *item;
                        if (item->assignment_target && context.declarations.overloaded_operators.contains(token_kind::index_set)) {
                            overloaded_indices.emplace(node.index, entry);
                            return bound_expression{ void_type };
                        }
                        if (auto result = bind_operator_call(node, token_kind::index_get, entry.site, index_arguments(entry))) {
                            overloaded_indices.emplace(node.index, entry);
                            return result;
                        }
                    }
                    if (!item->additional.empty()) {
                        report(node, language(msg::index_not_readable));
                        return bound_expression{};
                    }
                    if (is_integer(receiver)) {
                        const auto offset = bit_position(item->index);
                        if (!offset) return bound_expression{};
                        if (*offset >= integer_width(receiver)) {
                            report(item->index, language(msg::bit_field_width));
                            file.binding_diagnostics.back().detail = binding_diagnostic::index_range{item->index, integer_width(receiver)};
                            return bound_expression{};
                        }
                        const auto operand = item->array;
                        const auto site = item->site;
                        // The folded index has no run-time effects. Keep array
                        // indexing and its bounds analysis out of integer code.
                        replace_operator(node, unary_expression{ token_kind::open_bracket, operand, site });
                        bound_operator op{ token_kind::open_bracket, receiver, boolean };
                        op.bit_storage = receiver;
                        op.bit_offset = *offset;
                        return bound_expression{ boolean, prvalue, fold_unary(op, expression(operand).constant), op };
                    }
                    return bind_subscript(*item);
                }
                if (const auto* name = std::get_if<qualified_name_expression>(&value)) return bind_qualified_name(node, *name);
                if (const auto* group = std::get_if<parenthesized_expression>(&value)) {
                    const auto& inner = expression(group->expression);
                    if (const auto it = target.reflections.find(group->expression.index); it != target.reflections.end())
                        target.record_reflection(node, it->second);
                    else if (const auto kind = file.reflection_kinds.find(group->expression.index); kind != file.reflection_kinds.end())
                        file.reflection_kinds.insert_or_assign(node.index, kind->second);
                    bound_expression result{ inner.type, inner.source_category(), inner.constant };
                    result.scalar = inner.scalar;
                    result.noreturn = inner.noreturn;
                    return result;
                }
                if (const auto* call = std::get_if<call_expression>(&value)) {
                    if (call->method && !call->arguments.empty()) demand(call->arguments.front());
                    if (call->protocol_member == "$base_hash" || call->protocol_member == "$hash_fields")
                        return bind_default_hash(node, *call);
                    if (call->method && !call->arguments.empty()) {
                        const auto it = target.reflections.find(call->arguments.front().index);
                        const auto operation = call->name.text(source);
                        const bool annotation = operation == "has" || operation == "get" || operation == "get_all";
                        if (it != target.reflections.end() && (!it->second.sequence() || (it->second.category == reflection_kind::annotations && annotation)))
                            return reflect_call(node, *call, it->second, pending);
                        if (annotation) {
                            const auto category = file.reflection_kinds.find(call->arguments.front().index);
                            if (category != file.reflection_kinds.end() && category->second == reflection_kind::annotations)
                                return reflect_call(node, *call, reflection_value{reflection_kind::annotations}, pending, true);
                        }
                    }
                    if (std::ranges::any_of(call->arguments, [&](node_id arg) { return target.reflections.contains(arg.index) && !target.reflections.at(arg.index).sequence(); })) {
                        report(node, language(msg::reflection_value));
                        return bound_expression{};
                    }
                    auto result = bind_call(node, *call, pending);
                    // is_literal folds the call into a boolean during binding.
                    // Import and contract checks only apply to surviving calls.
                    call = std::get_if<call_expression>(&syntax_at(node).value);
                    if (!call) return result;
                    if (result.type != error) {
                        const auto id = file.symbol_for(node);
                        const auto* external = id && std::holds_alternative<function_symbol>(context[*id].value)
                            ? callee_declaration(*id).external() : nullptr;
                        const bool optional = external && external->optional();
                        if (call->optional_import != optional) {
                            report(node, language(optional ? msg::optional_import_call : msg::unexpected_optional_call),
                                   optional ? source_problem::optional_call : source_problem::ordinary_call);
                            return bound_expression{};
                        }
                        if (optional && result.type != void_type) result = optional_call_result(result, optional_of(result.type));
                        if (call->forward_import) check_import_fallback(node, id, result.type);
                    }
                    if (call->contract && result.type != error && !valid_contract_call(node, *call, result))
                        report(node, language(msg::contract_function));
                    return result;
                }
                if (const auto* unary = std::get_if<unary_expression>(&value)) {
                    demand(unary->operand);
                    if (unary->operation == token_kind::dot && is_descriptor(expression(unary->operand).type))
                        return descriptor_property(node, expression(unary->operand).type, unary->operator_span);
                    if (unary->operation == token_kind::dot && target.reflections.contains(unary->operand.index))
                        return metadata_property(node, target.reflections.at(unary->operand.index), unary->operator_span);
                    if (unary->operation == token_kind::dot && unary->operator_span.text(source) == "length" &&
                        is_array_type(expression(unary->operand).type) && file.reflection_kinds.contains(unary->operand.index))
                        return bound_expression{usize_type, prvalue, {}, bound_operator{token_kind::dot, expression(unary->operand).type, usize_type}};
                    if (unary->operation == token_kind::dot && namespace_prefixes.erase(unary->operand.index)) {
                        const qualified_name_expression path{nodes[unary->operand.index].span, 0, unary->operator_span};
                        if (!unary->path_prefix || enumerator_prefix(path)) return bind_type_member(path);
                        namespace_prefixes.insert(node.index);
                        return bound_expression{};
                    }
                    if (unary->operation == token_kind::dot) {
                        if (!dereference_for_member(unary->operand, unary->operator_span)) return bound_expression{};
                        unary = std::get_if<unary_expression>(&syntax_at(node).value);
                    }
                    if (unary->operation == token_kind::await_expression) {
                        auto suspension = *unary;
                        const auto input = await_input(suspension.operand, suspension.operator_span);
                        if (input.index != suspension.operand.index) {
                            suspension.operand = input;
                            replace_operator(node, suspension);
                        }
                        return bind_unary_expression(node, suspension);
                    }
                    if (auto result = bind_operator_call(node, unary->operation, unary->operator_span, { unary->operand })) return result;
                    if (!implicit_operands(unary->operation, unary->operator_span, unary->operand)) return bound_expression{};
                    return bind_unary_expression(node, *unary);
                }
                if (const auto* binary = std::get_if<binary_expression>(&value)) {
                    demand(binary->left);
                    demand(binary->right);
                    if (binary->operation == token_kind::coalesce && destinations.discarded_expressions.contains(node.index)) {
                        const auto left = expression(binary->left).type;
                        if (fallback_type(left) != error)
                            return bound_expression{ void_type, prvalue, {}, bound_operator{ binary->operation, left, void_type } };
                    }
                    if (binary->match_label) {
                        if (context.declarations.is_data_enum(expression(binary->left).type) || context.declarations.is_variant(expression(binary->left).type))
                            return bind_binary_expression(*binary);
                        if (const auto* path = std::get_if<qualified_name_expression>(&nodes[binary->right.index].value);
                            path && path->pattern_arity) {
                            report(binary->right, language(msg::variant_pattern));
                            return bound_expression{};
                        }
                    }
                    if ((binary->operation == token_kind::double_equals || binary->operation == token_kind::bang_equals) &&
                        target.reflections.contains(binary->left.index) && target.reflections.contains(binary->right.index)) {
                        const auto& lhs = target.reflections.at(binary->left.index);
                        const auto& rhs = target.reflections.at(binary->right.index);
                        if (lhs.category == reflection_value::kind::type && rhs.category == reflection_value::kind::type)
                            return bound_expression{ boolean, prvalue, (lhs.owner == rhs.owner) == (binary->operation == token_kind::double_equals) };
                    }
                    if ((binary->operation == token_kind::double_equals || binary->operation == token_kind::bang_equals) &&
                        (expression(binary->left).type == reflected_type || expression(binary->right).type == reflected_type)) {
                        for (const auto operand : {binary->left, binary->right}) {
                            auto& value = expression(operand);
                            if (value.type == reflected_type) continue;
                            const auto it = target.reflections.find(operand.index);
                            if (it == target.reflections.end() || it->second.category != reflection_kind::type) {
                                report(node, language(msg::reflection_operation));
                                return bound_expression{};
                            }
                            auto handle = std::make_shared<array_value>();
                            handle->descriptor = std::make_shared<reflection_value>(it->second);
                            value = {reflected_type, prvalue, constant_array{std::move(handle)}};
                        }
                        return bound_expression{boolean, prvalue, {}, bound_operator{binary->operation, reflected_type, boolean}};
                    }
                    if (binary->default_equality) return default_equality(node, *binary);
                    const auto lhs = expression(binary->left).type;
                    const auto rhs = expression(binary->right).type;
                    if (bitfloat_conversion(context.declarations, lhs, rhs)) {
                        const auto operation = *binary;
                        // Mixed floating arithmetic selects by format, independent
                        // of operand order or the value of a floating literal.
                        const auto promotes = [&](node_id input, type_symbol from, type_symbol to) {
                            return is_integer(from) ? lossless_bitfloat(context.declarations, from, to, expression(input).constant)
                                                    : lossless_bitfloat(context.declarations, from, to);
                        };
                        if (promotes(operation.left, lhs, rhs)) {
                            if (!promote_bitfloat(operation.left, rhs)) return bound_expression{};
                        } else if (promotes(operation.right, rhs, lhs)) {
                            if (!promote_bitfloat(operation.right, lhs)) return bound_expression{};
                        } else {
                            file.binding_diagnostics.push_back({ operation.operator_span, language(msg::binary_operator,
                                operation.operator_text(source), spelling(lhs), spelling(rhs)) });
                            file.binding_diagnostics.back().detail = binding_diagnostic::invalid_operator{lhs, rhs};
                            return bound_expression{};
                        }
                        binary = &std::get<binary_expression>(syntax_at(node).value);
                    }
                    if (auto result = bind_operator_call(node, binary->operation, binary->operator_span, { binary->left, binary->right })) return result;
                    if (auto result = derived_comparison(node, *binary)) return result;
                    if (!implicit_operands(binary->operation, binary->operator_span, binary->left, binary->right)) return bound_expression{};
                    return bind_binary_expression(*binary);
                }
                if (const auto* assignment = std::get_if<assignment_expression>(&value)) {
                    if (const auto it = property_writes.find(assignment->target.index); it != property_writes.end())
                        return bind_property_update(node, *assignment, it->second);
                    if (const auto* getter = std::get_if<call_expression>(&syntax_at(assignment->target).value);
                        getter && getter->protocol_member == "$get")
                        return bind_property_update(node, *assignment, { getter->arguments.front(), getter->name });
                    if (const auto it = overloaded_indices.find(assignment->target.index); it != overloaded_indices.end()) {
                        if (auto result = bind_index_update(node, *assignment, it->second)) return result;
                        assignment = std::get_if<assignment_expression>(&syntax_at(node).value);
                    }
                    return bind_assignment(node, *assignment);
                }
                if (const auto* invalid = std::get_if<invalid_pack>(&value)) {
                    using enum invalid_pack::reason;
                    if (invalid->cause == empty_fold) {
                        const auto op = invalid->operation.text(source);
                        if (op == "+" || op == "*" || op == "|" || op == "^") {
                            const std::string seed = op == "*" ? "1" : "0";
                            const auto pack = std::string(invalid->pack.text(source));
                            const auto join = " " + std::string(op) + " ... " + std::string(op) + " ";
                            const auto example = "(" + (invalid->left ? seed + join + pack : pack + join + seed) + ")";
                            report(node, language(msg::fold_seed, op, example, seed));
                        } else report(node, language(msg::fold_empty, op));
                    } else report(node, language(invalid->cause == fold ? msg::fold_invalid : msg::pack_invalid));
                    return bound_expression{};
                }
                if (std::holds_alternative<fold_marker>(value) || std::holds_alternative<error_expression>(value)) return bound_expression{};
                return std::nullopt;
            }

            bound_expression bind_literal(node_id node, const literal_expression& literal) {
                auto value = literal_value(nodes, source, node, literal);
                if (value.type == error) report(node, language(msg::integer_range), source_problem::integer_range);
                return value;
            }

            bound_expression bind_array(node_id node, const array_expression& array) {
                const auto destination = optional_base(expected_value(node));
                if (is_fixed_array(destination)) {
                    if (!array.elements.empty() && array.elements.size() != fixed_length(destination)) {
                        report(node, language(msg::fixed_length));
                        file.binding_diagnostics.back().detail = binding_diagnostic::array_size{node, destination};
                    }
                    for (const auto item : array.elements) require_type(item, fixed_element(destination), msg::initializer);
                    return { destination, prvalue };
                }
                if (array.elements.empty()) {
                    report(node, language(msg::array_empty));
                    file.binding_diagnostics.back().detail = binding_diagnostic::array_size{node, destination};
                    return {};
                }
                if (is_array_type(destination)) {
                    const auto element = element_type(destination);
                    if (context.declarations.contains_reference(element)) {
                        report(node, language(msg::address_escape));
                        return {};
                    }
                    auto values = std::make_shared<array_value>();
                    for (auto item : array.elements) {
                        if (!require_type(item, element, msg::initializer)) return {};
                        if (!values) continue;
                        auto value = expression(item).converted_constant();
                        if (std::holds_alternative<std::monostate>(value)) values.reset();
                        else values->elements.push_back(std::move(value));
                    }
                    bound_expression result{ destination, prvalue };
                    if (values) result.constant = std::move(values);
                    return result;
                }
                // A common type, if present, accepts every earlier candidate.
                // Incomparable types can still have a common type later on.
                auto element = void_type;
                bool variants = false;
                for (const auto item : array.elements) {
                    const auto& value = expression(item);
                    if (value.noreturn) continue;
                    if (value.type == error) return {};
                    variants |= context.declarations.is_variant(value.type);
                    if (element == void_type || value_conversion(context.declarations, element, value.type)) element = value.type;
                }
                if (variants && target.templates) {
                    std::vector<type_symbol> types;
                    for (const auto item : array.elements)
                        if (!expression(item).noreturn) types.push_back(expression(item).type);
                    if (const auto common = target.templates->common_enum(types); common != error) element = common;
                }
                if ((native_memory(element) && !is_native_type(element)) || context.declarations.contains_reference(element)) {
                    pending_inline_arrays.insert(node.index);
                    return {};
                }
                if (array_rank(element) == 255) {
                    report(node, language(msg::array_dimensions));
                    return {};
                }
                bound_expression result{ array_of(element), prvalue };
                auto values = std::make_shared<array_value>();
                for (const auto item : array.elements) {
                    auto& value = expression(item);
                    if (value.noreturn && element != void_type) {
                        value.conversion_target = element;
                        values.reset();
                        continue;
                    }
                    if (context.declarations.accepts_variant(element, value.type)) {
                        value.apply_conversion(implicit_conversion::variant_wrap, element);
                        values.reset();
                        continue;
                    }
                    const auto conversion = value_conversion(context.declarations, value.type, element);
                    if (!conversion || element == void_type) {
                        report(item, language(msg::array_elements));
                        if (!value.scalar && element != void_type) file.binding_diagnostics.back().detail = binding_diagnostic::expected_value{item, element};
                        return {};
                    }
                    value.apply_conversion(*conversion, element);
                    if (std::holds_alternative<std::monostate>(value.constant)) values.reset();
                    if (values) values->elements.push_back(value.converted_constant());
                }
                if (values) result.constant = std::move(values);
                return result;
            }

            bound_expression bind_subscript(const subscript_expression& item) {
                const auto& array = expression(item.array);
                if (array.type == error) return {};
                if (const auto ptr = context.declarations.span_pointer(array.type); ptr != error) {
                    if (!require_type(item.index, usize_type, msg::array_index)) return {};
                    return { pointee(ptr), lvalue };
                }
                if (is_text(array.type)) {
                    if (!require_type(item.index, usize_type, msg::array_index)) return {};
                    const auto index = expression(item.index).converted_constant();
                    if (const auto* position = std::get_if<sized_integer>(&index)) {
                        const auto length = known_length(context, file, nodes, item.array);
                        if (length && position->low_bits() >= *length) {
                            report(item.index, language(msg::array_bounds, position->decimal, std::to_string(*length)));
                            file.binding_diagnostics.back().detail = binding_diagnostic::index_range{item.index, *length};
                            return {};
                        }
                    }
                    return { text_unit(array.type), prvalue, fold_text_unit(array.type, array.constant, index) };
                }
                if (is_fixed_array(array.type) || (is_pointer(array.type) && pointee(array.type) != void_type)) {
                    if (!is_integer(expression(item.index).type)) {
                        report(item.index, language(msg::memory_index), source_problem::non_integer_index);
                        return {};
                    }
                    const auto element = is_pointer(array.type) ? pointee(array.type) : fixed_element(array.type);
                    if (!require_complete(item.array, element)) return {};
                    return { element, lvalue };
                }
                if (!is_array_type(array.type)) {
                    report(item.array, language(msg::array_required, spelling(array.type)));
                    return {};
                }
                if (!require_type(item.index, integer, msg::array_index)) return {};
                if (auto issue = array_bounds_error(context, file, nodes, item)) {
                    file.binding_diagnostics.push_back(std::move(*issue));
                    return {};
                }
                return { element_type(array.type), lvalue, fold_subscript(array.constant, expression(item.index).converted_constant()) };
            }

            bound_expression bind_operand_property(source_span member) {
                const auto property = member.text(source);
                bound_operator op{ token_kind::dot, machine_operand, machine_operand };
                if (property == "bit_width") {
                    op.property = operand_property::bit_width;
                    op.result_type = integer;
                } else if (property == "is_signed") {
                    op.property = operand_property::is_signed;
                    op.result_type = boolean;
                } else if (property == "is_constant") {
                    op.property = operand_property::is_constant;
                    op.result_type = boolean;
                } else if (property == "constant") {
                    op.property = operand_property::constant;
                    op.result_type = integer_type(64, true);
                } else if (property == "operation") {
                    op.property = operand_property::operation;
                    const auto found = context.declarations.types.find(machine::operation_type);
                    if (found == context.declarations.types.end()) {
                        file.binding_diagnostics.push_back({ member, language(msg::unknown_type, machine::operation_type) });
                        return {};
                    }
                    op.result_type = found->second;
                } else if (property == "left" || property == "right") {
                    op.property = property == "left" ? operand_property::left : operand_property::right;
                } else {
                    if (member.length) {
                        file.binding_diagnostics.push_back({ member, language(msg::unknown_member, "operand", property) });
                        file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::member;
                    }
                    return {};
                }
                return { op.result_type, prvalue, {}, op };
            }

            bool check_access(member_visibility visibility, std::size_t owner_file, source_span owner, source_span use, std::string_view name, std::span<const friend_declaration> friends, type_symbol receiver = error, bool diagnose = true, source_span declaration = {}) {
                const member_access_scope scope{context, file, source, caller, access_owner};
                if (scope.allows(visibility, owner_file, owner, friends, receiver)) return true;
                if (!diagnose) return false;
                const auto level = visibility_spelling(visibility);
                file.binding_diagnostics.push_back({ use, language(msg::member_inaccessible, name, level) });
                if (owner_file == file.scope.file_index && declaration.length)
                    file.binding_diagnostics.back().detail = binding_diagnostic::restricted_member{declaration, visibility};
                return false;
            }

            bool check_field_access(const native_type& record, std::size_t index, source_span use, type_symbol receiver = error, bool diagnose = true) {
                if (index >= record.visibility.size() || record.visibility[index] == member_visibility::public_) return true;
                const auto& tree = context.files[record.file_index].syntax.tree;
                const auto& declaration = std::get<native_type_declaration>(tree[node_id{ record.node_index }].value);
                const auto& field = declaration.fields->at(index);
                return check_access(record.visibility[index], record.file_index, declaration.name, use, record.fields[index].first, field.friends, receiver, diagnose, field.name);
            }

            const reflection_value* reflected_binding(symbol_id id) const {
                if (id.file_index != file.scope.file_index) return nullptr;
                const auto* local = std::get_if<variable_symbol>(&context[id].value);
                if (!local || !local->type || (*local->type != reflection && !is_array_type(*local->type))) return nullptr;
                const auto* decl = std::get_if<variable_declaration>(&nodes[local->declaration.index].value);
                if (!decl) return nullptr;
                const auto found = target.reflections.find(decl->initializer.index);
                return found == target.reflections.end() ? nullptr : &found->second;
            }

            bound_expression descriptor_property(node_id node, type_symbol receiver, source_span member) {
                if (!target.templates || !member.length) return {};
                return target.templates->project_descriptor(target, node, receiver, member.text(source), caller, access_owner);
            }

            bound_expression metadata_property(node_id node, const reflection_value& descriptor, source_span property) {
                if (!target.templates) {
                    report(node, language(msg::reflection_operation));
                    return {};
                }
                auto visible = [&](const reflection_value& item) {
                    if (item.category == reflection_value::kind::field)
                        return check_field_access(context.declarations.native_definition(item.owner), item.index, property, descriptor.owner, false);
                    const auto& fn = context.function_syntax(item.function);
                    return check_access(fn.visibility, item.function.file_index, fn.owner, property, {}, fn.friends, descriptor.owner, false);
                };
                if (!property.length) return {};
                auto result = target.templates->reflect(target, node, descriptor, property.text(source), visible);
                nodes = file.syntax.tree.nodes;
                return result;
            }

            // The parser keeps a possible qualified type argument as one name.
            // Resolve a descriptor path with the same rules as ordinary member access.
            bound_expression reflected_argument(node_id node, reflection_value descriptor) {
                const auto span = nodes[node.index].span;
                const auto path = span.text(source);
                auto dot = path.find('.');
                if (dot == path.npos) target.record_reflection(node, std::move(descriptor));
                while (dot != path.npos) {
                    const auto start = path.find_first_not_of(" \t\r\n", dot + 1);
                    if (start == path.npos || path[start] == '.') {
                        report(node, language(msg::reflection_operation));
                        return {};
                    }
                    dot = path.find('.', start);
                    const auto end = path.find_last_not_of(" \t\r\n", dot == path.npos ? dot : dot - 1);
                    const auto member = metadata_property(node, descriptor, { span.offset + start, end + 1 - start });
                    if (member.type != reflection && !(is_array_type(member.type) && target.reflections.contains(node.index))) {
                        target.reflections.erase(node.index);
                        file.reflection_kinds.erase(node.index);
                        if (dot == path.npos) return member;
                        report(node, language(msg::reflection_operation));
                        return {};
                    }
                    if (dot != path.npos) descriptor = target.reflections.at(node.index);
                }
                return { reflection };
            }

            bound_expression reflect_call(node_id node, call_expression call, const reflection_value& descriptor, std::span<const callable_range> pending, bool projected = false) {
                using kind = reflection_value::kind;
                const auto operation = call.name.text(source);
                auto invalid = [&]() -> bound_expression {
                    report(node, language(msg::reflection_operation));
                    return {};
                };
                const auto metadata = call.arguments.front();
                call.arguments.erase(call.arguments.begin());
                call.instruction = instruction_kind::none;
                if (descriptor.category == kind::annotations) {
                    if (call.template_arguments.size() != 1 || !call.arguments.empty() || !call.labels.empty()) return invalid();
                    const auto argument = syntax_at(call.template_arguments.front()).span;
                    bool ambiguous = false;
                    const auto type = resolve_type(path_name(argument.text(source)), ambiguous);
                    if (ambiguous || !annotation_definition(context, type)) {
                        file.binding_diagnostics.push_back({ argument, language(msg::annotation_type) });
                        return {};
                    }
                    if (projected) {
                        file.reflection_queries[node.index].annotation = type;
                        if (operation == "has") return { boolean };
                        if (operation == "get") return { type };
                        file.reflection_kinds.insert_or_assign(node.index, kind::sequence);
                        return { array_of(type) };
                    }
                    reflection_value matches{ kind::sequence };
                    matches.element = type;
                    for (const auto& item : descriptor.items)
                        if (item.owner == type) matches.items.push_back(item);
                    if (operation == "has") return { boolean, prvalue, !matches.items.empty() };
                    if (operation == "get_all") {
                        if (!target.templates) return invalid();
                        return target.templates->reflection_sequence(target, node, std::move(matches));
                    }
                    if (operation != "get") return invalid();
                    if (matches.items.size() != 1) {
                        report(node, language(msg::annotation_count));
                        return {};
                    }
                    return { type, prvalue, matches.items.front().constant };
                }
                if (descriptor.category == kind::field) {
                    const bool write = operation == "set";
                    if ((!write && operation != "get") || call.arguments.size() != (write ? 2 : 1) || !call.labels.empty()) return invalid();
                    const auto object = call.arguments.front();
                    const auto& receiver = expression(object);
                    if (receiver.type == error) return {};
                    const auto& record = context.declarations.native_definition(descriptor.owner);
                    if (!is_native_type(receiver.type) || !context.declarations.derives(receiver.type, descriptor.owner) || record.cpp_object) return invalid();
                    if (record.is_union && !nodes[node.index].unsafe_context) return invalid();
                    if (!nodes[node.index].unsafe_context && !check_field_access(record, descriptor.index, call.name, receiver.type)) return {};
                    // The descriptor is resolved now. All later passes see
                    // the same projection and assignment as a named field.
                    bound_operator op{ token_kind::dot, descriptor.owner, record.fields.at(descriptor.index).second };
                    op.field_index = descriptor.index;
                    bound_expression value{ op.result_type, is_class_type(receiver.type) ? prvalue : receiver.category, fold_unary(op, receiver.constant), op };
                    auto field = write ? metadata : node;
                    file.bindings.erase(field.index);
                    target.reflections.erase(field.index);
                    replace_operator(field, unary_expression{ token_kind::dot, object, call.name });
                    if (!write) return value;
                    file.expressions[field.index] = std::move(value);
                    const assignment_expression assignment{ field, token_kind::equals, call.arguments.back(), call.name };
                    replace_operator(node, assignment);
                    return bind_assignment(node, assignment);
                }
                if (operation != "invoke" || (descriptor.category != kind::constructor && descriptor.category != kind::method && descriptor.category != kind::function)) return invalid();
                if (descriptor.category == kind::constructor) {
                    const auto& record = context.declarations.native_definition(descriptor.owner);
                    if (record.abstract) return invalid();
                    if (target.templates && !target.templates->prepare_destructor(target, call.name, descriptor.owner)) return invalid();
                    file.record_constructors.insert_or_assign(node.index, descriptor.owner);
                }
                call.method = descriptor.category == kind::method && context.function_syntax(descriptor.function).has_receiver();
                if (call.method && (call.arguments.empty() || !is_native_type(expression(call.arguments.front()).type))) return invalid();
                auto method = descriptor.function;
                if (call.method && context.function_syntax(method).interface_default) {
                    if (!target.templates) return invalid();
                    const auto receiver = expression(call.arguments.front()).type;
                    template_registry::default_lookup lookup{ method };
                    const auto instance = target.templates->default_method(target, receiver, call, bindings, lookup);
                    nodes = file.syntax.tree.nodes;
                    if (!instance) return invalid();
                    if (target.probing()) return lookup.probe;
                    method = *instance;
                }
                replace_operator(node, std::move(call));
                const auto& invocation = std::get<call_expression>(syntax_at(node).value);
                if (descriptor.implicit_constructor) return bind_call(node, invocation, pending, true);
                file.bindings.insert_or_assign(node.index, method);
                return bind_direct_call(node, invocation, method, error, descriptor.owner);
            }

            bound_expression bind_offset(node_id node, type_symbol type, source_span field) {
                const auto path = path_name(field.text(source));
                auto remaining = std::string_view(path);
                std::size_t offset = 0;
                for (;;) {
                    if (!is_struct_type(type)) {
                        report(node, language(msg::offset_field));
                        return {};
                    }
                    const auto dot = remaining.find('.');
                    const auto name = remaining.substr(0, dot);
                    const auto base = context.declarations.field_owner(type, name);
                    const auto& record = context.declarations.native_definition(base == error ? type : base);
                    const auto member = std::ranges::find_if(record.fields, [&](const auto& item) { return item.first == name; });
                    if (member == record.fields.end() || record.properties.contains(name)) {
                        file.binding_diagnostics.push_back({ field, language(msg::unknown_member, record.name, name) });
                        return {};
                    }
                    const auto storage = context.declarations.layout_of(base);
                    if (!storage.size) {
                        report(node, language(msg::storage_required));
                        return {};
                    }
                    if (!check_field_access(record, member - record.fields.begin(), field, type)) return {};
                    offset += storage.offsets[member - record.fields.begin()];
                    if (dot == remaining.npos) break;
                    remaining.remove_prefix(dot + 1);
                    type = member->second;
                }
                return { usize_type, prvalue, sized_integer{ usize_type, std::to_string(offset) } };
            }

            void narrow(bound_expression& value) {
                value.narrowed_from = value.type;
                value.type = element_type(value.type);
                value.constant = fold_unary({ token_kind::unwrap, value.narrowed_from, value.type }, value.constant);
            }

            bound_expression unwrap(const bound_expression& operand, bool check) {
                const bound_operator op{ token_kind::unwrap, operand.type, element_type(operand.type) };
                bound_expression result{ op.result_type, operand.category, fold_unary(op, operand.constant), op };
                if (operand.designates_storage()) result.category = lvalue;
                result.throws_empty = check && std::holds_alternative<std::monostate>(result.constant);
                if (result.throws_empty) file.syntax.has_exception_syntax = true;
                return result;
            }

            bool has_member(type_symbol type, std::string_view name) const {
                if (!is_native_type(type)) return true;
                if (name == "name" && context.declarations.has_enumerator_name(type)) return true;
                const auto& record = context.declarations.native_definition(type);
                if (context.declarations.field_owner(type, name) != error || context.functions.contains(method_key(record.name, name))) return true;
                if (auto group = context.methods.find(type); group != context.methods.end() && group->second.contains(name)) return true;
                if (auto group = context.method_templates.find(type); group != context.method_templates.end() && group->second.contains(name)) return true;
                bool ambiguous = false;
                if (context.lookup_extension(file.scope, type, {}, name, ambiguous) || ambiguous) return true;
                return context.lookup_extension(file.scope, type, {}, "$get$" + std::string(name), ambiguous).has_value() || ambiguous;
            }

            // Stop at the first layer declaring the name, even if that
            // declaration is inaccessible or none of its overloads fit.
            bool dereference_for_member(node_id receiver, source_span member, std::string_view protocol = {}) {
                if (!context.declarations.overloaded_operators.contains(token_kind::star)) return true;
                std::set<type_symbol> seen;
                const auto name = protocol.empty() ? member.text(source) : protocol;
                while (!has_member(expression(receiver).type, name)) {
                    const auto type = expression(receiver).type;
                    bool ambiguous = false;
                    std::optional<symbol_id> reader;
                    const auto id = select_operator(token_kind::star, member, std::span(&receiver, 1), ambiguous, &reader);
                    if (ambiguous) return false;
                    if (!id || context.function_syntax(*id).result_reference == borrow_kind::none) return true;
                    if (!seen.insert(type).second) {
                        file.binding_diagnostics.push_back({ member, language(msg::recursive_dereference) });
                        return false;
                    }
                    if (!apply_user_conversion(receiver, *id, error, reader)) return false;
                }
                return true;
            }

            node_id member_receiver(node_id input, bool check = true) {
                while (is_optional(expression(input).type)) {
                    input = append_bound(syntax_at(input).span, unary_expression{ token_kind::unwrap, input }, unwrap(expression(input), check));
                    check = true;
                }
                return input;
            }

            bound_expression bind_property(node_id node, bound_expression receiver, source_span member) {
                const auto& syntax = syntax_at(node);
                const bool writing = syntax.simple_assignment_target;
                node_id input{};
                if (const auto* path = std::get_if<qualified_name_expression>(&syntax.value)) {
                    input = append_bound(path->qualifier, name_expression{}, receiver);
                    if (const auto id = file.symbol_for(node)) {
                        file.bindings.emplace(input.index, *id);
                        file.bindings.erase(node.index);
                    }
                } else if (const auto* dot = std::get_if<unary_expression>(&syntax.value)) input = dot->operand;
                else return {};
                if (is_struct_pointer(receiver.type)) {
                    const unary_expression dereference{ token_kind::star, input, member };
                    const auto place = bind_unary_expression(node, dereference);
                    if (place.type == error) return {};
                    input = append_bound(member, dereference, place);
                }
                if (writing) {
                    // The assignment owns the call. Reading the target here would run the getter.
                    property_writes.emplace(node.index, property_target{ input, member });
                    return { void_type, prvalue };
                }
                call_expression getter{ member, { input } };
                getter.method = true;
                getter.protocol_member = "$get";
                replace_operator(node, std::move(getter));
                return bind_call(node, std::get<call_expression>(syntax_at(node).value), {});
            }

            std::optional<bound_expression> extension_property(node_id node, const bound_expression& receiver, source_span member) {
                const auto owner = is_struct_pointer(receiver.type) ? pointee(receiver.type) : receiver.type;
                const auto key = "$get$" + std::string(member.text(source));
                bool ambiguous = false;
                if (!context.lookup_extension(file.scope, owner, receiver.scalar, key, ambiguous) && !ambiguous) return {};
                if (syntax_at(node).simple_assignment_target) {
                    report(node, language(msg::readonly_variable, member.text(source)));
                    return bound_expression{};
                }
                return bind_property(node, receiver, member);
            }

            // Normalize a qualified name to the same property read as (value).member.
            // The receiver remains an expression, including when it has side effects.
            void lower_member_receiver(node_id node, const bound_expression& receiver, source_span member) {
                const auto* path = std::get_if<qualified_name_expression>(&syntax_at(node).value);
                if (!path) return;
                const auto input = append_bound(path->qualifier, name_expression{}, receiver);
                if (const auto id = file.symbol_for(node)) {
                    file.bindings.emplace(input.index, *id);
                    file.bindings.erase(node.index);
                }
                replace_operator(node, unary_expression{token_kind::dot, input, member});
            }

            bound_expression bind_member(node_id node, const bound_expression& receiver, source_span member) {
                if (is_descriptor(receiver.type)) return descriptor_property(node, receiver.type, member);
                if (is_optional(receiver.type) && member.text(source) != "has_value") {
                    // Give reads, writes and ref arguments exactly the same
                    // checked payload location as an explicit unwrap.
                    const auto& syntax = syntax_at(node).value;
                    node_id input;
                    if (const auto* path = std::get_if<qualified_name_expression>(&syntax)) {
                        input = append_bound(path->qualifier, name_expression{}, receiver);
                        if (const auto id = file.symbol_for(node)) {
                            file.bindings.emplace(input.index, *id);
                            file.bindings.erase(node.index);
                        }
                    } else input = std::get<unary_expression>(syntax).operand;
                    input = member_receiver(input, !present.contains(node.index));
                    if (!dereference_for_member(input, member)) return {};
                    replace_operator(node, unary_expression{ token_kind::dot, input, member });
                    return bind_member(node, expression(input), member);
                }
                if (receiver.type == error) return {};
                if (member.text(source) == "name" && context.declarations.has_enumerator_name(receiver.type) && context.declarations.field_owner(receiver.type, "name") == error) {
                    // Existing properties such as processor_info.name take precedence.
                    if (auto getter = extension_property(node, receiver, member)) return *getter;
                    if (syntax_at(node).simple_assignment_target) {
                        report(node, language(msg::readonly_variable, member.text(source)));
                        return {};
                    }
                    const bound_operator op{token_kind::enum_member_name, receiver.type, type_symbol::string};
                    auto value = fold_unary(op, receiver.constant, context.declarations);
                    if (receiver.variant_index && context.declarations.is_variant(receiver.type))
                        value = std::make_shared<const std::string>(context.declarations.enumerator_name(receiver.type, 0));
                    lower_member_receiver(node, receiver, member);
                    return {type_symbol::string, prvalue, std::move(value), op};
                }
                if (receiver.type == exception_type) {
                    const auto name = member.text(source);
                    const auto property = std::ranges::find(exception_properties, name);
                    if (property != std::end(exception_properties)) {
                        lower_member_receiver(node, receiver, member);
                        const auto result = name == "code" ? usize_type : type_symbol::string;
                        bound_operator op{ token_kind::dot, exception_type, result };
                        op.field_index = property - exception_properties;
                        return { result, prvalue, {}, op };
                    }
                }
                if (is_fixed_array(receiver.type) && member.text(source) == "length") {
                    // The extent is static. A computed receiver can still run
                    // user code, throw on !! or short-circuit a safe chain.
                    if (std::holds_alternative<unary_expression>(syntax_at(node).value))
                        return { usize_type, prvalue, {}, bound_operator{ token_kind::dot, receiver.type, usize_type } };
                    return { usize_type, prvalue, sized_integer{ usize_type, std::to_string(fixed_length(receiver.type)) } };
                }
                if (receiver.type == machine_operand) return bind_operand_property(member);
                const auto owner = is_struct_pointer(receiver.type) ? pointee(receiver.type) : receiver.type;
                if (!require_complete(node, owner)) return {};
                if (is_struct_type(owner) || is_class_type(owner)) {
                    const auto base = context.declarations.field_owner(owner, member.text(source));
                    const auto& record = context.declarations.native_definition(base == error ? owner : base);
                    if (record.cpp_object && record.file_index != file.scope.file_index) {
                        file.binding_diagnostics.push_back({ member, language(msg::unknown_member, record.name, member.text(source)) });
                        return {};
                    }
                    if (record.is_union && (!syntax_at(node).unsafe_context || (!is_struct_pointer(receiver.type) && receiver.category != lvalue))) {
                        report(node, language(msg::union_place));
                        return {};
                    }
                    if (const auto found = record.properties.find(member.text(source)); found != record.properties.end()) {
                        const auto* path = std::get_if<qualified_name_expression>(&syntax_at(node).value);
                        const auto& tree = context.files[record.file_index].syntax.tree;
                        const auto& property = std::get<native_type_declaration>(tree[node_id{ record.node_index }].value).properties[found->second];
                        const bool initialize = in_constructor && property.stored && path && syntax_at(node).simple_assignment_target &&
                            (!path->qualifier.length || path->qualifier.text(source) == "this") && !property.member.initializer;
                        if ((!path || !path->backing) && !initialize) {
                            if (syntax_at(node).simple_assignment_target && property.member.access == field_access::val) {
                                report(node, language(msg::readonly_variable, member.text(source)));
                                return {};
                            }
                            return bind_property(node, receiver, member);
                        }
                    }
                    for (const auto& mapped : record.mapped_fields) {
                        if (mapped.name != member.text(source)) continue;
                        if (mapped.type == error) return {};
                        const auto& tree = context.files[record.file_index].syntax.tree;
                        const auto& decl = std::get<native_type_declaration>(tree[node_id{ record.node_index }].value);
                        const auto& mapping = decl.mapped_fields[mapped.declaration].member;
                        if (!check_access(mapping.visibility, record.file_index, decl.name, member, mapped.name, mapping.friends, owner, true, mapping.name)) return {};
                        const auto from = is_struct_pointer(receiver.type) ? pointer_to(base, qualifiers(receiver.type)) : base;
                        bound_operator op{ token_kind::dot, from, mapped.type };
                        op.field_index = mapped.storage;
                        op.bit_offset = mapped.bit_offset;
                        op.bit_storage = mapped.bit_storage;
                        op.mapped_access = mapping.access;
                        if (!mapped.path.empty()) op.storage_path = std::make_shared<const std::vector<storage_step>>(mapped.path);
                        const auto category = op.bit_projection() || is_class_type(owner) ? prvalue :
                            is_struct_pointer(receiver.type) ? lvalue : receiver.category;
                        return { mapped.type, category, fold_unary(op, receiver.constant), op };
                    }
                    for (std::size_t i = 0; i < record.fields.size(); ++i) {
                        if (record.fields[i].first != member.text(source)) continue;
                        if (!check_field_access(record, i, member, owner)) return {};
                        const auto from = is_struct_pointer(receiver.type) ? pointer_to(base, qualifiers(receiver.type)) : base;
                        bound_operator op{ token_kind::dot, from, record.fields[i].second };
                        op.field_index = i;
                        if (is_struct_pointer(receiver.type)) return { op.result_type, lvalue, {}, op };
                        return { op.result_type, is_struct_type(owner) ? receiver.category : prvalue, fold_unary(op, receiver.constant), op };
                    }
                    if (auto getter = extension_property(node, receiver, member)) return *getter;
                    file.binding_diagnostics.push_back({ member, language(msg::unknown_member, record.name, member.text(source)) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::member;
                    const auto& definitions = context.files[record.file_index].template_definitions;
                    if (definitions.contains(record.node_index))
                        file.binding_diagnostics.back().selected = template_source{ record.file_index, record.node_index };
                    return {};
                }
                if (is_machine_record(receiver.type)) {
                    const auto& record = context.record(receiver.type);
                    for (std::size_t i = 0; i < record.syntax.fields.size(); ++i) {
                        if (record.syntax.fields[i].id.text != member.text(source)) continue;
                        bound_operator op{ token_kind::dot, receiver.type, record.field_types[i] };
                        op.field_index = i;
                        return { op.result_type, receiver.category, fold_unary(op, receiver.constant), op };
                    }
                    if (member.length) {
                        file.binding_diagnostics.push_back({ member, language(msg::unknown_member, record.syntax.id.text, member.text(source)) });
                        file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::member;
                    }
                    return {};
                }
                type_symbol result;
                if (is_array_type(receiver.type) && member.text(source) == "length") {
                    result = integer;
                } else if (is_optional(receiver.type) && member.text(source) == "has_value") {
                    result = boolean;
                } else if (receiver.type == register_value && member.text(source) == "encoding") {
                    result = integer_type(32, true);
                } else {
                    if (auto getter = extension_property(node, receiver, member)) return *getter;
                    if (member.length) {
                        file.binding_diagnostics.push_back({ member, language(msg::unknown_member, spelling(receiver.type), member.text(source)) });
                        file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::member;
                    }
                    return {};
                }
                const bound_operator op{ token_kind::dot, receiver.type, result };
                return { result, prvalue, fold_unary(op, receiver.constant), op };
            }

            bool refine_type(node_id node, bound_expression& value) const {
                const auto proof = type_tests.find(node.index);
                if (proof == type_tests.end()) return false;
                const auto* test = file.expression_for(proof->second);
                if (!test || !test->operation || test->operation->operand_type != value.type) return false;
                const auto member = test->operation->dynamic_target;
                if (context.declarations.accepts_variant(value.type, member)) {
                    bound_operator projection{ token_kind::dot, value.type, member };
                    projection.field_index = context.declarations.native_definition(member).variant_index;
                    value = { member, lvalue, {}, projection };
                    return true;
                }
                if (is_class_type(value.type) && is_class_type(member) && context.declarations.derives(member, value.type)) {
                    value.type = member;
                    return true;
                }
                return false;
            }

            bound_expression package_functions(node_id node) {
                using kind = reflection_value::kind;
                reflection_value result{ kind::sequence };
                for (std::size_t index = 0; index < context.files.size(); ++index) {
                    if (context.module(index) != context.module(file.scope.file_index)) continue;
                    const auto& unit = context.files[index];
                    const auto& tree = unit.syntax.tree;
                    for (auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                        if (member.index >= tree.root.index) continue;
                        const auto* decl = std::get_if<function_declaration>(&tree[member].value);
                        if (!decl || decl->owner.length || decl->extension || decl->is_lambda || !decl->machine_target.empty() ||
                            !decl->patterns.empty() || decl->external() || decl->overloaded_operator != token_kind::bad_token ||
                            (decl->contracts.file_private && index != file.scope.file_index)) continue;
                        if (const auto id = unit.symbol_for(member)) result.items.emplace_back(kind::function, error, 0, *id);
                    }
                }
                result.element = reflected_function;
                if (!target.templates) return {};
                return target.templates->reflection_sequence(target, node, std::move(result));
            }

            // In a path such as graphics.color.red.name, the enumerator
            // ends the type path and subsequent dots select value members.
            bool enumerator_prefix(const qualified_name_expression& path) const {
                bool ambiguous = false;
                const auto type = context.declarations.resolve(file.scope, path_name(path.qualifier.text(source)), ambiguous);
                return !ambiguous && context.declarations.has_enumerator(type, path.member.text(source));
            }

            bound_expression bind_qualified_name(node_id node, const qualified_name_expression& name) {
                if (name.contextual_enum()) {
                    const auto member = name.member;
                    const auto type = optional_base(expected_value(node));
                    if (!is_enum_type(type)) {
                        if (member.length) report(node, language(msg::enum_context));
                        return {};
                    }
                    return bind_enumerator(type, member, spelling(type));
                }
                if (!file.symbol_for(node) && name.qualifier.text(source) == "current_package" && name.member.text(source) == "functions")
                    return package_functions(node);
                if (const auto id = file.symbol_for(node))
                    if (const auto* metadata = reflected_binding(*id)) return metadata_property(node, *metadata, name.member);
                if (const auto input = match_inputs.find(node.index); input != match_inputs.end()) {
                    const auto type = expression(input->second).type;
                    if (context.declarations.is_data_enum(type) || context.declarations.is_variant(type)) {
                        const auto member = case_type(type, name.member.text(source));
                        if (member != error) {
                            const auto& record = context.declarations.native_definition(member);
                            const auto owner = path_name(name.qualifier.text(source));
                            if (record.enum_owner == owner || record.enum_owner == qualify(file.scope.name, owner) ||
                                std::ranges::any_of(file.scope.imports, [&](const auto& ns) { return qualify(ns, owner) == record.enum_owner; })) {
                                if (name.pattern_arity && *name.pattern_arity != record.fields.size()) {
                                    report(node, language(msg::argument_count, record.name, std::to_string(record.fields.size()), std::to_string(*name.pattern_arity)));
                                    return {};
                                }
                                bound_expression label{ member };
                                label.variant_index = record.variant_index;
                                return label;
                            }
                        }
                        report(node, language(msg::variant_pattern));
                        return {};
                    }
                }
                if (name.pattern_arity) return bind_type_member(name);
                if (bindings) {
                    const auto value = bindings->values.find(name.qualifier.text(source));
                    if (value != bindings->values.end()) return bind_member(node, value->second, name.member);
                }
                const auto id = file.symbol_for(node);
                if (!id) {
                    if (machine_body) {
                        if (auto storage = bind_register_storage(node, name.qualifier)) return bind_member(node, *storage, name.member);
                    }
                    if (name.path_prefix && !enumerator_prefix(name)) {
                        namespace_prefixes.insert(node.index);
                        return {};
                    }
                    return bind_type_member(name);
                }

                auto receiver = bind_name(node);
                if (refine_type(node, receiver)) {
                    const auto site = name.member;
                    const auto input = append_bound(name.qualifier, name_expression{}, receiver);
                    file.bindings.emplace(input.index, *id);
                    replace_operator(node, unary_expression{ token_kind::dot, input, site });
                    file.bindings.erase(node.index);
                    return bind_member(node, expression(input), site);
                }
                if (name.qualifier.length && name.qualifier.text(source) != "this" && context[*id].name == "this" &&
                    is_native_type(receiver.type) && context.declarations.field_owner(receiver.type, name.qualifier.text(source)) != error) {
                    const auto site = name.member;
                    const auto qualifier = name.qualifier;
                    const auto input = append_bound(qualifier, qualified_name_expression{ {}, qualifier.offset, qualifier }, {});
                    file.bindings.emplace(input.index, *id);
                    const auto field = bind_member(input, receiver, qualifier);
                    file.expressions[input.index] = field;
                    if (!dereference_for_member(input, site)) return {};
                    replace_operator(node, unary_expression{ token_kind::dot, input, site });
                    file.bindings.erase(node.index);
                    return bind_member(node, expression(input), site);
                }
                if (context.declarations.overloaded_operators.contains(token_kind::star) && !has_member(receiver.type, name.member.text(source))) {
                    const auto input = append_bound(name.qualifier, name_expression{}, receiver);
                    file.bindings.emplace(input.index, *id);
                    const auto site = name.member;
                    if (!dereference_for_member(input, site)) return {};
                    if (expression(input).type != receiver.type) {
                        replace_operator(node, unary_expression{ token_kind::dot, input, site });
                        file.bindings.erase(node.index);
                        return bind_member(node, expression(input), site);
                    }
                }
                if (is_struct_pointer(receiver.type) || is_struct_type(receiver.type) || is_class_type(receiver.type) || is_machine_record(receiver.type)) return bind_member(node, receiver, name.member);
                const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                if (machine_body && name.member.text(source) == "encoding" && (!variable || variable->type != register_value)) {
                    // A selected operand already carries its encoding at expansion.
                    const auto kind = operand_kind(node);
                    if (receiver.type == machine_operand) {
                        report(node, language(msg::machine_before_allocation, "operand.encoding"));
                        return {};
                    }
                    if (kind.empty() || kind == "stack_slot" || kind == "local_slot") {
                        report(node, language(msg::machine_operand, name.qualifier.text(source)));
                        return {};
                    }
                    return { integer_type(32, true), prvalue };
                }

                auto member = bind_member(node, receiver, name.member);
                if (!is_array_type(receiver.type) || member.type != integer || !variable || !variable->read_only || !std::holds_alternative<std::monostate>(member.constant)) return member;

                // Reading the length of a val does not replay its initializer.
                const auto& decl = std::get<variable_declaration>(nodes[variable->declaration.index].value);
                if (const auto length = known_length(context, file, nodes, decl.initializer)) member.constant = static_cast<std::int32_t>(*length);
                return member;
            }

            type_symbol case_type(type_symbol subject, std::string_view name) const {
                const auto& types = context.declarations;
                if (types.is_variant(subject)) {
                    return types.enumerator_name(subject, 0) == name ? subject : error;
                }
                if (!types.is_data_enum(subject)) return error;
                const auto& record = types.native_definition(subject);
                const auto it = std::ranges::find(record.variants, name, &enum_variant::name);
                if (it == record.variants.end()) return error;
                return record.fields[it - record.variants.begin()].second;
            }

            bound_expression bind_type_member(const qualified_name_expression& name) {
                const auto qualifier = path_name(name.qualifier.text(source));
                const auto member = name.member.text(source);
                bool ambiguous = false;
                const auto standalone = context.declarations.resolve(file.scope, qualify(qualifier, member), ambiguous);
                if (context.declarations.is_variant(standalone)) {
                    const auto& record = context.declarations.native_definition(standalone);
                    if (!record.fields.empty()) {
                        file.binding_diagnostics.push_back({ name.member, language(msg::argument_count, record.name, std::to_string(record.fields.size()), "0") });
                        return {};
                    }
                    bound_expression result{ standalone };
                    result.variant_index = record.variant_index;
                    return result;
                }
                const auto type = resolve_type(qualifier, ambiguous);
                if (type == error) {
                    file.binding_diagnostics.push_back({ name.qualifier, language(ambiguous ? msg::ambiguous_name : msg::unknown_type, qualifier) });
                    if (!ambiguous) file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::type;
                    return {};
                }
                if (member.empty()) return {};
                if (name.pattern_arity) {
                    file.binding_diagnostics.push_back({ name.member, language(msg::variant_pattern) });
                    return {};
                }
                if (const auto limit = integer_limit(type, member); limit && !context.declarations.scalar(file.scope, qualifier)) {
                    if (type == integer) {
                        const auto magnitude = static_cast<std::int64_t>(limit->magnitude);
                        return { type, prvalue, static_cast<std::int32_t>(limit->negative ? -magnitude : magnitude) };
                    }
                    return { type, prvalue, sized_integer{ type, (limit->negative ? "-" : "") + std::to_string(limit->magnitude) } };
                }
                if (is_enum_type(type)) {
                    file.warn_qualified_name(name.qualifier, qualifier);
                    return bind_enumerator(type, name.member, qualifier);
                }
                file.binding_diagnostics.push_back({ name.member, language(msg::unknown_member, qualifier, member) });
                file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::member;
                return {};
            }

            bound_expression bind_enumerator(type_symbol type, source_span member, std::string_view qualifier) {
                const auto& members = context.declarations.definition(type).members;
                const auto found = std::ranges::find(members, member.text(source));
                if (found != members.end()) return { type, prvalue, static_cast<std::int32_t>(found - members.begin()) };
                if (member.length) {
                    file.binding_diagnostics.push_back({ member, language(msg::unknown_member, qualifier, member.text(source)) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::member;
                }
                return {};
            }

            const bound_expression* register_initializer(symbol_id id) const {
                const auto& owner = context.files[id.file_index];
                const auto& variable = std::get<variable_symbol>(context[id].value);
                const auto& declaration = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                return owner.expression_for(declaration.initializer);
            }

            std::optional<bound_expression> bind_register_storage(node_id node, source_span name) {
                auto id = machine::lookup_register_array(context, machine_body->machine_target, name.text(source));
                const auto type = id ? array_of(register_value) : register_value;
                if (!id) id = machine::lookup_register(context, machine_body->machine_target, name.text(source));
                if (!id) return std::nullopt;
                file.bindings.emplace(node.index, *id);
                const auto* value = register_initializer(*id);
                bound_expression storage{ type, lvalue };
                if (value && value->type == type) storage.constant = value->constant;
                return storage;
            }

            const function_declaration& callee_declaration(symbol_id id) const {
                return function_syntax_at(context, file, nodes, id);
            }

            static bound_expression optional_call_result(const bound_expression& call, type_symbol type) {
                bound_expression result{ type, prvalue };
                if (call.reference_result) result.transfer = value_transfer::copy_payload;
                return result;
            }

            void check_import_fallback(node_id node, std::optional<symbol_id> id, type_symbol result) {
                if (!id || !import_owner || id == import_owner || result != return_type ||
                    !std::holds_alternative<function_symbol>(context[*id].value)) {
                    report(node, language(msg::import_fallback_signature));
                    return;
                }
                const auto& a = std::get<function_symbol>(context[*import_owner].value);
                const auto& b = std::get<function_symbol>(context[*id].value);
                const auto& target = callee_declaration(*id);
                const auto& owner = callee_declaration(*import_owner);
                if (owner.result_reference != target.result_reference || (target.unsafe_call && !owner.unsafe_call) ||
                    !std::ranges::equal(a.parameters, b.parameters, [&](symbol_id x, symbol_id y) {
                        const auto& left = std::get<parameter_symbol>(context[x].value);
                        const auto& right = std::get<parameter_symbol>(context[y].value);
                        return left.type == right.type && left.borrow == right.borrow && left.reference == right.reference && !right.requires_constant;
                    })) {
                    report(node, language(msg::import_fallback_signature));
                    return;
                }
            }

            bool matches_address(symbol_id id, const function_signature& expected) const {
                const auto& fn = context.function_syntax(id);
                const auto& signature = std::get<function_symbol>(context[id].value);
                if (expected.receiver || !fn.patterns.empty() || fn.has_receiver() || fn.result_reference != borrow_kind::none || signature.parameters.size() != expected.parameters.size()) return false;
                for (std::size_t i = 0; i < signature.parameters.size(); ++i) {
                    const auto& parameter = context[signature.parameters[i]];
                    const auto& param = std::get<parameter_symbol>(parameter.value);
                    if (parameter.scalar || param.borrow != borrow_kind::none || !context.declarations.reference_conversion(expected.parameters[i], param.type)) return false;
                }
                return signature.result != result_state::complete || expected.result == error || context.declarations.reference_conversion(signature.return_type, expected.result);
            }

            std::optional<symbol_id> matching_address(node_id node, function_signature expected) {
                // The result of a forward declaration can distinguish callback
                // types. Deducing it may move the signature table and syntax.
                for (auto id : context.function_overloads(file.function_addresses.at(node.index))) {
                    if (!matches_address(id, expected)) continue;
                    if (std::get<function_symbol>(context[id].value).result == result_state::deferred)
                        resolve_result(node, id);
                    if (matches_address(id, expected)) return id;
                }
                return {};
            }

            bool matches_callable(const callable_range& range, type_symbol type) {
                type = optional_base(type);
                if (!is_function_pointer(type)) return false;
                const auto& expected = context.declarations.signature(type);
                const auto index = range.expression.index;
                if (file.function_addresses.contains(index)) return matching_address(range.expression, expected).has_value();
                const auto& lambda = file.closures.at(index);
                const auto& parameters = std::get<function_symbol>(context[lambda.function].value).parameters;
                const auto& syntax = context.function_syntax(lambda.function);
                if (implicit_receiver_slot(syntax, expected)) return true;
                const auto count = syntax.parameters.size();
                const auto& literal = std::get<lambda_expression>(syntax_at(range.expression).value);
                if (literal.implicit_parameters && (!count || !syntax.parameters.front().name.length))
                    return expected.parameters.size() - expected.receiver <= 1;
                if (count + expected.receiver != expected.parameters.size()) return false;
                for (std::size_t i = 0; i < count; ++i) {
                    const auto written = std::get<parameter_symbol>(context[parameters[i + lambda.receiver.has_value()]].value).type;
                    if (written != error && written != expected.parameters[i + expected.receiver]) return false;
                }
                return true;
            }

            bound_expression bind_overloaded_address(node_id node, const std::optional<function_signature>& expected) {
                const auto group = context.function_overloads(file.function_addresses.at(node.index));
                if (expected) {
                    if (auto id = matching_address(node, *expected)) {
                        resolve_result(node, *id);
                        file.function_addresses.insert_or_assign(node.index, *id);
                        return bind_function_address(node, *id);
                    }
                }
                const auto span = nodes[node.index].span;
                const auto name = span.text(source);
                binding_diagnostic issue{ span, expected
                    ? language(msg::no_matching_function_address, name, spelling(context.declarations.function_type(*expected)))
                    : language(msg::ambiguous_function_address, name) };
                for (const auto id : group) issue.candidates.push_back(context.function_source(id));
                file.binding_diagnostics.push_back(std::move(issue));
                file.function_addresses.erase(node.index);
                return {};
            }

            bound_expression bind_function_address(node_id node, symbol_id callee) {
                const auto& function = callee_declaration(callee);
                if (!check_access(function.visibility, callee.file_index, function.owner, nodes[node.index].span, nodes[node.index].span.text(source), function.friends, error, true, function.name)) return {};
                const auto& symbol = std::get<function_symbol>(context[callee].value);
                const auto name = nodes[node.index].span.text(source);
                auto invalid = [&](auto message, auto... args) -> bound_expression {
                    report(node, language(message, name, args...));
                    return {};
                };
                if (function.external() && function.external()->c_variadic) return invalid(msg::function_address_modifier, "...");
                if (function.external() && function.external()->dynamic()) return invalid(msg::function_address_modifier, "dynamic import");
                if (function.unsafe_call) return invalid(msg::function_address_modifier, "unsafe");
                if (function.result_reference != borrow_kind::none) return invalid(msg::function_address_modifier, "ref");
                if (function.evaluation == evaluation_policy::immediate) return invalid(msg::function_address_modifier, "consteval");
                if (function.inlining == inline_policy::required) return invalid(msg::function_address_modifier, "forceinline");
                if (function.has_receiver() || !function.patterns.empty() || !function.machine_target.empty() || symbol.variadic || context[callee].scalar)
                    return invalid(msg::function_address_invalid);
                if (!function.contracts.memory.empty() || !function.contracts.ownership.empty() ||
                    std::ranges::any_of(function.contracts.conditions, [](const auto& condition) { return !condition.postcondition; }))
                    return invalid(msg::function_address_contract);

                function_signature signature;
                if (function.external()) signature.abi = function.external()->abi;
                signature.result = symbol.return_type;
                for (auto id : symbol.parameters) {
                    const auto& param = std::get<parameter_symbol>(context[id].value);
                    if (param.requires_constant || param.borrow != borrow_kind::none || context[id].scalar)
                        return invalid(msg::function_address_invalid);
                    signature.parameters.push_back(param.type);
                }
                // A deduced return type need not occur in a written signature.
                if ((signature.result != void_type && !function_value_type(signature.result)) ||
                    !std::ranges::all_of(signature.parameters, function_value_type))
                    return invalid(msg::function_address_invalid);
                const auto type = target.context.declarations.intern_signature(std::move(signature));
                if (function.external() && !context.declarations.native_callback_type(type)) return invalid(msg::function_address_invalid);
                return { type, prvalue };
            }

            bound_expression bind_name(node_id node) {
                if (bindings) {
                    const auto element = bindings->elements.find(node.index);
                    if (element != bindings->elements.end() && !file.symbol_for(node)) {
                        const auto& value = bindings->pack.at(element->second);
                        if (!std::holds_alternative<std::monostate>(value.constant)) return value;
                        if (!std::get<name_expression>(nodes[node.index].value).template_argument)
                            report(node, language(msg::pack_invalid));
                        return {};
                    }
                    const auto found = bindings->values.find(nodes[node.index].span.text(source));
                    if (found != bindings->values.end()) return found->second;
                }
                const auto id = file.symbol_for(node);
                if (!id) return {};

                const auto& declaration = context[*id].value;
                if (const auto* parameter = std::get_if<parameter_symbol>(&declaration)) {
                    if (parameter->inline_block) {
                        // A trailing block uses its environment for one call.
                        // Only a direct invocation can use the parameter.
                        report(node, language(msg::address_escape));
                        return {};
                    }
                    bound_expression result{ parameter->type, lvalue };
                    result.scalar = context[*id].scalar;
                    return result;
                }

                const auto& variable = std::get<variable_symbol>(declaration);
                if (variable.type && is_array_type(*variable.type)) {
                    if (const auto* metadata = reflected_binding(*id)) {
                        target.record_reflection(node, *metadata);
                        const auto& decl = std::get<variable_declaration>(nodes[variable.declaration.index].value);
                        return expression(decl.initializer);
                    }
                }
                if (variable.type == reflection) {
                    if (const auto* metadata = reflected_binding(*id)) {
                        if (const auto* ref = std::get_if<name_expression>(&nodes[node.index].value); ref && ref->template_argument)
                            return reflected_argument(node, *metadata);
                        target.record_reflection(node, *metadata);
                        return { reflection };
                    }
                    report(node, language(msg::reflection_value));
                    return {};
                }
                if (const auto* ref = std::get_if<name_expression>(&nodes[node.index].value);
                    ref && ref->template_argument && nodes[node.index].span.text(source).contains('.')) return {};
                // A request from the initializer can re-enter through a
                // function body. A known annotation does not supply a value.
                if (!variable.type) {
                    report(node, language(msg::initializer_cycle, context[*id].name));
                    return {};
                }
                bound_expression result{ *variable.type, lvalue };
                result.scalar = context[*id].scalar;
                if (variable.read_only && !variable.borrowed_field && result.type != error) {
                    const auto& syntax = std::get<variable_declaration>(nodes[variable.declaration.index].value);
                    if (syntax.iteration_parameter) return result;
                    const auto* initializer = file.expression_for(syntax.initializer);
                    if (!initializer) {
                        report(node, language(msg::initializer_cycle, context[*id].name));
                        return {};
                    }
                    if (initializer->converted_type() == result.type &&
                        (syntax.requires_constant || !mutable_contents(context.declarations, result.type))) {
                        result.constant = initializer->converted_constant();
                    }
                }
                return result;
            }

            void check_atomic_order(instruction_kind op, node_id order, std::optional<node_id> failure = {}) {
                const auto a = std::get_if<std::int32_t>(&expression(order).constant);
                const auto b = failure ? std::get_if<std::int32_t>(&expression(*failure).constant) : nullptr;
                // With a dynamic success order, only reject failures that would
                // be invalid for every success order. Check the pair at runtime.
                if (!valid_atomic_order(op, a ? static_cast<fence_order>(*a) : fence_order::sequentially_consistent,
                                        b ? static_cast<fence_order>(*b) : fence_order::relaxed)) {
                    report(failure.value_or(order), language(msg::invalid_atomic_order));
                    file.binding_diagnostics.back().detail = binding_diagnostic::atomic_order{op, order, failure};
                }
            }

            bound_expression bind_atomic(node_id node, const call_expression& call) {
                using enum instruction_kind;
                const auto op = call.instruction;
                const bool compare = op == atomic_compare_exchange;
                const std::size_t arity = compare ? 5 : op == atomic_load ? 2 : 3;
                const auto& args = call.arguments;
                if (args.size() != arity) {
                    report(node, language(msg::argument_count, call.name.text(source), std::to_string(arity), std::to_string(args.size())));
                    return {};
                }
                if (!nodes[node.index].unsafe_context) report(node, language(msg::unsafe_atomic_access));
                const auto ptr = expression(args[0]).type;
                if (ptr == error) return {};
                const auto type = is_pointer(ptr) ? pointee(ptr) : error;
                const auto width = integer_width(type);
                const bool integer = !is_character(type) && (width == 8 || width == 16 || width == 32 || width == 64);
                if (!integer && type != boolean && !is_pointer(type)) {
                    report(args[0], language(msg::invalid_atomic_type));
                    return {};
                }
                if (op != atomic_load && points_to_const(ptr)) report(args[0], language(msg::range_permission));
                if (op >= atomic_fetch_add && !integer) report(args[0], language(msg::invalid_atomic_fetch));
                const auto order_index = arity - (compare ? 2 : 1);
                for (std::size_t i = 1; i < order_index; ++i)
                    require_type(args[i], type, argument_position{ i + 1 });
                const auto order_type = expression(args[order_index]).type;
                if (!is_enum_type(order_type) || context.declarations.definition(order_type).members.size() != 5 ||
                    (compare && expression(args.back()).type != order_type)) {
                    report(args[order_index], language(msg::invalid_atomic_order));
                    file.binding_diagnostics.back().detail = binding_diagnostic::atomic_order{op, args[order_index],
                        compare ? std::optional(args.back()) : std::nullopt};
                    return {};
                }
                check_atomic_order(op, args[order_index], compare ? std::optional(args.back()) : std::nullopt);
                return { op == atomic_store ? void_type : type, prvalue };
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
                    file.binding_diagnostics.back().detail = binding_diagnostic::atomic_order{instruction_kind::fence, operand};
                    return {};
                }
                return { void_type, prvalue };
            }

            std::string_view operand_kind(node_id node) const {
                for (;;) {
                    const auto& syntax = (node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node]).value;
                    if (const auto* parens = std::get_if<parenthesized_expression>(&syntax)) {
                        node = parens->expression;
                        continue;
                    }
                    if (const auto* call = std::get_if<call_expression>(&syntax); call && call->instruction == instruction_kind::use_register) {
                        const auto array = file.symbol_for(call->arguments[1]);
                        return array ? std::string_view(context[*array].name) : std::string_view{};
                    }
                    const auto id = file.symbol_for(node);
                    if (!id || &context.files[id->file_index] != &file) return {};
                    if (const auto* param = std::get_if<parameter_symbol>(&context[*id].value)) {
                        if (is_enum_type(param->type)) return {};
                        const auto& fn = std::get<function_symbol>(context[param->function].value);
                        const auto index = std::ranges::find(fn.parameters, *id) - fn.parameters.begin();
                        const auto& type = machine_body->parameters[index].machine_type;
                        return machine::value_type(type) == error ? std::string_view(type) : std::string_view{};
                    }
                    const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                    if (!var || !var->read_only || var->type == array_of(register_value) || var->type == register_value) return {};
                    const auto& decl = std::get<variable_declaration>(nodes[var->declaration.index].value);
                    if (decl.type && var->type != machine_operand) return {};
                    node = decl.initializer;
                }
            }

            bound_expression bind_register_request(const call_expression& call) {
                const auto receiver = call.arguments.front();
                const auto request = call.arguments.back();
                if (!require_type(receiver, machine_operand, argument_position{ 1 })) return {};
                if (expression(request).type == error) return {};
                const auto id = file.symbol_for(request);
                const auto& target = machine_body->machine_target;
                if (!id || !std::holds_alternative<name_expression>(nodes[request.index].value) ||
                    (machine::lookup_register_array(context, target, context[*id].name) != id &&
                     machine::lookup_register(context, target, context[*id].name) != id)) {
                    report(request, language(msg::machine_register_request));
                    file.binding_diagnostics.back().detail = binding_diagnostic::register_request{request};
                    return {};
                }
                return { machine_operand, prvalue };
            }

            bool accepts_register(symbol_id array, std::string_view request) const {
                if (context[array].name == request) return true;
                const auto reg = machine::lookup_register(context, machine_body->machine_target, request);
                if (!reg) return false;
                const auto* single = register_initializer(*reg);
                const auto* group = register_initializer(array);
                if (!single || !group) return false;
                // Computed arrays may still depend on a consteval call in
                // another file. Check their final membership at allocation.
                const auto* members = std::get_if<constant_array>(&group->constant);
                return !members || std::ranges::contains((*members)->elements, single->constant);
            }

            // A storage hook may receive any register in the allocation bank.
            // Passing it to an instruction is valid only when every choice fits.
            bool register_subset(std::string_view source, std::string_view destination) const {
                const auto members = [&](std::string_view name) -> const array_value* {
                    const auto id = machine::lookup_register_array(context, machine_body->machine_target, name);
                    const auto* value = id ? register_initializer(*id) : nullptr;
                    const auto* array = value ? std::get_if<constant_array>(&value->constant) : nullptr;
                    return array ? array->get() : nullptr;
                };
                const auto* from = members(source);
                const auto* to = members(destination);
                if (!from || !to) return false;
                return std::ranges::all_of(from->elements, [&](const auto& reg) {
                    return std::ranges::contains(to->elements, reg);
                });
            }

            std::optional<unsigned> machine_conversion(node_id arg, std::string_view parameter, type_symbol bound_type) {
                const auto& value = expression(arg);
                if (is_enum_type(bound_type) || is_machine_record(bound_type)) {
                    if (value.type != bound_type) return {};
                    return 0;
                }
                const auto target = machine::value_type(parameter);
                if (value.type == machine_operand) {
                    if (target == machine_operand) return 0;
                    const auto group = machine::lookup_register_array(context, machine_body->machine_target, parameter);
                    if (!group) return {};
                    const auto requested = operand_kind(arg);
                    if (!requested.empty() && !accepts_register(*group, requested)) return {};
                    return requested.empty() ? 1 : 0;
                }
                const auto kind = std::holds_alternative<name_expression>(nodes[arg.index].value) ? operand_kind(arg) : std::string_view{};
                if (!kind.empty() && parameter == kind) return 0;
                if (!kind.empty() && register_subset(kind, parameter)) return 1;
                if ((!kind.empty() && kind != "stack_slot" && kind != "local_slot") || target == error) return {};
                if (value.type == target) return 0;
                if (conversion_to(value.type, target)) return 1;
                if (is_integer(target) && is_integer(value.type) && !std::holds_alternative<std::monostate>(resize_integer(value.constant, target))) return 1;
                return {};
            }

            bool require_record_register(const machine::record_field& field, node_id arg) {
                const auto& value = expression(arg);
                if (value.type == error) return false;
                const auto& group = field.type.text;
                const auto array = machine::lookup_register_array(context, machine_body->machine_target, group);
                if (value.type == register_value && array) {
                    if (value.operation && is_machine_record(value.operation->operand_type)) {
                        const auto& owner = context.record(value.operation->operand_type);
                        if (owner.syntax.fields.at(value.operation->field_index).type.text == group) return true;
                    }
                    if (const auto id = file.symbol_for(arg); id && accepts_register(*array, context[*id].name)) return true;
                    const auto* init = register_initializer(*array);
                    const auto* registers = init ? std::get_if<constant_array>(&init->constant) : nullptr;
                    if (registers && std::ranges::contains((*registers)->elements, value.constant)) return true;
                }
                if (is_integer(value.type) && std::holds_alternative<name_expression>(nodes[arg.index].value) && operand_kind(arg) == group) return true;
                report(arg, language(msg::machine_record_register, field.id.text, group));
                if (array) file.binding_diagnostics.back().detail = binding_diagnostic::register_request{arg, group};
                return false;
            }

            bound_expression construct_record(type_symbol type, const call_expression& call) {
                const auto& record = context.record(type);
                const auto& fields = record.syntax.fields;
                if (call.arguments.size() != fields.size()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, record.syntax.id.text, std::to_string(fields.size()), std::to_string(call.arguments.size())) });
                }
                for (std::size_t i = 0; i < std::min(fields.size(), call.arguments.size()); ++i) {
                    if (record.field_types[i] == register_value) require_record_register(fields[i], call.arguments[i]);
                    else require_type(call.arguments[i], record.field_types[i], argument_position{ i + 1 });
                }
                return { type, prvalue };
            }

            bool needs_component_widths(const call_expression& call, std::span<const symbol_id> candidates) {
                const auto& first = context.function_syntax(candidates.front());
                if (!first.is_instruction && context[candidates.front()].name != "copy") return false;
                for (const auto id : candidates.subspan(1)) {
                    const auto& other = context.function_syntax(id);
                    for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                        if (first.parameters[first.parameter_index(i)].machine_type == other.parameters[other.parameter_index(i)].machine_type) continue;
                        if (expression(call.arguments[i]).type != machine_operand) return false;
                    }
                }
                return true;
            }

            std::optional<symbol_id> resolve_machine_call(node_id node, const call_expression& call) {
                const auto name = path_name(call.name.text(source));
                const auto candidates = machine::lookup(context, machine_body->machine_target, name);
                if (candidates.empty()) {
                    bool ambiguous = false;
                    const auto found = file.scope.lookup_function(context.functions, name, ambiguous);
                    if (found == context.functions.end()) {
                        file.binding_diagnostics.push_back({ call.name, language(ambiguous ? msg::ambiguous_name : msg::undeclared_function, name) });
                        return {};
                    }
                    if (const auto group = context.function_overloads(found->second); !group.empty())
                        return select_overload(node, group);
                    const auto expected = context.function_syntax(found->second).parameters.size();
                    if (expected != call.arguments.size()) {
                        file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, name, std::to_string(expected), std::to_string(call.arguments.size())) });
                        return {};
                    }
                    return found->second;
                }

                std::vector<symbol_id> best;
                using rank = std::pair<unsigned, unsigned>;
                rank best_cost{ UINT_MAX, UINT_MAX };
                const bool symbolic = std::ranges::any_of(call.arguments, [&](node_id id) { return expression(id).type == machine_operand; });
                for (const auto id : candidates) {
                    const auto& fn = context.function_syntax(id);
                    if (fn.argument_count() != call.arguments.size()) continue;
                    if (fn.parameters.size() != call.arguments.size() && !machine_body->selects_instructions()) continue;
                    // A forwarding call in add selects an instruction, even
                    // though the enclosing member matches its operands exactly.
                    if (symbolic && &fn == machine_body) continue;
                    if (symbolic && !fn.is_instruction && !fn.selects_instructions() && name != "copy") continue;
                    const auto& parameters = std::get<function_symbol>(context[id].value).parameters;
                    unsigned conversions = 0;
                    for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                        const auto index = fn.parameter_index(i);
                        const auto type = std::get<parameter_symbol>(context[parameters[index]].value).type;
                        const auto cost = machine_conversion(call.arguments[i], fn.parameters[index].machine_type, type);
                        if (!cost) {
                            conversions = UINT_MAX;
                            break;
                        }
                        conversions += *cost;
                    }
                    if (conversions == UINT_MAX) continue;
                    const unsigned member = fn.is_instruction ? 0 : 1;
                    const auto cost = symbolic ? rank{ member, conversions } : rank{ conversions, member };
                    if (cost < best_cost) {
                        best_cost = cost;
                        best.clear();
                    }
                    if (cost == best_cost) best.push_back(id);
                }
                if (best.empty()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::machine_overload, name) });
                    for (const auto id : candidates)
                        file.binding_diagnostics.back().candidates.push_back(context.function_source(id));
                    return {};
                }
                const auto first = best.front();
                if (best.size() > 1) {
                    if (!symbolic || !needs_component_widths(call, best)) {
                        file.binding_diagnostics.push_back({ call.name, language(msg::machine_ambiguous, name) });
                        for (const auto id : best)
                            file.binding_diagnostics.back().candidates.push_back(context.function_source(id));
                        return {};
                    }
                    file.machine_overloads.insert_or_assign(node.index, std::move(best));
                }
                return first;
            }

            bool bit_selection(node_id node) const {
                while (const auto* group = std::get_if<parenthesized_expression>(&syntax_at(node).value)) node = group->expression;
                const auto* result = file.expression_for(node);
                return result && result->operation && result->operation->bit_projection();
            }

            std::optional<unsigned> place(node_id node) {
                return storage_qualifiers(context, file, nodes, node);
            }

            // Following a pointer or selecting a mut var field breaks the
            // dependency on the receiver or forwarded argument's storage.
            std::optional<symbol_id> inferred_access_owner(node_id node, std::optional<symbol_id> consumer = {}) {
                if (!method && !bindings && file.access_overloads.empty()) return {};
                for (;;) {
                    const auto& syntax = syntax_at(node).value;
                    if (auto it = file.access_overloads.find(node.index); it != file.access_overloads.end()) {
                        const auto* call = std::get_if<call_expression>(&syntax);
                        if (!call || call->arguments.empty()) return {};
                        if (consumer) it->second.depends_on.push_back(*consumer);
                        else it->second.written = true;
                        node = call->arguments.front();
                        continue;
                    }
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        node = group->expression;
                        continue;
                    }
                    if (const auto* op = std::get_if<unary_expression>(&syntax); op && (op->operation == token_kind::unwrap || op->operation == token_kind::safe_unwrap)) {
                        node = op->operand;
                        continue;
                    }
                    if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        const auto base = expression(item->array).type;
                        if (!is_fixed_array(base) && !is_array_type(base)) return {};
                        node = item->array;
                        continue;
                    }
                    const auto& op = expression(node).operation;
                    if (op && op->operation == token_kind::open_bracket && op->bit_projection()) {
                        node = std::get<unary_expression>(syntax).operand;
                        continue;
                    }
                    if (op && op->operation == token_kind::dot) {
                        if (!is_struct_type(op->operand_type) && !is_class_type(op->operand_type)) return {};
                        const auto access = op->mapped_access ? *op->mapped_access : context.declarations.native_definition(op->operand_type).access.at(op->field_index);
                        if (access != field_access::var && access != field_access::mut_ref) return {};
                        if (const auto* member = std::get_if<unary_expression>(&syntax)) {
                            node = member->operand;
                            continue;
                        }
                    }
                    if (const auto id = file.symbol_for(node)) {
                        const auto* param = std::get_if<parameter_symbol>(&context[*id].value);
                        if (param && param->infers_access()) return id;
                        const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                        if (variable && variable->borrowed_field) {
                            node = *variable->borrowed_field;
                            continue;
                        }
                    }
                    if (!method) return {};
                    const auto& params = std::get<function_symbol>(context[*method].value).parameters;
                    return !params.empty() && file.symbol_for(node) == params.front() ? method : std::nullopt;
                }
            }

            // A later argument can replace an earlier argument's owner through
            // a writable reference or pointer, even without a local assignment.
            void mark_handle_replacement(node_id slot, type_symbol type) {
                if (!owns_handle(type)) return;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[slot.index].value))
                    slot = group->expression;
                if (!std::holds_alternative<name_expression>(nodes[slot.index].value)) return;
                const auto id = file.symbol_for(slot);
                if (!id || &context.files[id->file_index] != &file) return;
                if (auto* variable = std::get_if<variable_symbol>(&file.symbols[id->index].value))
                    variable->reassigned = true;
            }

            void require_write_access(node_id node) {
                if (auto owner = inferred_access_owner(node)) file.access_writes.push_back(*owner);
            }

            bound_expression bind_text(node_id node, const call_expression& call, const text_member* method = nullptr) {
                using enum instruction_kind;
                const auto op = call.instruction;
                const auto count = call.arguments.size();
                const auto invalid = [&] {
                    report(node, language(msg::text_operation));
                    return bound_expression{};
                };
                const auto target_type = op == text_construct ? lookup_type(call.name.text(source)) : error;
                if (op == text_construct && !count)
                    return { target_type, prvalue, std::make_shared<const std::string>() };
                if (is_string_view(target_type) && count) {
                    const auto first = call.arguments.front();
                    const auto input = expression(first).type;
                    if (is_fixed_array(input)) {
                        // Only immutable storage preserves the checked encoding.
                        if (count != 1 || fixed_element(input) != text_unit(target_type) || place(first) != 1 ||
                            !std::holds_alternative<name_expression>(nodes[first.index].value)) return invalid();
                        return { target_type, prvalue };
                    }
                    if (is_pointer(input)) {
                        if (count != 2 || pointee(input) != text_unit(target_type) || points_to_volatile(input)) return invalid();
                        if (!nodes[node.index].unsafe_context) {
                            report(node, language(msg::unsafe_text_storage));
                            return {};
                        }
                        if (!require_type(call.arguments[1], usize_type, msg::array_index)) return {};
                        return { target_type, prvalue };
                    }
                }
                if (count != 1 + (method ? method->indices.size() : 0)) return invalid();
                const auto& receiver = expression(call.arguments.front());
                if (receiver.type == error) return {};
                if (!is_text(receiver.type)) return invalid();
                auto result = text_view(receiver.type);
                if (op == text_construct) {
                    if (owning_string(target_type) != owning_string(receiver.type)) return invalid();
                    result = target_type;
                } else if (!method->result.empty() && op != text_as_bytes) result = lookup_type(method->result);

                // A slice refers to its receiver just like a view parameter.
                if (is_string_view(result) && !is_string_view(receiver.type))
                    expression(call.arguments.front()).conversion = implicit_conversion::borrow_text;
                if (op == text_as_bytes) {
                    const auto family = target.templates ? target.templates->library_type("contiguous_view") : std::string_view{};
                    const auto type = family.empty() ? std::string(method->result) : std::string(family) + "<view byte>";
                    const auto bytes = family.empty() ? error : resolve_storage(type);
                    if (context.declarations.span_pointer(bytes) != pointer_to(byte_type, true)) {
                        report(node, language(msg::unknown_type, type));
                        return {};
                    }
                    return { bytes, prvalue };
                }
                constant_value indices[2];
                bool known = std::holds_alternative<constant_string>(receiver.constant);
                for (std::size_t i = 1; i < count; ++i) {
                    if (!require_type(call.arguments[i], usize_type, msg::array_index)) return {};
                    indices[i - 1] = expression(call.arguments[i]).converted_constant();
                    known &= std::holds_alternative<sized_integer>(indices[i - 1]);
                }
                auto value = fold_text(op, receiver.type, receiver.constant, indices[0], indices[1]);
                if (known && op == text_slice && std::holds_alternative<std::monostate>(value)) {
                    report(node, language(msg::text_slice));
                    return {};
                }
                return { result, prvalue, std::move(value) };
            }

            void allow_predicates(node_id condition) {
                std::vector<node_id> pending{ condition };
                while (!pending.empty()) {
                    auto term = pending.back();
                    pending.pop_back();
                    while (const auto* group = std::get_if<parenthesized_expression>(&nodes[term.index].value))
                        term = group->expression;
                    const auto* op = std::get_if<binary_expression>(&nodes[term.index].value);
                    if (op && op->operation == token_kind::double_ampersand) {
                        pending.push_back(op->right);
                        pending.push_back(op->left);
                    } else pending_predicates.erase(term.index);
                }
            }

            bool can_copy_default(symbol_id from, symbol_id to) const {
                const auto type = std::get<parameter_symbol>(context[from].value).type;
                return type == std::get<parameter_symbol>(context[to].value).type && context[from].scalar == context[to].scalar &&
                    (is_integer(type) || type == boolean || is_floating(type) || is_enum_type(type) || is_text(type));
            }

            enum class match_rank { exact, read_reference, implicit, to_floating, constant_fit, user_defined };

            // A view can observe a temporary optional for this call. A ref
            // parameter always binds the actual slot, with no wrapping.
            bool optional_view(const bound_expression& actual, const parameter_symbol& parameter) {
                if (parameter.reference || parameter.borrow != borrow_kind::view || !is_optional(parameter.type) || actual.type == parameter.type) return false;
                const auto payload = element_type(parameter.type);
                if (actual.type == null_pointer || actual.type == payload || context.declarations.accepts_variant(payload, actual.type)) return true;
                if (is_class_type(payload) && context.declarations.derives(actual.type, payload)) return true;
                auto copy = actual;
                return fit_constant(copy, payload);
            }

            bool accepts_borrow(node_id node, const parameter_symbol& parameter) {
                const auto& actual = expression(node);
                const auto cv = place(node);
                if (actual.scalar || (cv && (*cv & 2))) return false;
                const bool writable = parameter.borrow == borrow_kind::mut;
                const bool object = !parameter.reference && is_class_type(actual.type);
                if (writable && (object ? access_path(context, file, nodes, node) != path_access::writable : !cv || *cv)) {
                    // A temporary carrying a mutable reference can forward writes
                    // during the call. The temporary itself cannot bind to mut ref.
                    if (cv || parameter.reference || actual.type != parameter.type || !mutable_adapter(context, syntax_at(node), actual)) return false;
                }
                return can_borrow(actual.type, parameter.type, writable && parameter.reference);
            }

            std::optional<match_rank> argument_rank(node_id node, symbol_id param, bool operator_operand = false, bool allow_user = true, const type_argument* specialized = nullptr) {
                auto parameter = std::get<parameter_symbol>(context[param].value);
                if (specialized) parameter.type = specialized->type;
                return argument_rank(node, parameter, operator_operand, allow_user);
            }

            std::optional<match_rank> argument_rank(node_id node, const parameter_symbol& parameter, bool operator_operand, bool allow_user) {
                return argument_rank(node, parameter, operator_operand, allow_user, expression(node));
            }

            std::optional<match_rank> argument_rank(node_id node, const parameter_symbol& parameter, bool operator_operand, bool allow_user, const bound_expression& actual) {
                const auto* name = std::get_if<name_expression>(&syntax_at(node).value);
                if (parameter.type == error) return {};
                if (name && name->declared_argument) {
                    if (parameter.borrow != borrow_kind::mut && !parameter.forwarding_pattern) return {};
                } else if (!operator_operand && parameter.reference != syntax_at(node).ref_prefix) return {};
                if (optional_view(actual, parameter) || (parameter.borrow == borrow_kind::view && !parameter.reference && context.declarations.accepts_variant(parameter.type, actual.type)))
                    return match_rank::implicit;
                if (parameter.borrow != borrow_kind::none && !accepts_borrow(node, parameter)) return {};
                if (actual.type == parameter.type) return match_rank::exact;
                if (parameter.borrow == borrow_kind::none && context.declarations.deferred_result(actual.type) == parameter.type)
                    return match_rank::implicit;
                if (parameter.borrow == borrow_kind::none && lossless_bitfloat(context.declarations, actual.type, parameter.type, actual.constant))
                    return match_rank::to_floating;
                if (context.declarations.accepts_variant(is_optional(parameter.type) ? element_type(parameter.type) : parameter.type, actual.type))
                    return match_rank::implicit;
                if (context.declarations.can_erase(actual.type, parameter.type) ||
                    ((parameter.borrow != borrow_kind::none || is_class_type(parameter.type)) && context.declarations.derives(actual.type, parameter.type)))
                    return match_rank::implicit;
                if (const auto conversion = value_conversion(context.declarations, actual.type, parameter.type))
                    return *conversion == implicit_conversion::integer_to_double || *conversion == implicit_conversion::integer_to_float
                        ? match_rank::to_floating : match_rank::implicit;
                if (callback_conversion(node, actual.type, parameter.type)) return match_rank::implicit;
                auto copy = actual;
                if (is_optional(parameter.type) && fit_constant(copy, element_type(parameter.type))) return match_rank::implicit;
                if (fit_constant(copy, parameter.type) || needs_precision_proof(actual, parameter.type)) return match_rank::constant_fit;
                if (allow_user && parameter.borrow == borrow_kind::none) {
                    bool ambiguous = false;
                    if (user_conversion(node, parameter.type, false, ambiguous)) return match_rank::user_defined;
                }
                return {};
            }

            template<class Id> struct ranked_overload {
                Id id;
                std::vector<match_rank> ranks;
                std::size_t defaults;
                bool deduced = false;

                // A better conversion on one argument cannot pay for a worse
                // conversion on another. Compare defaults only for equal ranks.
                bool better_than(const ranked_overload& other) const {
                    bool better = false;
                    for (std::size_t i = 0; i < ranks.size(); ++i) {
                        if (ranks[i] > other.ranks[i]) return false;
                        if (ranks[i] < other.ranks[i]) better = true;
                    }
                    if (better || defaults != other.defaults) return better || defaults < other.defaults;
                    return !deduced && other.deduced;
                }
            };

            using viable_overload = ranked_overload<symbol_id>;

            void rank_overload(const call_expression& call, symbol_id id, std::span<const callable_range> pending, const std::vector<type_argument>* specialized, std::vector<viable_overload>& viable) {
                std::vector<std::size_t> order;
                if (!target.argument_order(call, id, order, false)) return;
                const auto count = std::get<function_symbol>(context[id].value).parameters.size();
                const auto slots = specialized ? specialized->size() : count;
                if (slots < call.arguments.size()) return;
                viable_overload candidate{ id, {}, slots - call.arguments.size(), context.function_syntax(id).interface_default };
                // Dot syntax only fixes the first parameter for a real
                // member or extension. A free overload must rank it too.
                const auto first = call.method && context.function_syntax(id).has_receiver();
                for (std::size_t i = first; i < call.arguments.size(); ++i) {
                    const auto position = order.empty() ? i : order[i];
                    const auto param = std::get<function_symbol>(context[id].value).parameters[std::min(position, count - 1)];
                    if (std::ranges::contains(pending, i, &callable_range::argument)) {
                        candidate.ranks.push_back(match_rank::exact);
                        continue;
                    }
                    const auto rank = argument_rank(call.arguments[i], param, false, true, specialized ? &(*specialized)[position] : nullptr);
                    if (!rank) break;
                    candidate.ranks.push_back(*rank);
                }
                if (candidate.ranks.size() + first != call.arguments.size()) return;
                // Only request callback results after the other arguments
                // match. Each deduction can relocate the parameter vector.
                if (std::ranges::all_of(pending, [&](const auto& range) {
                    const auto position = order.empty() ? range.argument : order[range.argument];
                    const auto param = std::get<function_symbol>(context[id].value).parameters[std::min(position, count - 1)];
                    return matches_callable(range, specialized ? (*specialized)[position].type : std::get<parameter_symbol>(context[param].value).type);
                })) viable.push_back(std::move(candidate));
            }

            template<class Id> static std::vector<Id> best_overloads(const std::vector<ranked_overload<Id>>& viable) {
                std::vector<Id> best;
                for (const auto& candidate : viable) {
                    if (std::ranges::none_of(viable, [&](const auto& other) { return other.better_than(candidate); }))
                        best.push_back(candidate.id);
                }
                return best;
            }

        public:
            std::optional<std::size_t> select_input_signature(const call_expression& call, std::span<const signature_input> candidates) {
                std::vector<ranked_overload<std::size_t>> viable;
                for (std::size_t i = 0; i < candidates.size(); ++i) {
                    const auto& candidate = candidates[i];
                    const auto& parameters = candidate.parameters;
                    if (parameters.size() != candidate.types.size()) continue;
                    std::vector<std::size_t> order;
                    if (!map_arguments(target, call, parameters.size(), parameters, [&](std::size_t j) { return parameters[j].name.text(candidate.source); }, order, false)) continue;
                    ranked_overload<std::size_t> match{ i, {}, parameters.size() - call.arguments.size() };
                    for (std::size_t j = 0; j < call.arguments.size(); ++j) {
                        const auto index = order[j];
                        const auto& input = parameters[index];
                        parameter_symbol param{ {}, candidate.types[index] };
                        param.reference = input.reference;
                        param.borrow = input.borrow;
                        const auto rank = argument_rank(call.arguments[j], param, false, false);
                        if (!rank) break;
                        match.ranks.push_back(*rank);
                    }
                    if (match.ranks.size() == call.arguments.size()) viable.push_back(std::move(match));
                }
                const auto best = best_overloads(viable);
                if (best.size() != 1) return {};
                return best.front();
            }

        private:
            void warn_base_exact_match(node_id node, type_symbol owner, symbol_id selected, std::span<const symbol_id> inherited) {
                const auto call = std::get<call_expression>(syntax_at(node).value);
                const auto receiver = call.method ? expression(call.arguments.front()).type : error;
                auto accessible = [&](symbol_id id) {
                    const auto& fn = context.function_syntax(id);
                    return check_access(fn.visibility, id.file_index, fn.owner, call.name, {}, fn.friends, receiver, false);
                };
                if (!accessible(selected)) return;
                // Inspect only supplied arguments. Do not bind another call, evaluate
                // defaults or look for user conversions in the skipped overloads.
                for (auto id : inherited) {
                    const auto base = context.declaring_receiver(owner, id);
                    if (base == owner || !accessible(id)) continue;
                    std::vector<std::size_t> order;
                    if (!target.argument_order(call, id, order, false)) continue;
                    const auto& fn = context.function_syntax(id);
                    std::optional<template_registry::call_signature> signature;
                    if (!fn.patterns.empty() && !context.files[id.file_index].function_arguments.contains(id.index)) {
                        if (!target.templates) continue;
                        auto probe = call;
                        probe.order_arguments(order);
                        signature = target.templates->probe_signature(target, probe, id, bindings);
                        nodes = file.syntax.tree.nodes;
                        if (!signature) continue;
                    } else if (!call.template_arguments.empty()) continue;
                    const auto& params = std::get<function_symbol>(context[id].value).parameters;
                    bool exact = true;
                    for (std::size_t i = call.method; i < call.arguments.size(); ++i) {
                        const auto pos = order.empty() ? i : order[i];
                        if (pos >= params.size() || (signature && pos >= signature->parameters.size()) ||
                            argument_rank(call.arguments[i], params[pos], false, false, signature ? &signature->parameters[pos] : nullptr) != match_rank::exact) {
                            exact = false;
                            break;
                        }
                    }
                    if (!exact) continue;
                    const auto path = path_name(call.name.text(source));
                    const auto suffix = "." + path.substr(path.rfind('.') + 1);
                    auto issue = binding_diagnostic::at(call.name, language, msg::base_exact_match, context.declarations.native_definition(owner).name + suffix, context.declarations.native_definition(base).name + suffix);
                    issue.severity = diagnostic_severity::warning;
                    issue.selected = context.function_source(selected);
                    issue.candidates.push_back(context.function_source(id));
                    file.binding_diagnostics.push_back(std::move(issue));
                    return;
                }
            }

            std::optional<symbol_id> select_member_overload(node_id node, type_symbol receiver, std::span<const symbol_id> methods, std::span<const callable_range> pending, std::vector<symbol_id>* defer_unmatched = nullptr) {
                const auto& types = context.declarations;
                if (methods.size() < 2 || !is_native_type(receiver) || types.native_definition(receiver).base == error)
                    return select_overload(node, methods, pending, error, defer_unmatched);

                // An inherited overload competes only if every nearer group
                // is nonviable. An ambiguous or inaccessible match ends lookup.
                std::vector<symbol_id> remaining(methods.begin(), methods.end());
                for (auto owner = receiver; is_native_type(owner); owner = types.native_definition(owner).base) {
                    const auto& record = types.native_definition(owner);
                    const auto& syntax = context.files[record.file_index].syntax.tree[node_id{ record.node_index }];
                    const auto* declaration = std::get_if<native_type_declaration>(&syntax.value);
                    if (!declaration) break;
                    const auto boundary = std::stable_partition(remaining.begin(), remaining.end(), [&](symbol_id id) {
                        return id.file_index == record.file_index && context.function_syntax(id).owner.offset == declaration->name.offset;
                    });
                    if (boundary == remaining.begin()) continue;
                    if (boundary == remaining.end()) break;
                    std::vector<symbol_id> missed;
                    bool converted = false;
                    const auto selected = select_overload(node, std::span(remaining.begin(), boundary), pending, error, &missed, &converted);
                    if (selected && converted && pending.empty())
                        warn_base_exact_match(node, owner, *selected, std::span(boundary, remaining.end()));
                    if (selected || missed.empty()) return selected;
                    remaining.erase(remaining.begin(), boundary);
                }
                // Interface requirements at the end of the chain are peers.
                return select_overload(node, remaining, pending, error, defer_unmatched);
            }

            std::optional<symbol_id> select_overload(node_id node, std::span<const symbol_id> group, std::span<const callable_range> pending = {}, type_symbol constructor_type = error, std::vector<symbol_id>* defer_unmatched = nullptr, bool* converted = nullptr) {
                for (const auto arg : std::get<call_expression>(syntax_at(node).value).arguments)
                    if (const auto* value = file.expression_for(arg); value && value->type == error) return {};

                std::vector<viable_overload> viable;
                std::vector<symbol_id> families;
                std::vector<symbol_id> method_templates;
                for (const auto id : group) {
                    std::optional<std::vector<type_argument>> specialized;
                    const auto& fn = context.function_syntax(id);
                    if (!fn.patterns.empty() && !context.files[id.file_index].function_arguments.contains(id.index)) {
                        const auto& call = std::get<call_expression>(syntax_at(node).value);
                        if ((fn.method_template() || fn.extension) && !fn.interface_default) {
                            method_templates.push_back(id);
                            continue;
                        }
                        auto receiver = constructor_type;
                        if (receiver == error && call.method && fn.has_receiver() && !fn.extension && !call.arguments.empty() &&
                            fn.patterns.back().spelling.offset < fn.name.offset) receiver = expression(call.arguments.front()).type;
                        if (!target.templates || !is_native_type(receiver)) {
                            if (!machine_body) families.push_back(id);
                            continue;
                        }
                        specialized = target.templates->method_parameters(context.declaring_receiver(receiver, id), id);
                        nodes = file.syntax.tree.nodes;
                        if (!specialized || specialized->size() != std::get<function_symbol>(context[id].value).parameters.size()) continue;
                    }
                    const auto& call = std::get<call_expression>(syntax_at(node).value);
                    if (constructor_type == error && !call.template_arguments.empty()) continue;
                    if (machine_body && context.function_syntax(id).parameters.size() != call.arguments.size()) continue;
                    rank_overload(call, id, pending, specialized ? &*specialized : nullptr, viable);
                }

                // Distinct associated namespaces can contribute independent template families.
                if (viable.empty() && method_templates.empty() && families.size() == 1 && !defer_unmatched) return families.front();
                method_templates.insert(method_templates.end(), families.begin(), families.end());
                if (viable.empty() && !method_templates.empty() && target.templates) {
                    if (method_templates.size() == 1 && !defer_unmatched) return method_templates.front();
                    const auto request = std::get<call_expression>(syntax_at(node).value);
                    for (const auto id : method_templates) {
                        std::vector<std::size_t> order;
                        if (!target.argument_order(request, id, order, false)) continue;
                        auto probe = request;
                        probe.order_arguments(std::move(order));
                        const auto signature = target.templates->probe_signature(target, probe, id, bindings);
                        nodes = file.syntax.tree.nodes;
                        if (signature) rank_overload(request, id, pending, &signature->parameters, viable);
                    }
                }
                if (viable.empty() && defer_unmatched) {
                    defer_unmatched->assign(group.begin(), group.end());
                    return {};
                }
                const auto& call = std::get<call_expression>(syntax_at(node).value);
                if (constructor_type == error && method_templates.empty() && !call.template_arguments.empty()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::not_template, call.name.text(source)) });
                    file.binding_diagnostics.back().detail = source_problem{source_problem::not_template, node};
                    return {};
                }

                const auto best = best_overloads(viable);
                if (best.size() == 1) {
                    if (converted) {
                        const auto& winner = *std::ranges::find(viable, best.front(), &viable_overload::id);
                        *converted = std::ranges::any_of(winner.ranks, [](auto rank) { return rank != match_rank::exact; });
                    }
                    return best.front();
                }
                report_overload(call, best.empty() ? group : std::span<const symbol_id>(best), !best.empty());
                return {};
            }

            void report_overload(const call_expression& call, std::span<const symbol_id> group, bool ambiguous) {
                std::string arguments;
                const auto first = call.method && !group.empty() && context.function_syntax(group.front()).has_receiver();
                for (std::size_t i = first; i < call.arguments.size(); ++i) {
                    if (!arguments.empty()) arguments += ", ";
                    if (i >= call.positional_count() && !call.is_trailing_lambda(i))
                        arguments += std::string(call.labels[i - call.positional_count()].text(source)) + ": ";
                    const auto* value = file.expression_for(call.arguments[i]);
                    arguments += value ? type_name(value->type, value->scalar) : syntax_at(call.arguments[i]).span.text(source);
                }
                const auto message = ambiguous ? msg::ambiguous_overload : msg::no_matching_overload;
                binding_diagnostic issue{ call.name, language(message, call.name.text(source), arguments) };
                for (const auto id : group) issue.candidates.push_back(context.function_source(id));
                issue.detail = binding_diagnostic::overload_set{{group.begin(), group.end()}, ambiguous};
                file.binding_diagnostics.push_back(std::move(issue));
            }

            bool match_arguments(node_id node, const call_expression& call, symbol_id id) {
                const auto& fn = std::get<function_symbol>(context[id].value);
                const auto fixed = fn.parameters.size() - fn.variadic;
                const auto count = call.arguments.size();
                if (fn.c_variadic) {
                    if (!call.labels.empty() || count < fixed) {
                        report(node, language(msg::ffi_variadic));
                        return false;
                    }
                    for (std::size_t i = fixed; i < count; ++i) {
                        const auto& arg = expression(call.arguments[i]);
                        const auto type = arg.type;
                        const auto width = integer_width(type);
                        if (arg.scalar || !(is_floating(type) || type == boolean || is_pointer(type) || is_function_pointer(type) ||
                            type == null_pointer || width == 8 || width == 16 || width == 32 || width == 64))
                            report(call.arguments[i], language(msg::ffi_argument));
                    }
                    return true;
                }
                std::vector<std::size_t> order;
                if (!target.argument_order(call, id, order, true)) {
                    // On failure the order contains the successfully mapped arguments
                    // and any defaults preceding the first missing parameter.
                    auto& issue = file.binding_diagnostics.back();
                    if (std::holds_alternative<std::monostate>(issue.detail) && !fn.variadic && !call.trailing_lambda)
                        issue.detail = binding_diagnostic::argument_list{node, id, std::move(order)};
                    return false;
                }
                // Adapt in the caller's lookup scope before template deduction.
                // Named arguments keep their source evaluation order. A duration
                // used as the limit is not itself a task to start here.
                const bool generic = !context.function_syntax(id).patterns.empty();
                auto accepts_task = [&](std::size_t position) {
                    if (generic) return target.templates && target.templates->awaitable_parameter(id, position);
                    if (position >= fn.parameters.size()) return false;
                    const auto& param = std::get<parameter_symbol>(context[fn.parameters[position]].value);
                    return !param.reference && param.borrow == borrow_kind::none && !param.requires_constant &&
                        context.declarations.awaited_type(param.type) != error;
                };
                if (context.declarations.overloaded_operators.contains(token_kind::await_expression)) {
                    std::optional<call_expression> adapted;
                    for (std::size_t i = 0; i < count; ++i) {
                        if (!accepts_task(order.empty() ? i : order[i])) continue;
                        if (!adapted) adapted = call;
                        auto& argument = adapted->arguments[i];
                        argument = await_input(argument, syntax_at(argument).span);
                    }
                    if (adapted) replace_operator(node, std::move(*adapted));
                }
                std::get<call_expression>(file.syntax.tree.mutable_node(node).value).order_arguments(std::move(order));
                return true;
            }

            void supply_defaults(call_expression& call, symbol_id primary, symbol_id selected) {
                const auto& signature = std::get<function_symbol>(context[selected].value);
                const auto& params = signature.parameters;
                auto append = [&](syntax_value syntax, bound_expression value) {
                    const auto id = file.syntax.tree.append_default(call.name, std::move(syntax));
                    file.expressions.emplace_back(std::move(value));
                    return id;
                };
                auto converted = [&](std::size_t i) {
                    bound_expression value{ std::get<parameter_symbol>(context[params[i]].value).type, prvalue };
                    value.scalar = context[params[i]].scalar;
                    return value;
                };
                for (auto i : std::span(call.evaluation_order).last(call.defaults_used)) {
                    const auto inherited = signature.inherited_defaults.find(i);
                    const auto origin = inherited == signature.inherited_defaults.end() ? primary : inherited->second;
                    const auto& owner = context.files[origin.file_index];
                    const auto& param = context.function_syntax(origin).parameters[i];
                    const auto input = origin == primary ? params[i] : std::get<function_symbol>(context[origin].value).parameters.at(i);
                    const auto helper = std::get<parameter_symbol>(context[input].value).default_function;
                    if (helper) {
                        call_expression evaluate{ call.name, {} };
                        for (const auto from : *std::get<function_symbol>(context[*helper].value).default_inputs) {
                            evaluate.arguments.push_back(append(default_argument{ from, call.arguments[from] }, converted(from)));
                        }
                        call.arguments[i] = append(std::move(evaluate), converted(i));
                        file.bindings.emplace(call.arguments[i].index, *helper);
                    } else if (param.default_from) {
                        call.arguments[i] = append(default_argument{ param.default_from, call.arguments[*param.default_from] }, converted(i));
                    } else {
                        const auto& value = *owner.expression_for(*param.default_value);
                        if (value.type == null_pointer) call.arguments[i] = append(null_expression{}, value);
                        else call.arguments[i] = append(default_argument{}, value);
                    }
                }
            }

            bound_expression bind_optional_invocation(node_id node, call_expression call, node_id receiver, std::span<const callable_range> pending) {
                const auto type = expression(receiver).type;
                const auto item = fallback_type(type);
                const auto op = call.optional_import ? token_kind::safe_unwrap : token_kind::unwrap;
                const auto unwrapped = append_bound(call.name, unary_expression{ op, receiver, call.name },
                    { item, expression(receiver).category, {}, bound_operator{ op, type, item } });
                if (call.method) call.arguments.front() = unwrapped;
                else call.arguments.insert(call.arguments.begin(), unwrapped);
                call.optional_import = false;
                call.method = false;
                call.invoke_value = true;
                call.instruction = instruction_kind::none;
                file.indirect_calls.erase(node.index);
                replace_operator(node, std::move(call));
                return bind_call(node, std::get<call_expression>(syntax_at(node).value), pending);
            }

            bound_expression bind_indirect(node_id node, const call_expression& call, indirect_call target) {
                const auto name = call.name.text(source);
                const auto callable = context.declarations.callable_type(target.type);
                if (callable == error) {
                    if (target.type != error) {
                        file.binding_diagnostics.push_back({ call.name, language(msg::not_function, name) });
                        file.binding_diagnostics.back().detail = source_problem{source_problem::not_callable, node};
                    }
                    return {};
                }
                if (!call.template_arguments.empty()) {
                    report(node, language(msg::not_template, name), source_problem::not_template);
                    return {};
                }
                if (!call.labels.empty()) {
                    report(node, language(msg::named_arguments_unsupported), source_problem::positional_only);
                    return {};
                }
                const auto& signature = context.declarations.signature(callable);
                const auto arguments = std::span(call.arguments).subspan(target.binding ? 0 : 1);
                if (signature.parameters.size() != arguments.size()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, name,
                        std::to_string(signature.parameters.size()), std::to_string(arguments.size())) });
                    return {};
                }
                // Explicit pending() and implicit demands share a receiver
                // so that reuse analysis sees both forms of access.
                if (context.declarations.deferred_result(target.type) != error) {
                    if (target.field) {
                        report(node, language(msg::defer_owner));
                        return {};
                    }
                    if (target.binding) {
                        const auto receiver = append_bound(call.name, name_expression{}, { target.type, lvalue });
                        file.bindings.emplace(receiver.index, *target.binding);
                        auto request = call;
                        request.invoke_value = true;
                        request.arguments.insert(request.arguments.begin(), receiver);
                        replace_operator(node, std::move(request));
                        target.binding.reset();
                        file.indirect_calls.insert_or_assign(node.index, target);
                        return { signature.result, prvalue };
                    }
                }
                file.indirect_calls.insert_or_assign(node.index, target);
                for (std::size_t i = 0; i < arguments.size(); ++i) {
                    const auto* output = std::get_if<name_expression>(&syntax_at(arguments[i]).value);
                    if (output && output->declared_argument) report(arguments[i], msg::argument_writable);
                    else require_type(arguments[i], signature.parameters[i], argument_position{ i + 1 });
                }
                return { signature.result, prvalue };
            }

            bound_expression bind_iteration(node_id node, const call_expression& call) {
                const auto item = call.arguments.front();
                const auto source_node = std::get<variable_declaration>(nodes[item.index].value).initializer;
                const auto receiver = expression(source_node).type;
                if (!target.templates || expression(item).type == error || expression(call.arguments.back()).type == error) return {};
                template_registry::default_lookup lookup;
                const auto selected = target.templates->default_method(target, receiver, call, bindings, lookup);
                if (!selected) {
                    if (lookup.ambiguous) report(node, language(msg::ambiguous_name, call.name.text(source)));
                    else report(node, language(msg::vector_iteration));
                    return {};
                }
                const auto& fn = std::get<function_symbol>(context[*selected].value);
                file.bindings.insert_or_assign(node.index, *selected);
                const auto cv = place(source_node);
                file.receiver_calls.push_back({ *selected, inferred_access_owner(source_node, *selected), call.name,
                                               is_struct_type(receiver) && cv && (*cv & 1) != 0 });
                return { fn.return_type, prvalue };
            }

            bool valid_contract_call(node_id node, const call_expression& call, const bound_expression& result) {
                const auto target = file.symbol_for(node);
                if (!target || !std::holds_alternative<function_symbol>(context[*target].value)) return false;
                const auto& fn = context.function_syntax(*target);
                if (fn.evaluation != evaluation_policy::constant_capable || !fn.body() || fn.unsafe_call ||
                    fn.has_constant_parameters() || call.defaults_used || call.arguments.size() > 32) return false;
                auto supported = [&](const bound_expression& value) {
                    return is_integer(value.type) && integer_width(value.type) <= 64;
                };
                if (!supported(result)) return false;
                for (const auto id : call.arguments) {
                    if (!supported(expression(id))) return false;
                    if (const auto symbol = file.symbol_for(id))
                        if (const auto* param = std::get_if<parameter_symbol>(&context[*symbol].value); param && param->borrow != borrow_kind::none)
                            return false;
                }
                return std::ranges::all_of(fn.parameters, [](const parameter& p) { return p.borrow == borrow_kind::none; });
            }

            constant_string assertion_text(node_id argument) {
                const auto& value = expression(argument);
                const auto* text = std::get_if<constant_string>(&value.constant);
                if (std::holds_alternative<literal_expression>(nodes[argument.index].value) && value.type == string &&
                    text && !(*text)->empty() && !(*text)->contains('\0')) return *text;
                report(argument, language(msg::assert_message));
                return {};
            }

            bound_expression bind_assertion(node_id node, const call_expression& call) {
                const auto positional = call.arguments.size() - call.labels.size();
                if (positional < 1 || positional > 3 || (positional == 1 && !call.labels.empty())) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::assert_arguments) });
                    return {};
                }
                require_type(call.arguments.front(), boolean, argument_position{ 1 });
                if (positional == 1) return { void_type, prvalue };

                assertion_message message{};
                std::set<std::string_view> translations;
                for (std::size_t i = 1; i < call.arguments.size(); ++i) {
                    const auto argument = call.arguments[i];
                    if (i == 2 && positional == 3) {
                        // The target describes a source location. It need not have a constant value.
                        const auto* input = bindings ? bindings->argument_source(file, argument) : nullptr;
                        if (!input || input->template_argument || !std::holds_alternative<name_expression>(nodes[argument.index].value)) {
                            report(argument, language(msg::assert_input));
                            return {};
                        }
                        message.input = *input;
                        continue;
                    }
                    const auto text = assertion_text(argument);
                    if (!text) return {};
                    if (i == 1) {
                        message.text = text;
                        continue;
                    }
                    const auto label = call.labels[i - positional];
                    const auto locale = label.text(source);
                    if ((locale != "en" && locale != "zh") || !translations.insert(locale).second) {
                        file.binding_diagnostics.push_back({ label, language(msg::assert_translation) });
                        return {};
                    }
                    if (locale == language(msg::diagnostic_language)) message.text = text;
                }
                file.assertion_messages.insert_or_assign(node.index, std::move(message));
                return { void_type, prvalue };
            }

            void resolve_receiver_function(node_id node) {
                const auto candidate = target.receiver_candidates.find(node.index);
                if (candidate == target.receiver_candidates.end()) return;
                const auto id = candidate->second;
                const auto type = std::get<variable_symbol>(context[id].value).type.value_or(error);
                if (is_function_pointer(type) && context.declarations.signature(type).receiver)
                    file.indirect_calls.emplace(node.index, indirect_call{ type, id, {} });
                target.receiver_candidates.erase(candidate);
            }

            // Intrinsics have no function_symbol, but their labels and source
            // evaluation order follow the same rules as ordinary methods.
            bool order_intrinsic(node_id node, const call_expression& call, std::span<const std::string_view> names) {
                if (call.labels.empty() || !call.evaluation_order.empty()) return true;
                std::vector<std::size_t> order;
                if (!map_arguments(target, call, names.size() + 1, {}, [&](std::size_t i) { return names[i - 1]; }, order, true)) return false;
                std::get<call_expression>(file.syntax.tree.mutable_node(node).value).order_arguments(std::move(order));
                return true;
            }

            bound_expression bind_call(node_id node, const call_expression& call, std::span<const callable_range> pending, bool reflective_constructor = false) {
                if (call.method) resolve_receiver_function(node);
                if (call.instruction == instruction_kind::constant_assertion) return bind_assertion(node, call);
                if (call.instruction == instruction_kind::array_construct) {
                    const auto element = resolve_storage(path_name(call.name.text(source)));
                    if (!scalar_array_element(element) || call.arguments.size() != 1 ||
                        (!call.labels.empty() && call.labels.front().text(source) != "length")) {
                        report(node, language(msg::array_allocation));
                        return {};
                    }
                    const auto length = call.arguments.front();
                    const auto& count = expression(length);
                    const auto* n = std::get_if<std::int32_t>(&count.constant);
                    if (n && *n < 0) {
                        report(length, language(msg::array_allocation));
                        return {};
                    }
                    if (count.type != integer && !require_type(length, usize_type, msg::array_index)) return {};
                    return { array_of(element), prvalue };
                }
                if (iteration_instruction(call.instruction) && !call.trailing_lambda) return bind_iteration(node, call);
                if (call.invoke_value) {
                    if (auto result = bind_operator_call(node, token_kind::call_operator, call.name, call.arguments)) return *result;
                    return bind_indirect(node, call, { expression(call.arguments.front()).type, {}, {} });
                }
                if (const auto target = file.indirect_calls.find(node.index); target != file.indirect_calls.end() && target->second.binding) {
                    const auto& symbol = context[*target->second.binding];
                    const auto* param = std::get_if<parameter_symbol>(&symbol.value);
                    const auto type = param ? param->type : std::get<variable_symbol>(symbol.value).type.value_or(error);
                    if ((call.optional_import && is_function_pointer(type)) || ((call.optional_import || present.contains(node.index)) && is_optional(type))) {
                        const auto receiver = append_bound(call.name, name_expression{}, { type, lvalue });
                        file.bindings.emplace(receiver.index, *target->second.binding);
                        return bind_optional_invocation(node, call, receiver, pending);
                    }
                    if (is_native_type(type) && context.declarations.overloaded_operators.contains(token_kind::call_operator)) {
                        const auto receiver = append_bound(call.name, name_expression{}, { type, lvalue });
                        file.bindings.emplace(receiver.index, *target->second.binding);
                        auto args = call.arguments;
                        args.insert(args.begin(), receiver);
                        if (auto result = bind_operator_call(node, token_kind::call_operator, call.name, std::move(args))) {
                            file.indirect_calls.erase(node.index);
                            return *result;
                        }
                    }
                    return bind_indirect(node, call, { type, target->second.binding, {} });
                }
                if (!call.labels.empty() && (machine_body || (!call.method && !file.symbol_for(node) && call.instruction != instruction_kind::none))) {
                    report(node, language(msg::named_arguments_unsupported), source_problem::positional_only);
                    return {};
                }
                if (call.instruction == instruction_kind::literal_query) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, call.name.text(source), "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto arg = call.arguments.front();
                    if (const auto* name = std::get_if<name_expression>(&syntax_at(arg).value); name && name->declared_argument)
                        report(arg, msg::argument_writable);
                    const bool literal = literal_argument(context, file, arg);
                    replace_operator(node, literal_expression{ literal });
                    return { boolean, prvalue, literal };
                }
                bool resolved_group = false;
                if (call.method) {
                    if (call.uses_ordinary_lookup() && !call.super_call && !call.implicit_receiver) {
                        const auto input = call.arguments.front();
                        const auto original = expression(input).type;
                        if (!dereference_for_member(input, call.name, call.protocol_member)) return {};
                        if (expression(input).type != original)
                            return bind_call(node, std::get<call_expression>(syntax_at(node).value), pending);
                    }
                    if (is_optional(expression(call.arguments.front()).type)) {
                        auto projected = call;
                        projected.arguments.front() = member_receiver(call.arguments.front());
                        replace_operator(node, std::move(projected));
                        return bind_call(node, std::get<call_expression>(syntax_at(node).value), pending);
                    }
                    const auto receiver = expression(call.arguments.front()).type;
                    const bool accessor = call.protocol_member == "$get" || call.protocol_member == "$set";
                    const auto key = accessor ? std::string(call.protocol_member) + "$" + std::string(call.name.text(source)) : std::string{};
                    const auto member = accessor ? std::string_view(key) : call.protocol_member.empty() ? call.name.text(source) : call.protocol_member;
                    const auto owner = is_struct_pointer(receiver) ? pointee(receiver) : receiver;
                    if (is_struct_type(owner) || is_class_type(owner)) {
                        const auto& fields = context.declarations.native_definition(owner).fields;
                        const auto field = std::ranges::find_if(fields, [&](const auto& entry) {
                            return entry.first == member && (context.declarations.callable_type(entry.second) != error || (call.optional_import && is_optional(entry.second)));
                        });
                        if (field != fields.end()) {
                            const auto access = bind_member(node, expression(call.arguments.front()), call.name);
                            if (!access.operation) return {};
                            if (call.optional_import && (is_optional(access.type) || is_function_pointer(access.type))) {
                                const auto field = append_bound(call.name, unary_expression{ token_kind::dot, call.arguments.front(), call.name }, access);
                                return bind_optional_invocation(node, call, field, pending);
                            }
                            if (is_struct_type(access.type)) {
                                auto invoke = call;
                                invoke.arguments.front() = append_bound(call.name, unary_expression{ token_kind::dot, call.arguments.front(), call.name }, access);
                                invoke.method = false;
                                invoke.invoke_value = true;
                                replace_operator(node, std::move(invoke));
                                return bind_indirect(node, std::get<call_expression>(syntax_at(node).value), { access.type, {}, {} });
                            }
                            return bind_indirect(node, call, { access.type, {}, access.operation->field_index });
                        }
                    }
                    std::optional<symbol_id> selected;
                    template_registry::default_lookup defaults;
                    std::vector<symbol_id> unmatched;
                    auto lookup = receiver;
                    if (is_struct_type(receiver) || is_class_type(receiver)) {
                        const auto& record = context.declarations.native_definition(receiver);
                        if (syntax_at(call.arguments.front()).span.text(source) == "super" && (method || in_constructor)) {
                            lookup = call.super_interface.length ? resolve_storage(path_name(call.super_interface.text(source))) : record.base;
                            if (lookup == error || (call.super_interface.length && (!context.declarations.erased(lookup) ||
                                !context.declarations.subtype(receiver, lookup)))) {
                                report(node, language(msg::invalid_super));
                                return {};
                            }
                            std::get<call_expression>(file.syntax.tree.mutable_node(node).value).super_call = true;
                        }
                        auto members = [&](const auto& table) -> std::span<const symbol_id> {
                            const auto groups = table.find(lookup);
                            if (groups == table.end()) return {};
                            const auto found = groups->second.find(member);
                            if (found == groups->second.end()) return {};
                            return found->second;
                        };
                        const auto ordinary = members(context.methods);
                        const auto generic = members(context.method_templates);
                        // A type with no hierarchy has only a direct member index.
                        // Both paths must try defaults after exhausting the declared overloads.
                        const bool fallback = target.templates && target.templates->has_interface_default(member);
                        std::vector<symbol_id> methods(ordinary.begin(), ordinary.end());
                        methods.insert(methods.end(), generic.begin(), generic.end());
                        if (methods.empty()) {
                            const auto key = method_key(context.declarations.native_definition(lookup).name, member);
                            if (const auto found = context.functions.find(key); found != context.functions.end()) {
                                const auto id = found->second;
                                if (!fallback || !context.function_syntax(id).has_receiver()) selected = id;
                                else if (const auto overloads = context.function_overloads(id); !overloads.empty())
                                    methods.assign(overloads.begin(), overloads.end());
                                else methods.push_back(id);
                            }
                        }
                        if (!methods.empty()) {
                            if (!fallback && methods.size() == 1 && (call.template_arguments.empty() || !generic.empty()))
                                selected = methods.front();
                            else selected = select_member_overload(node, lookup, methods, pending, fallback ? &unmatched : nullptr);
                            if (!selected && unmatched.empty()) return {};
                            resolved_group = true;
                        }
                    } else if (const auto* primitive = is_text(receiver) && call.protocol_member.empty() ? find_text_member(member) : nullptr) {
                        if (!call.template_arguments.empty()) {
                            report(node, language(msg::not_template, member), source_problem::not_template);
                            return {};
                        }
                        if (primitive->indices.empty() && !call.labels.empty()) {
                            report(node, language(msg::named_arguments_unsupported), source_problem::positional_only);
                            return {};
                        }
                        if (!order_intrinsic(node, call, primitive->indices)) return {};
                        auto& bound = std::get<call_expression>(file.syntax.tree.mutable_node(node).value);
                        bound.instruction = primitive->instruction;
                        return bind_text(node, bound, primitive);
                    }
                    bool ambiguous = false;
                    if (!selected && target.templates && receiver != error) {
                        if (!pending.empty() && unmatched.empty()) {
                            defaults.bind_callables = [&](symbol_id method, const substitutions& enclosing) {
                                nodes = file.syntax.tree.nodes;
                                bind_callable_arguments(node, method, pending, &enclosing);
                                pending = {};
                            };
                        }
                        defaults.select = [&](std::span<const template_registry::specialized_method> methods) -> std::optional<symbol_id> {
                            nodes = file.syntax.tree.nodes;
                            const auto current = std::get<call_expression>(syntax_at(node).value);
                            std::vector<viable_overload> viable;
                            for (const auto& method : methods) rank_overload(current, method.id, pending, &method.parameters, viable);
                            const auto best = best_overloads(viable);
                            defaults.ambiguous = best.size() > 1;
                            return best.size() == 1 ? std::optional{ best.front() } : std::nullopt;
                        };
                        const auto prior = file.binding_diagnostics.size();
                        selected = target.templates->default_method(target, lookup, std::get<call_expression>(syntax_at(node).value), bindings, defaults);
                        nodes = file.syntax.tree.nodes;
                        if (!selected && file.binding_diagnostics.size() > prior) return {};
                        ambiguous = defaults.ambiguous;
                        if (selected && target.probing() && context.function_syntax(*selected).interface_default) return defaults.probe;
                        if (!selected && !ambiguous && !unmatched.empty()) {
                            const auto& request = std::get<call_expression>(syntax_at(node).value);
                            if (unmatched.size() == 1 && (request.template_arguments.empty() || context.function_syntax(unmatched.front()).method_template()))
                                selected = unmatched.front();
                            else selected = select_overload(node, unmatched, pending);
                            if (!selected) return {};
                        }
                    }
                    // Constraint evaluation during lookup can relocate the syntax vector.
                    const auto& current = std::get<call_expression>(syntax_at(node).value);
                    if (!selected && !ambiguous) selected = context.lookup_extension(file.scope, receiver, expression(current.arguments.front()).scalar, member, ambiguous);
                    // Iterator and range calls follow the same lookup as their
                    // explicit expansion. Synthetic accessors are not free calls.
                    if (!selected && !ambiguous && !machine_body && receiver != error && receiver != void_type &&
                        !current.implicit_receiver && current.uses_ordinary_lookup()) {
                        const auto free = context.lookup_call(file.scope, member, ambiguous);
                        if (free != context.functions.end()) selected = free->second;
                    }
                    if (!selected && !ambiguous && current.implicit_receiver && current.arguments.size() > 1 && !machine_body) {
                        // A bare call in a method can name a free function. The
                        // synthetic receiver is not one of its arguments.
                        auto free = current;
                        free.method = false;
                        free.arguments.erase(free.arguments.begin());
                        if (!associated_functions(free, {}).empty()) {
                            std::vector<callable_range> arguments(pending.begin(), pending.end());
                            for (auto& range : arguments) --range.argument;
                            std::get<call_expression>(file.syntax.tree.mutable_node(node).value) = std::move(free);
                            target.pending_adl.insert(node.index);
                            return bind_resolved_call(node, arguments, reflective_constructor, false);
                        }
                    }
                    if (!selected) {
                        if (!defaults.candidates.empty()) report_overload(current, defaults.candidates, defaults.ambiguous);
                        else if (ambiguous) file.binding_diagnostics.push_back({ current.name, language(msg::ambiguous_name, member) });
                        else if (current.protocol_member == "$set") report(node, language(msg::readonly_variable, current.name.text(source)));
                        else if (receiver != error) {
                            file.binding_diagnostics.push_back({ current.name, language(msg::unknown_member, spelling(receiver), member) });
                            if (current.protocol_member.empty()) file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::method;
                        }
                        return {};
                    }
                    const auto& declaration = context.function_syntax(*selected);
                    if (declaration.is_static) {
                        file.binding_diagnostics.push_back({ current.name, language(msg::static_requires_type, member) });
                        file.binding_diagnostics.back().detail = binding_diagnostic::static_call{node, *selected};
                        return {};
                    }
                    file.bindings.insert_or_assign(node.index, *selected);
                    std::get<call_expression>(file.syntax.tree.mutable_node(node).value).instruction = instruction_kind::none;
                }
                return bind_resolved_call(node, pending, reflective_constructor, resolved_group);
            }

            std::vector<symbol_id> inherited_static_overloads(const call_expression& call, symbol_id selected, type_symbol& owner) const {
                std::vector<symbol_id> result;
                if (!context.function_syntax(selected).is_static) return result;
                const auto name = path_name(call.name.text(source));
                const auto dot = name.rfind('.');
                if (dot == name.npos) return result;
                bool ambiguous = false;
                const auto type = resolve_type(name.substr(0, dot), ambiguous);
                if (ambiguous || !is_native_type(type)) return result;
                owner = context.declaring_receiver(type, selected);
                std::set<std::string> signatures;
                auto append = [&](symbol_id method) {
                    auto include = [&](symbol_id id) {
                        if (!target.templates || signatures.insert(target.templates->inherited_signature(type, id)).second)
                            result.push_back(id);
                    };
                    const auto group = context.function_overloads(method);
                    if (group.empty()) include(method);
                    else for (auto id : group) include(id);
                };
                for (auto base = context.declarations.native_definition(owner).base; is_native_type(base);) {
                    const auto& record = context.declarations.native_definition(base);
                    const auto found = context.functions.find(method_key(record.name, name.substr(dot + 1)));
                    if (found != context.functions.end() && context.function_syntax(found->second).is_static) {
                        if (result.empty()) append(selected);
                        append(found->second);
                    }
                    base = record.base;
                }
                return result;
            }

            std::vector<symbol_id> associated_functions(const call_expression& call, std::optional<symbol_id> ordinary) const {
                std::vector<symbol_id> result;
                const auto name = call.name.text(source);
                if (call.global || call.method || call.static_owner.length || call.instruction != instruction_kind::none ||
                    call.arguments.empty() || name.contains('.') || !call.protocol_member.empty() || call.delegation ||
                    call.assemble_fields || call.base_init || call.uninitialized || call.copy_construction) return result;
                if (ordinary) {
                    const auto& fn = context.function_syntax(*ordinary);
                    if (fn.owner.length || fn.template_origin || fn.overloaded_operator != token_kind::bad_token) return result;
                }
                auto append = [&](symbol_id id) {
                    const auto group = context.function_overloads(id);
                    if (group.empty()) result.push_back(id);
                    else result.insert(result.end(), group.begin(), group.end());
                };
                std::vector<type_symbol> associated;
                for (const auto arg : call.arguments)
                    if (const auto* value = file.expression_for(arg)) context.collect_associated_types(value->type, associated);
                for (const auto type : associated) {
                    const auto key = qualify(context.declaring_scope(type)->name, name);
                    target.associated_lookups.insert(key);
                    const auto found = context.functions.find(key);
                    if (found == context.functions.end() || found->second == ordinary || std::ranges::contains(result, found->second)) continue;
                    const auto& fn = context.function_syntax(found->second);
                    if (!fn.contracts.file_private && !fn.owner.length && !fn.extension) append(found->second);
                }
                if (!result.empty() && ordinary) append(*ordinary);
                return result;
            }

            bound_expression bind_resolved_call(node_id node, std::span<const callable_range> pending, bool reflective_constructor, bool resolved_group) {
                const auto& call = std::get<call_expression>(syntax_at(node).value);
                if (call.instruction == instruction_kind::text_construct) return bind_text(node, call);
                if (!call.template_arguments.empty() && call.instruction != instruction_kind::none) {
                    report(node, language(msg::not_template, call.name.text(source)), source_problem::not_template);
                    return {};
                }
                if (atomic_instruction(call.instruction)) return bind_atomic(node, call);
                if (call.instruction == instruction_kind::system_error) {
                    if (call.arguments.size() != 2) {
                        report(node, language(msg::argument_count, "__system_error", "2", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto reason = expression(call.arguments[0]).type;
                    if (reason != error && !is_enum_type(reason)) report(call.arguments[0], language(msg::exception_type), source_problem::exception_type);
                    require_type(call.arguments[1], usize_type, argument_position{ 2 });
                    return { exception_type, prvalue };
                }
                if (call.instruction == instruction_kind::fault_transfer) {
                    if (call.arguments.size() != 3) {
                        report(node, language(msg::argument_count, "__fault_transfer", "3", std::to_string(call.arguments.size())));
                        return {};
                    }
                    if (!nodes[node.index].unsafe_context) report(node, language(msg::unsafe_fault_transfer));
                    require_type(call.arguments[0], pointer_to(byte_type), argument_position{ 1 });
                    require_type(call.arguments[1], pointer_to(byte_type, 1), argument_position{ 2 });
                    require_type(call.arguments[2], usize_type, argument_position{ 3 });
                    return { usize_type, prvalue };
                }
                if (call.instruction == instruction_kind::native_syscall) {
                    const auto name = call.name.text(source);
                    const std::size_t arity = name == "__syscall6" ? 7 : 4;
                    if (call.arguments.size() != arity) {
                        report(node, language(msg::argument_count, name, std::to_string(arity), std::to_string(call.arguments.size())));
                        return {};
                    }
                    if (!nodes[node.index].unsafe_context) report(node, language(msg::unsafe_syscall));
                    for (std::size_t i = 0; i < call.arguments.size(); ++i)
                        require_type(call.arguments[i], usize_type, argument_position{ i + 1 });
                    return { isize_type, prvalue };
                }
                if (call.instruction == instruction_kind::object_address) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "__addressof", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto object = call.arguments.front();
                    if (!is_class_type(expression(object).type)) {
                        if (expression(object).type != error) report(object, language(msg::class_address_required));
                        return {};
                    }
                    return { pointer_to(void_type, 1), prvalue };
                }
                if (call.instruction == instruction_kind::exchange_acquire || call.instruction == instruction_kind::store_release) {
                    if (call.arguments.size() != 2) {
                        report(node, language(msg::argument_count, call.name.text(source), "2", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto word = integer_type(32, true);
                    require_type(call.arguments[0], pointer_to(word), argument_position{ 1 });
                    require_type(call.arguments[1], word, argument_position{ 2 });
                    return { call.instruction == instruction_kind::exchange_acquire ? word : void_type, prvalue };
                }
                if (call.instruction == instruction_kind::exclusive) {
                    if (call.arguments.size() != 1 ||
                        !std::holds_alternative<name_expression>(nodes[call.arguments.front().index].value)) {
                        report(node, language(msg::invalid_resource_contract));
                        return {};
                    }
                    pending_predicates.insert(node.index);
                    return { boolean, prvalue };
                }
                if (call.instruction == instruction_kind::assume) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, call.name.text(source), "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto condition = call.arguments.front();
                    require_type(condition, boolean, argument_position{ 1 });
                    if (const auto* known = std::get_if<bool>(&expression(condition).constant); known && !*known)
                        report(condition, language(msg::invalid_assumption));
                    if (const auto ownership = ownership_assumption(nodes, condition)) {
                        pending_predicates.erase(ownership->predicate.index);
                        return { void_type, prvalue };
                    }
                    allow_predicates(condition);
                    const auto start = nodes[condition.index].span.offset;
                    for (auto i = condition.index + 1; i && nodes[i - 1].span.offset >= start; --i) {
                        const auto& item = nodes[i - 1].value;
                        const auto* unary = std::get_if<unary_expression>(&item);
                        const auto* nested = std::get_if<call_expression>(&item);
                        if (std::holds_alternative<assignment_expression>(item) || (nested && !memory_predicate(nested->instruction)) ||
                            std::holds_alternative<subscript_expression>(item) || (unary && unary->operation == token_kind::star)) {
                            report(condition, language(msg::invalid_assumption));
                            break;
                        }
                    }
                    return { void_type, prvalue };
                }
                if (call.instruction == instruction_kind::entry_address) {
                    if (call.arguments.size() == 1) {
                        const auto invocation = call.arguments.front();
                        const auto id = file.symbol_for(invocation);
                        if (id && std::holds_alternative<call_expression>(nodes[invocation.index].value) &&
                            std::holds_alternative<function_symbol>(context[*id].value) && context.function_syntax(*id).naked &&
                            std::ranges::all_of(context.function_syntax(*id).parameters, [](const auto& p) { return p.requires_constant; }))
                            return { usize_type, prvalue };
                    }
                    report(node, language(msg::native_entry));
                    return {};
                }
                if (call.instruction == instruction_kind::link_address) {
                    if (call.arguments.size() != 1 || expression(call.arguments.front()).type != type_symbol::string) {
                        report(node, language(msg::link_symbol));
                        return {};
                    }
                    return { usize_type, prvalue };
                }
                if (call.instruction == instruction_kind::fastfail) {
                    if (!call.arguments.empty()) report(node, language(msg::argument_count, "__fastfail", "0", std::to_string(call.arguments.size())));
                    bound_expression result{ void_type, prvalue };
                    result.noreturn = true;
                    return result;
                }
                if (memory_predicate(call.instruction) || call.instruction == instruction_kind::assume_bounds) {
                    if (call.arguments.size() != 2) {
                        report(node, language(msg::argument_count, call.name.text(source), "2", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto ptr = expression(call.arguments.front()).type;
                    const auto aligned = call.instruction == instruction_kind::aligned;
                    if (!is_pointer(ptr) || (!aligned && pointee(ptr) == void_type) ||
                        (call.instruction == instruction_kind::writable && points_to_const(ptr))) {
                        report(node, language(msg::storage_required));
                        return {};
                    }
                    const auto count = call.arguments.back();
                    if (!require_type(count, usize_type, argument_position{ 2 })) return {};
                    if (!aligned && !require_complete(call.arguments.front(), pointee(ptr))) return {};
                    if (call.instruction == instruction_kind::assume_bounds) return { ptr, prvalue };
                    auto pointer = call.arguments.front();
                    while (const auto* group = std::get_if<parenthesized_expression>(&nodes[pointer.index].value))
                        pointer = group->expression;
                    const auto value = expression(count).converted_constant();
                    const auto* bytes = std::get_if<sized_integer>(&value);
                    if (!std::holds_alternative<name_expression>(nodes[pointer.index].value) ||
                        (aligned && (!bytes || !std::has_single_bit(bytes->low_bits())))) {
                        report(node, language(msg::predicate_operands));
                        return {};
                    }
                    pending_predicates.insert(node.index);
                    return { boolean, prvalue };
                }
                if (call.instruction == instruction_kind::use_register) return bind_register_request(call);
                if (call.instruction == instruction_kind::choose) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "target.choose", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto count = call.arguments.front();
                    if (!require_type(count, integer, argument_position{ 1 })) return {};
                    const auto value = expression(count).converted_constant();
                    if (const auto* n = std::get_if<std::int32_t>(&value); n && *n <= 0) {
                        report(count, language(msg::machine_choice_count));
                        file.binding_diagnostics.back().detail = binding_diagnostic::integer_choices{{count, {{1, false}, {2, false}, {3, false}}}};
                        return {};
                    }
                    return { integer, prvalue };
                }
                if (call.instruction == instruction_kind::supports) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "target.supports", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto type = machine::cpu_feature_type(context, machine_body->machine_target);
                    const auto argument = expression(call.arguments.front()).type;
                    if (argument == error) return {};
                    if (!is_enum_type(type) || argument != type) {
                        report(node, language(msg::machine_feature_type, machine_body->machine_target));
                        if (is_enum_type(type))
                            file.binding_diagnostics.back().detail = binding_diagnostic::feature_argument{call.arguments.front(), type};
                        return {};
                    }
                    return { boolean, prvalue };
                }
                if (call.instruction == instruction_kind::emit) {
                    if (machine_body->selects_instructions()) {
                        report(node, language(msg::machine_selection_emit));
                        return {};
                    }
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "emit", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto& value = expression(call.arguments.front());
                    if (call.word_bits && value.type != error && (!is_integer(value.type) || (!std::holds_alternative<std::monostate>(value.constant) &&
                        std::holds_alternative<std::monostate>(resize_integer(value.constant, integer_type(call.word_bits, true)))))) {
                        report(node, language(msg::machine_encoding, machine_body->name.text(source)));
                    }
                    return { void_type, prvalue };
                }
                if (call.instruction == instruction_kind::fence) return bind_fence(call);
                if (machine_body) {
                    const auto type = machine::lookup_record(context, machine_body->machine_target, call.name.text(source));
                    if (is_machine_record(type)) return construct_record(type, call);
                    const auto target = resolve_machine_call(node, call);
                    if (!target) return {};
                    file.bindings.emplace(node.index, *target);
                }
                auto id = file.symbol_for(node);
                if (!resolved_group && !machine_body && !reflective_constructor && !call.method &&
                    (id || target.pending_adl.contains(node.index))) {
                    auto owner = error;
                    const auto candidates = id && call.name.text(source).contains('.') ?
                        inherited_static_overloads(call, *id, owner) : associated_functions(call, id);
                    if (!candidates.empty()) {
                        const auto chosen = candidates.size() == 1 ? std::optional{ candidates.front() } :
                            select_member_overload(node, owner, candidates, pending);
                        if (!chosen) {
                            file.bindings.erase(node.index);
                            return {};
                        }
                        file.bindings.insert_or_assign(node.index, *chosen);
                        return bind_resolved_call(node, pending, reflective_constructor, true);
                    }
                    if (!id && target.pending_adl.contains(node.index)) {
                        file.binding_diagnostics.push_back({ call.name, language(msg::undeclared_function, call.name.text(source)) });
                        file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::function;
                        return {};
                    }
                }
                if (!id) {
                    bool ambiguous = false;
                    const auto path = path_name(call.name.text(source));
                    const bool record_template = !call.assemble_fields && !call.delegation && target.templates &&
                        ((bindings && bindings->record_template(path)) || target.templates->has_record(file.scope, path));
                    type_argument applied{ error, {} };
                    const auto type = file.record_constructors.contains(node.index) ? file.record_constructors.at(node.index)
                                                      : call.base_init && is_native_type(return_type.value_or(error)) ? context.declarations.native_definition(*return_type).base
                                                      : call.assemble_fields || call.delegation ? return_type.value_or(error)
                                                      : record_template ? target.templates->construct(target, call, bindings, applied, expected_value(node))
                                                      : bindings && bindings->types.contains(path) ? bindings->types.at(path)
                                                      : context.declarations.resolve(file.scope, path, ambiguous);
                    if (!call.labels.empty() && !is_class_type(type) && !is_struct_type(type)) {
                        report(node, language(msg::named_arguments_unsupported), source_problem::positional_only);
                        return {};
                    }
                    if (is_distinct_type(type)) {
                        const auto& named = context.declarations.distinct_definition(type);
                        if (!record_template && !call.template_arguments.empty()) {
                            report(node, language(msg::scalar_usage));
                            return {};
                        }
                        if (call.arguments.size() != 1) {
                            report(node, language(msg::argument_count, named.name, "1", std::to_string(call.arguments.size())));
                            return {};
                        }
                        const auto arg = call.arguments.front();
                        if (!require_type(arg, named.base, argument_position{ 1 })) return {};
                        bound_expression value{ type, prvalue, expression(arg).converted_constant() };
                        value.distinct_construction = true;
                        return value;
                    }
                    if (record_template ? applied.scalar.has_value() : context.declarations.scalar(file.scope, path).has_value()) {
                        report(node, language(msg::scalar_usage));
                        return {};
                    }
                    if (is_struct_type(type) || is_class_type(type)) {
                        if (!require_complete(node, type)) return {};
                        if (context.declarations.is_data_enum(type)) {
                            report(node, language(msg::variant_constructor, spelling(type)));
                            return {};
                        }
                        if (target.templates && !target.templates->prepare_destructor(target, call.name, type)) {
                            report(node, language(msg::invalid_destructor));
                            return {};
                        }
                        const auto& record = context.declarations.native_definition(type);
                        if (record.abstract && !call.assemble_fields && !call.delegation) {
                            report(node, language(msg::abstract_construction, record.name));
                            return {};
                        }
                        if (record.erased()) {
                            if (call.arguments.size() != 1 || !call.labels.empty()) {
                                report(node, language(msg::argument_count, record.name, "1", std::to_string(call.arguments.size())));
                                return {};
                            }
                            if (!require_type(call.arguments.front(), type, argument_position{ 1 })) return {};
                            return { type, prvalue };
                        }
                        if (record.cpp_object && record.file_index != file.scope.file_index) {
                            // Resolve a typed factory like a static method, including
                            // template deduction, overloads, unsafe and throws checks.
                            const auto arity = std::to_string(call.arguments.size());
                            const auto factory = context.functions.find(method_key(record.name, cpp_constructor_name(call.arguments.size())));
                            // Keep the requested specialization even if a
                            // previous pass already provided another factory.
                            file.record_constructors.emplace(node.index, type);
                            if (factory == context.functions.end()) {
                                report(node, language(msg::cpp_constructor, record.name, arity));
                                return {};
                            }
                            file.bindings.insert_or_assign(node.index, factory->second);
                            return bind_call(node, call, pending);
                        }
                        if (record_template || (call.base_init && record.name.contains('<'))) file.record_constructors.emplace(node.index, type);
                        if (call.uninitialized) return { type, prvalue };
                        if (is_struct_type(type) && !call.delegation && !call.assemble_fields && call.arguments.size() == 1 &&
                            call.labels.empty() && context.declarations.derives(expression(call.arguments.front()).type, type)) {
                            auto& copy = std::get<call_expression>(file.syntax.tree.mutable_node(node).value);
                            copy.copy_construction = true;
                            copy.base_copy = expression(call.arguments.front()).type != type;
                            if (copy.base_copy && !context.declarations.can_copy(type, true))
                                report(node, language(msg::copy_unavailable, spelling(type)));
                            return { type, prvalue };
                        }
                        if (!call.assemble_fields) {
                            const auto factory = context.functions.find(method_key(record.name, constructor_name));
                            if (factory != context.functions.end()) {
                                return bind_constructor(node, type, factory->second, pending);
                            }
                        }
                        if (!call.labels.empty() && record.span_pointer != error) {
                            report(node, language(msg::named_arguments_unsupported), source_problem::positional_only);
                            return {};
                        }
                        if (record.is_union) {
                            report(node, language(msg::union_fields));
                            return {};
                        }
                        if (record.opaque_class) {
                            report(node, language(msg::opaque_constructor, record.name));
                            return {};
                        }
                        if (!record_template && !call.template_arguments.empty()) report(node, language(msg::not_template, record.name), source_problem::not_template);
                        if (record.span_pointer != error && call.arguments.size() == 1) {
                            const auto array = call.arguments.front();
                            const auto input = expression(array).type;
                            const bool dynamic = is_array_type(input);
                            const auto element = dynamic ? element_type(input) : is_fixed_array(input) ? fixed_element(input) : error;
                            const auto access = dynamic ? std::optional<unsigned>(access_path(context, file, nodes, array) == path_access::view) : place(array);
                            if (element == error || (dynamic && !scalar_array_element(element)) || !compatible_storage_element(element, pointee(record.span_pointer)) ||
                                !access || (*access & ~qualifiers(record.span_pointer))) {
                                report(array, language(msg::invalid_borrow));
                                return {};
                            }
                            if (!points_to_const(record.span_pointer)) require_write_access(array);
                            std::get<call_expression>(file.syntax.tree.mutable_node(node).value).instruction = instruction_kind::span_array;
                            return { type, prvalue };
                        }
                        const bool bypass_visibility = reflective_constructor && syntax_at(node).unsafe_context;
                        if (!call.assemble_fields && (record.base != error || call.arguments.size() < record.fields.size())) {
                            if (const auto factory = context.find_function(method_key(record.name, field_defaults_name))) {
                                std::vector<std::size_t> order;
                                if (!target.argument_order(call, *factory, order, true)) return {};
                                for (std::size_t i = 0; i < call.arguments.size(); ++i)
                                    if (!bypass_visibility && !check_field_access(record, order.empty() ? i : order[i], call.name)) return {};
                                return bind_constructor(node, type, *factory, pending);
                            }
                        }
                        if (!call.labels.empty()) {
                            std::vector<std::size_t> order;
                            if (!map_arguments(target, call, record.fields.size(), {}, [&](std::size_t i) -> std::string_view {
                                return record.fields[i].first;
                            }, order, true)) return {};
                            auto& bound = std::get<call_expression>(file.syntax.tree.mutable_node(node).value);
                            std::vector<node_id> reordered(order.size());
                            for (std::size_t i = 0; i < order.size(); ++i) reordered[order[i]] = call.arguments[i];
                            bound.arguments = std::move(reordered);
                            bound.evaluation_order = std::move(order);
                        }
                        if (record.fields.size() != call.arguments.size()) {
                            report(node, language(msg::argument_count, record.name, std::to_string(record.fields.size()), std::to_string(call.arguments.size())));
                            return {};
                        }
                        auto fields = std::make_shared<array_value>();
                        bool constant = is_struct_type(type) && record.span_pointer == error &&
                            !context.declarations.indirect_result(type) && !context.declarations.contains_reference(type);
                        for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                            const auto arg = call.arguments[i];
                            if (!bypass_visibility && !check_field_access(record, i, call.name)) return {};
                            const auto field_type = record.fields[i].second;
                            if (record.reference(i)) {
                                const auto cv = place(arg);
                                if (bit_selection(arg) || !syntax_at(arg).ref_prefix || expression(arg).type != field_type ||
                                    (record.access[i] == field_access::mut_ref && (!cv || *cv))) report(arg, language(msg::invalid_borrow));
                                else if (record.access[i] == field_access::mut_ref) mark_handle_replacement(arg, field_type);
                                continue;
                            }
                            if (is_fixed_array(field_type)) {
                                if (call.assemble_fields && expression(arg).type == field_type) {
                                    constant = false;
                                    continue;
                                }
                                if (!bind_array_field(arg, field_type)) return {};
                            } else {
                                constant &= require_type(arg, field_type, argument_position{ i + 1 });
                            }
                            if (!constant) continue;
                            fields->elements.push_back(expression(arg).converted_constant());
                            constant = !std::holds_alternative<std::monostate>(fields->elements.back());
                        }
                        if (constant) return { type, prvalue, std::move(fields) };
                        return { type, prvalue };
                    }
                    const auto found = instruction_candidates.find(node.index);
                    if (found == instruction_candidates.end()) return {};
                    if (!call.template_arguments.empty()) {
                        report(node, language(msg::not_template, call.name.text(source)), source_problem::not_template);
                        return {};
                    }
                    return machine::bind_instruction_call(context, file, node, call, found->second);
                }

                if (!resolved_group && !machine_body && !context.overloads.empty()) {
                    if (const auto group = context.function_overloads(*id); !group.empty()) {
                        id = select_overload(node, group, pending);
                        if (!id) {
                            const auto& arguments = std::get<call_expression>(syntax_at(node).value).arguments;
                            for (const auto& range : pending) {
                                file.function_addresses.erase(range.expression.index);
                                file.expressions[arguments[range.argument].index] = bound_expression{};
                            }
                            file.bindings.erase(node.index);
                            return {};
                        }
                        file.bindings.insert_or_assign(node.index, *id);
                    }
                }
                if (lock_block(*id, call) && call.arguments.size() == 2 &&
                    (pending.empty() || !file.closures.contains(call.arguments.back().index))) {
                    report(call.arguments.back(), language(msg::lambda_static));
                    return {};
                }
                if (!pending.empty()) bind_callable_arguments(node, *id, pending);
                return bind_direct_call(node, std::get<call_expression>(syntax_at(node).value), *id);
            }

            bool bind_array_field(node_id arg, type_symbol field_type) {
                pending_inline_arrays.erase(arg.index);
                const auto* literal = std::get_if<array_expression>(&syntax_at(arg).value);
                if (!literal) {
                    report(arg, language(msg::fixed_value));
                    return false;
                }
                if (!literal->elements.empty() && literal->elements.size() != fixed_length(field_type)) {
                    if (expression(arg).type != field_type) {
                        report(arg, language(msg::fixed_length));
                        file.binding_diagnostics.back().detail = binding_diagnostic::array_size{arg, field_type};
                    }
                    return false;
                }
                auto& array = expression(arg);
                const bool contextual = array.type == field_type;
                array.type = field_type;
                auto items = std::make_shared<array_value>();
                bool known = !literal->elements.empty();
                for (const auto item : literal->elements) {
                    auto& value = expression(item);
                    if (!contextual) {
                        value.conversion = implicit_conversion::identity;
                        known &= require_type(item, fixed_element(field_type), msg::initializer);
                    }
                    items->elements.push_back(value.converted_constant());
                    known &= !std::holds_alternative<std::monostate>(items->elements.back());
                }
                array.constant = known ? constant_value{ items } : constant_value{};
                return true;
            }

            bound_expression bind_constructor(node_id node, type_symbol type, symbol_id factory, std::span<const callable_range> pending) {
                const auto site = std::get<call_expression>(syntax_at(node).value).name;
                const auto group = context.function_overloads(factory);
                if (!group.empty()) {
                    const auto chosen = select_overload(node, group, pending, type);
                    if (!chosen) return {};
                    factory = *chosen;
                }
                if (!context.function_syntax(factory).patterns.empty()) {
                    if (!target.templates) return {};
                    const auto instance = target.templates->concrete_method(target, site, type, factory);
                    nodes = file.syntax.tree.nodes;
                    if (!instance) {
                        report(node, language(msg::record_template, spelling(type)));
                        return {};
                    }
                    factory = *instance;
                }
                file.bindings.insert_or_assign(node.index, factory);
                if (!pending.empty()) bind_callable_arguments(node, factory, pending);
                return bind_direct_call(node, std::get<call_expression>(syntax_at(node).value), factory);
            }

            bool matching_access_overloads(symbol_id reader, symbol_id writer) const {
                const auto& read = std::get<function_symbol>(context[reader].value);
                const auto& write = std::get<function_symbol>(context[writer].value);
                if (read.return_type != write.return_type || context[reader].scalar != context[writer].scalar ||
                    read.parameters.size() != write.parameters.size()) return false;
                for (std::size_t i = 0; i < read.parameters.size(); ++i) {
                    const auto& a = std::get<parameter_symbol>(context[read.parameters[i]].value);
                    const auto& b = std::get<parameter_symbol>(context[write.parameters[i]].value);
                    if (a.type != b.type || context[read.parameters[i]].scalar != context[write.parameters[i]].scalar) return false;
                    if (i && (a.borrow != b.borrow || a.reference != b.reference)) return false;
                }
                return true;
            }

            bound_expression bind_direct_call(node_id node, const call_expression& call, symbol_id primary, type_symbol desired = error, type_symbol reflected_owner = error, std::optional<symbol_id> reader = {}) {
                std::optional<symbol_id> id = primary;
                const auto& declaration = callee_declaration(primary);
                if (!(reflected_owner != error && nodes[node.index].unsafe_context)) {
                    const auto receiver = call.method && !call.arguments.empty() ? expression(call.arguments.front()).type : error;
                    if (!check_access(declaration.visibility, primary.file_index, declaration.owner, call.name, call.name.text(source), declaration.friends, receiver, true, declaration.name)) return {};
                }
                if (declaration.external() && declaration.result_reference != borrow_kind::none &&
                    declaration.contracts.result_sources.parameters.empty() && !syntax_at(node).unsafe_context)
                    report(node, language(msg::unsafe_result_source));
                if (call.super_call && declaration.modifiers.abstract) {
                    report(node, language(msg::invalid_super));
                    return {};
                }
                if (!machine_body && !match_arguments(node, call, primary)) return {};
                // An await adapter may have appended nodes and reordered labels.
                const auto& matched = std::get<call_expression>(syntax_at(node).value);
                // A failed deduction must not leave unfilled argument slots in
                // the recovered tree. Later analyses still walk invalid calls.
                auto failed_call = [&]() -> bound_expression {
                    auto& failed = std::get<call_expression>(file.syntax.tree.mutable_node(node).value);
                    if (!failed.evaluation_order.empty()) failed.restore_arguments();
                    return {};
                };
                // Interface lookup has already specialized both receiver and method.
                const bool specialized = target.templates && (context.function_syntax(*id).interface_default || context.files[id->file_index].function_arguments.contains(id->index));
                if (!specialized && target.templates && !context.function_syntax(*id).patterns.empty()) {
                    // Evaluating a constraint may append a predicate body in this
                    // very file. Do not retain a reference into the syntax vector.
                    const auto request = matched;
                    if (desired == error) desired = expected_value(node);
                    // A declared result only needs substitution. An inferred
                    // result requires the normal specialization and body.
                    if (target.probing() || (target.mode == file_semantics::binding_mode::alias && !context.function_syntax(*id).deduce_result)) {
                        auto probe = target.templates->probe_call(target, request, *id, bindings, desired);
                        nodes = file.syntax.tree.nodes;
                        return probe;
                    }
                    id = target.templates->instantiate(target, request, *id, bindings, desired, reflected_owner);
                    nodes = file.syntax.tree.nodes;
                    if (!id) {
                        file.bindings.erase(node.index);
                        return failed_call();
                    }
                    file.bindings.insert_or_assign(node.index, *id);
                } else if (!specialized && !matched.template_arguments.empty()) {
                    report(node, language(msg::not_template, matched.name.text(source)), source_problem::not_template);
                    return failed_call();
                }
                if (reader && !target.probing() && target.mode != file_semantics::binding_mode::alias) {
                    if (!context.function_syntax(*reader).patterns.empty()) {
                        const auto request = std::get<call_expression>(syntax_at(node).value);
                        reader = target.templates->instantiate(target, request, *reader, bindings, desired);
                        nodes = file.syntax.tree.nodes;
                        if (!reader) return failed_call();
                    }
                    // Match the resolved parameter types, including generic
                    // substitutions, before deferring just the access choice.
                    if (matching_access_overloads(*reader, *id))
                        file.access_overloads.insert_or_assign(node.index, compilation_unit_result::access_overload{ *reader, *id });
                }
                return bind_selected_call(node, std::get<call_expression>(file.syntax.tree.mutable_node(node).value), primary, *id);
            }

            bound_expression bind_selected_call(node_id node, call_expression& call, symbol_id primary, symbol_id selected) {
                if (call.defaults_used) supply_defaults(call, primary, selected);
                const auto& function = std::get<function_symbol>(context[selected].value);
                const auto count = std::min(call.arguments.size(), function.parameters.size());
                const bool paired = file.access_overloads.contains(node.index);
                for (std::size_t i = 0; i < count; ++i) {
                    const auto index = machine_body ? context.function_syntax(selected).parameter_index(i) : i;
                    const auto& parameter = std::get<parameter_symbol>(context[function.parameters[index]].value);
                    if (is_fixed_array(parameter.type) && parameter.borrow == borrow_kind::none &&
                        context.function_syntax(selected).parameters[index].primary_field && !call.uses_default(i)) {
                        bind_array_field(call.arguments[i], parameter.type);
                        continue;
                    }
                    // Keep a register request symbolic until allocation.
                    if (machine_body && expression(call.arguments[i]).type == machine_operand &&
                        machine::lookup_register_array(context, machine_body->machine_target, context.function_syntax(selected).parameters[index].machine_type)) continue;
                    if (call.method && i == 0 && context.function_syntax(selected).has_receiver()) {
                        const auto arg = call.arguments.front();
                        if (context.function_syntax(selected).extension && !is_class_type(parameter.type) && !is_struct_type(parameter.type) && !is_array_type(parameter.type)) {
                            const auto& actual = expression(arg);
                            if (actual.type != parameter.type || actual.scalar != context[function.parameters[index]].scalar)
                                report(arg, language(msg::template_conflict, "this",
                                    type_name(actual.type, actual.scalar), type_name(parameter.type, context[function.parameters[index]].scalar)));
                            continue;
                        }
                        const auto cv = place(arg);
                        const bool object = is_class_type(parameter.type);
                        if ((!object && cv && (*cv & 2)) || !can_borrow(expression(arg).type, parameter.type, false)) {
                            report(arg, language(msg::invalid_borrow));
                            continue;
                        }
                        if (context.declarations.erased(parameter.type) && expression(arg).type != parameter.type)
                            erase(arg, parameter.type, true);
                        if (paired) continue;
                        const auto owner = inferred_access_owner(arg, selected);
                        // An immutable array binding still shares mutable elements.
                        // Only a view restricts write access to the elements.
                        const bool read_only = is_array_type(parameter.type) ? access_path(context, file, nodes, arg) == path_access::view
                                               : object ? access_path(context, file, nodes, arg) != path_access::writable
                                                        : cv && (*cv & 1) != 0;
                        file.receiver_calls.push_back({ selected, owner, call.name, read_only });
                        continue;
                    }
                    const auto* name = std::get_if<name_expression>(&syntax_at(call.arguments[i]).value);
                    if (name && name->declared_argument) {
                        if (parameter.borrow != borrow_kind::mut) {
                            report(call.arguments[i], msg::argument_writable);
                            continue;
                        }
                        // Only a reference-carrying adapter can forward an
                        // output through another call. A nested Boolean result
                        // could be discarded or inverted by the outer call.
                        const auto* site = destinations.destination(node);
                        if (site && std::holds_alternative<call_expression>(syntax_at(site->parent).value) &&
                            (!parameter.reference || !is_struct_type(function.return_type) ||
                             !std::ranges::contains(context.declarations.native_definition(function.return_type).access, field_access::mut_ref))) {
                            report(call.arguments[i], msg::argument_scope);
                            continue;
                        }
                        file.syntax.tree.mutable_node(call.arguments[i]).ref_prefix = parameter.reference;
                    }
                    if (context.function_syntax(selected).overloaded_operator == token_kind::bad_token && parameter.reference != syntax_at(call.arguments[i]).ref_prefix) {
                        report(call.arguments[i], language(parameter.reference ? msg::ref_argument : msg::ref_context));
                        const auto& argument = syntax_at(call.arguments[i]);
                        const bool direct = std::holds_alternative<name_expression>(argument.value) && !argument.move_prefix && !argument.unsafe_prefix &&
                            expression(call.arguments[i]).type == parameter.type && (!parameter.reference || accepts_borrow(call.arguments[i], parameter));
                        binding_diagnostic::reference_argument fix{parameter.reference};
                        if (parameter.reference && !context[function.parameters[index]].scalar)
                            fix.alternatives = binding_diagnostic::borrow_argument{call.arguments[i], parameter.type, parameter.borrow == borrow_kind::mut, true};
                        if (direct) file.binding_diagnostics.back().detail = fix;
                        else if (fix.alternatives) file.binding_diagnostics.back().detail = *fix.alternatives;
                        continue;
                    }
                    if ((parameter.reference || parameter.borrow == borrow_kind::mut) && bit_selection(call.arguments[i])) {
                        report(call.arguments[i], language(msg::bit_field_address));
                        continue;
                    }
                    if (parameter.borrow != borrow_kind::none) {
                        if (parameter.infers_access()) {
                            const auto source = inferred_access_owner(call.arguments[i], function.parameters[index]);
                            const auto output = name && name->declared_argument ? std::optional{ syntax_at(call.arguments[i]).span } : std::nullopt;
                            if (source || output) file.forwarded_calls.push_back({ function.parameters[index], source, output });
                        } else if (parameter.borrow == borrow_kind::mut && !(paired && i == 0)) require_write_access(call.arguments[i]);
                        const auto from = expression(call.arguments[i]).type;
                        if (parameter.reference && parameter.borrow == borrow_kind::mut)
                            mark_handle_replacement(call.arguments[i], from);
                        if (optional_view(expression(call.arguments[i]), parameter)) {
                            require_type(call.arguments[i], parameter.type, argument_position{ i + 1 - context.function_syntax(selected).has_receiver() }, context[function.parameters[index]].scalar);
                            continue;
                        }
                        if (parameter.borrow == borrow_kind::view && !parameter.reference && context.declarations.accepts_variant(parameter.type, from)) {
                            expression(call.arguments[i]).apply_conversion(implicit_conversion::variant_wrap, parameter.type);
                            continue;
                        }
                        if (!accepts_borrow(call.arguments[i], parameter)) {
                            report(call.arguments[i], language(msg::invalid_borrow));
                            if (!context[function.parameters[index]].scalar)
                                file.binding_diagnostics.back().detail = binding_diagnostic::borrow_argument{call.arguments[i], parameter.type, parameter.borrow == borrow_kind::mut, parameter.reference};
                        } else if (context.declarations.erased(parameter.type) && from != parameter.type)
                            erase(call.arguments[i], parameter.type, true);
                        continue;
                    }
                    require_type(call.arguments[i], parameter.type, argument_position{ i + 1 - context.function_syntax(selected).has_receiver() }, context[function.parameters[index]].scalar);
                }
                if (function.atomic_receiver && count == call.arguments.size() && count >= 2 && !call.uses_default(count - 1)) {
                    const auto operation = detail::operation(context, selected, "memory_operation");
                    if (operation == "atomic_load")
                        check_atomic_order(instruction_kind::atomic_load, call.arguments.back());
                    else if (operation == "atomic_store")
                        check_atomic_order(instruction_kind::atomic_store, call.arguments.back());
                    else if (operation == "atomic_compare_exchange" && count == 5)
                        check_atomic_order(instruction_kind::atomic_compare_exchange, call.arguments[3], call.arguments[4]);
                }
                bound_expression value{ function.return_type, prvalue };
                value.scalar = context[selected].scalar;
                value.noreturn = function.noreturn;
                value.reference_result = context.function_syntax(selected).result_reference != borrow_kind::none;
                if (value.reference_result) value.category = lvalue;
                return value;
            }

            std::optional<unsigned> bit_position(node_id node) {
                const auto& position = expression(node);
                if (position.type == error) return std::nullopt;
                if (!is_integer(position.type) || std::holds_alternative<std::monostate>(position.constant)) {
                    report(node, language(msg::constant_bit_position));
                    return std::nullopt;
                }
                // Every valid position fits in int. Keep out-of-range values
                // distinct from nonconstant positions for the interval diagnostic.
                const auto value = resize_integer(position.constant, integer);
                const auto* n = std::get_if<std::int32_t>(&value);
                return n && *n >= 0 ? static_cast<unsigned>(*n) : max_integer_width + 1;
            }

            bound_expression bind_interval(const unary_expression& unary, const bound_expression& operand) {
                const auto width = integer_width(operand.type);
                if (!width) {
                    report_invalid_operator(unary.operator_span, operand.type);
                    return {};
                }
                const auto begin = bit_position(unary.interval->begin);
                const auto end = bit_position(unary.interval->end);
                if (!begin || !end) return {};
                const auto limit = *end + unary.interval->inclusive;
                if (*begin >= limit || limit > width) {
                    file.binding_diagnostics.push_back({ unary.operator_span, language(msg::invalid_bit_interval, std::to_string(width)) });
                    return {};
                }
                const auto type = integer_type(limit - *begin, true);
                bound_operator op{ unary.operation, operand.type, type };
                op.bit_storage = operand.type;
                op.bit_offset = *begin;
                return { type, prvalue, fold_unary(op, operand.constant), op };
            }

            bound_expression bind_cast(node_id node, const unary_expression& unary, const bound_expression& operand) {
                const auto name = path_name(unary.operator_span.text(source));
                auto type = resolve_storage(name);
                if (type == error && context.declarations.is_data_enum(operand.type) && name.contains('.')) {
                    const auto member = case_type(operand.type, short_name(name));
                    if (member != error) {
                        const auto& record = context.declarations.native_definition(member);
                        const auto owner = std::string_view(name).substr(0, name.rfind('.'));
                        if (record.enum_owner == owner || record.enum_owner == qualify(file.scope.name, owner) ||
                            std::ranges::any_of(file.scope.imports, [&](const auto& ns) { return qualify(ns, owner) == record.enum_owner; })) type = member;
                    }
                }
                if (type == error) {
                    if (auto issue = invalid_numeric_width(unary.operator_span, language, name, bindings))
                        file.binding_diagnostics.push_back(std::move(*issue));
                    else {
                        file.binding_diagnostics.push_back({ unary.operator_span, language(msg::unknown_type, name) });
                        file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::type;
                    }
                    return {};
                }
                if (is_distinct_type(operand.type) && type == context.declarations.representation(operand.type) &&
                    unary.cast != cast_kind::checked && unary.cast != cast_kind::test && unary.cast != cast_kind::negated_test)
                    return { type, prvalue, operand.constant, bound_operator{ unary.operation, type, type } };
                const bool checked = unary.cast == cast_kind::checked;
                const bool test = unary.cast == cast_kind::test || unary.cast == cast_kind::negated_test;
                const auto result = test ? boolean : checked ? optional_of(type) : type;
                if (result == error) {
                    report(node, language(msg::invalid_cast, spelling(operand.type), name));
                    return {};
                }
                bound_operator op{ unary.operation, operand.type, result };
                op.checked = checked;
                if (operand.type == exception_type && test && is_enum_type(type)) {
                    op.exception_enum = type;
                    return { boolean, prvalue, {}, op };
                }
                const auto& types = context.declarations;
                if (!test && bitfloat_conversion(types, operand.type, type))
                    return convert_bitfloat(node, unary.operator_span, unary.operand, result, checked);
                if (!test && is_function_pointer(type) && (operand.type == type || callback_conversion(unary.operand, operand.type, type))) {
                    expression(unary.operand).type = op.operand_type = type;
                    return { result, prvalue, {}, op };
                }
                if (types.accepts_variant(operand.type, type) || types.accepts_variant(type, operand.type)) {
                    if (!test && !types.can_copy(types.is_data_enum(operand.type) ? type : operand.type)) {
                        report(node, language(msg::copy_unavailable, spelling(type)));
                        return {};
                    }
                    op.dynamic_target = type;
                    bound_expression value{ result, prvalue, {}, op };
                    value.throws_bad_cast = types.is_data_enum(operand.type) && !test && !checked;
                    if (value.throws_bad_cast) file.syntax.has_exception_syntax = true;
                    return value;
                }
                if (types.can_erase(type, operand.type) ||
                    (types.erased(type) && (types.erased(operand.type) || types.subtype(operand.type, type) || is_class_type(operand.type))) ||
                    (is_class_type(operand.type) && is_class_type(type) && (types.derives(type, operand.type) || types.derives(operand.type, type))) ||
                    (is_struct_type(operand.type) && !types.erased(operand.type) && is_struct_type(type) &&
                     (types.derives(type, operand.type) || (test && types.derives(operand.type, type))))) {
                    if (!test && (!types.can_copy(type) || (types.erased(type) && (!types.can_copy(operand.type) || types.contains_reference(operand.type))))) {
                        report(node, language(msg::object_copy));
                        return {};
                    }
                    op.dynamic_target = type;
                    bound_expression value{ result, prvalue, {}, op };
                    value.throws_bad_cast = !test && !checked;
                    if (value.throws_bad_cast) file.syntax.has_exception_syntax = true;
                    return value;
                }
                if (!test && result != error) {
                    if ((is_floating(type) || is_integer(type)) && (is_integer(operand.type) || is_floating(operand.type) ||
                        (operand.type == boolean && is_integer(type)))) {
                        return { result, prvalue, fold_unary(op, operand.constant), op };
                    }
                    if (is_pointer(type) && is_integer(operand.type)) fit_constant(expression(unary.operand), usize_type);
                    if ((is_pointer(type) && (operand.type == null_pointer || operand.type == usize_type ||
                         (is_pointer(operand.type) && !(qualifiers(operand.type) & ~qualifiers(type))))) ||
                        (type == usize_type && is_pointer(operand.type))) {
                        op.operand_type = operand.type;
                        return { result, prvalue, {}, op };
                    }
                    if (operand.type == null_pointer && is_optional(type)) {
                        auto empty = std::make_shared<array_value>();
                        if (checked) empty->elements.push_back(std::make_shared<array_value>());
                        return { result, prvalue, empty, op };
                    }
                }
                if (!test && result != error) {
                    bool ambiguous = false;
                    if (const auto id = user_conversion(unary.operand, type, true, ambiguous)) {
                        const auto selected = bind_selected_operator(node, unary.operator_span, { unary.operand }, *id, type);
                        if (!checked || selected.type == error) return selected;
                        std::get<call_expression>(file.syntax.tree.mutable_node(node).value).checked_conversion = true;
                        return optional_call_result(selected, result);
                    }
                    if (ambiguous) {
                        report(node, language(msg::conversion_ambiguous, spelling(operand.type), name));
                        return {};
                    }
                }
                file.binding_diagnostics.push_back({ unary.operator_span, language(msg::invalid_cast, spelling(operand.type), name) });
                if (type == boolean && is_integer(operand.type) && !operand.scalar && !test && !checked)
                    file.binding_diagnostics.back().detail = source_problem{source_problem::boolean_cast, node};
                return {};
            }

            bound_expression bind_unary_expression(node_id node, const unary_expression& unary) {
                const auto& operand = expression(unary.operand);
                if (operand.type == error) return {};
                if (unary.operation == token_kind::yield_pause || unary.operation == token_kind::yield_value) {
                    if (!caller || !context.function_syntax(*caller).yielding || machine_body) {
                        report(node, language(msg::yield_signature));
                        return {};
                    }
                    const auto handle = std::get<function_symbol>(context[*caller].value).return_type;
                    const auto element = context.declarations.generator_element(handle);
                    if ((element != error) != (unary.operation == token_kind::yield_value)) {
                        report(node, language(msg::yield_operand));
                        if (element != error || context.declarations.coroutine_result(handle) != error)
                            file.binding_diagnostics.back().detail = binding_diagnostic::yield_operand{node, handle};
                    } else if (element != error) require_type(unary.operand, element, msg::return_value);
                    return { void_type, prvalue };
                }
                if (unary.operation == token_kind::await_expression) {
                    const auto result = context.declarations.awaited_type(operand.type);
                    if (!caller || !context.function_syntax(*caller).asynchronous || result == error || machine_body) {
                        report(node, language(msg::async_await));
                        if (!machine_body && operand.type != error)
                            file.binding_diagnostics.back().detail = binding_diagnostic::await_operand{node};
                        return {};
                    }
                    file.syntax.has_exception_syntax = true;
                    return { result, prvalue };
                }

                if (unary.operation == token_kind::ampersand && operand.scalar) {
                    report(unary.operand, language(msg::scalar_usage));
                    return {};
                }
                if (unary.operation == token_kind::ampersand) {
                    if (bit_selection(unary.operand)) {
                        report(unary.operand, language(msg::bit_field_address));
                        return {};
                    }
                    const auto cv = place(unary.operand);
                    if (cv && !(*cv & 1)) {
                        require_write_access(unary.operand);
                        mark_handle_replacement(unary.operand, operand.type);
                    }
                    const auto ptr = cv ? pointer_to(operand.type, *cv) : error;
                    if (ptr == error) report(unary.operand, language(msg::storage_required));
                    return { ptr, prvalue, {}, bound_operator{ unary.operation, operand.type, ptr } };
                }
                if (unary.operation == token_kind::star && is_pointer(operand.type) && pointee(operand.type) != void_type) {
                    const auto target = pointee(operand.type);
                    if (!require_complete(node, target)) return {};
                    return { target, lvalue, {}, bound_operator{ unary.operation, operand.type, target } };
                }
                if (unary.interval) return bind_interval(unary, operand);
                if (unary.case_projection && unary.operation == token_kind::unwrap) {
                    // The successful arm already tested this saved optional.
                    if (is_optional(operand.type)) return unwrap(operand, false);
                    if (operand.type != error) report_invalid_operator(unary.operator_span, operand.type);
                    return {};
                }
                if (unary.case_projection) {
                    const auto type = case_type(operand.type, unary.operator_span.text(source));
                    if (type == error) return {};
                    if (type == operand.type) return { type, lvalue, {}, bound_operator{ token_kind::plus, type, type } };
                    bound_operator projection{ token_kind::dot, operand.type, type };
                    projection.field_index = context.declarations.native_definition(type).variant_index;
                    return { type, lvalue, {}, projection };
                }
                if (unary.named_binding || unary.binding_arity) {
                    if (operand.type == error) return {};
                    if (!is_struct_type(operand.type) || context.declarations.native_definition(operand.type).is_union) {
                        if (!unary.binding_index) report(node, language(msg::match_field_subject));
                        return {};
                    }
                    if (unary.named_binding) return bind_member(node, operand, unary.operator_span);
                    const auto& record = context.declarations.native_definition(operand.type);
                    if (unary.binding_arity != record.fields.size()) {
                        if (!unary.binding_index)
                            report(node, language(msg::binding_arity, std::to_string(record.fields.size()), std::to_string(unary.binding_arity)));
                        return {};
                    }
                    const auto index = unary.binding_index;
                    if (record.cpp_object && record.file_index != file.scope.file_index) {
                        report(node, language(msg::unknown_member, record.name, record.fields[index].first));
                        return {};
                    }
                    if (!check_field_access(record, index, unary.operator_span, operand.type)) return {};
                    bound_operator projection{ token_kind::dot, operand.type, record.fields[index].second };
                    projection.field_index = index;
                    return { projection.result_type, operand.category, fold_unary(projection, operand.constant), projection };
                }
                if (unary.payload_index) {
                    if (!context.declarations.is_variant(operand.type)) return {};
                    const auto& record = context.declarations.native_definition(operand.type);
                    if (*unary.payload_index >= record.fields.size()) return {};
                    bound_operator projection{ token_kind::dot, operand.type, record.fields[*unary.payload_index].second };
                    projection.field_index = *unary.payload_index;
                    return { projection.result_type, lvalue, {}, projection };
                }
                if (unary.operation == token_kind::dot) {
                    const bool temporary = is_struct_type(operand.type) && !place(unary.operand);
                    auto member = bind_member(node, operand, unary.operator_span);
                    if (temporary) member.category = prvalue;
                    return member;
                }
                if (unary.operation == token_kind::open_parenthesis) return bind_cast(node, unary, operand);
                if (unary.operation == token_kind::safe_chain) {
                    if (operand.type == void_type || is_optional(operand.type)) return { operand.type };
                    const auto result = optional_of(operand.type);
                    if (result == error) report(node, language(msg::optional_value));
                    return { result };
                }
                if (nullable_pointer(operand.type) && (unary.operation == token_kind::safe_unwrap || unary.operation == token_kind::unwrap)) {
                    bound_expression result{ operand.type, prvalue, {}, bound_operator{ unary.operation, operand.type, operand.type } };
                    result.throws_empty = unary.operation == token_kind::unwrap && needs_fallback(operand.constant) != false;
                    if (result.throws_empty) file.syntax.has_exception_syntax = true;
                    return result;
                }
                if (unary.operation == token_kind::safe_unwrap && is_optional(operand.type))
                    return { element_type(operand.type), operand.category, {}, bound_operator{ unary.operation, operand.type, element_type(operand.type) } };
                if (unary.operation == token_kind::unwrap && is_optional(operand.type)) return unwrap(operand, true);

                const auto operation = bind_unary(unary.operation, operand.type);
                if (!operation) {
                    report_invalid_operator(unary.operator_span, operand.type);
                    if (unary.operation == token_kind::unwrap || unary.operation == token_kind::safe_unwrap)
                        file.binding_diagnostics.back().detail = source_problem{source_problem::redundant_unwrap, node};
                    else if (unary.operation == token_kind::bang && is_integer(operand.type) && !operand.scalar)
                        file.binding_diagnostics.back().detail = source_problem{source_problem::integer_negation, node};
                    else if (unary.operation == token_kind::tilde && operand.type == boolean)
                        file.binding_diagnostics.back().detail = source_problem{source_problem::boolean_complement, node};
                    return {};
                }
                constant_value constant = fold_unary(*operation, operand.constant);
                if (unary.operation == token_kind::minus && operand.type == integer) {
                    const auto* literal = std::get_if<literal_expression>(&nodes[unary.operand.index].value);
                    if (literal && std::holds_alternative<std::uint64_t>(literal->value) && std::get<std::uint64_t>(literal->value) == minimum_magnitude) {
                        constant = std::numeric_limits<std::int32_t>::min();
                    }
                }
                return { operation->result_type, prvalue, std::move(constant), operation };
            }

            bound_expression bind_binary_expression(const binary_expression& binary) {
                auto& left = expression(binary.left);
                auto& right = expression(binary.right);
                if (left.type == error || right.type == error) return {};
                if ((binary.operation == token_kind::double_equals || binary.operation == token_kind::bang_equals) &&
                    (left.type == exception_type || right.type == exception_type)) {
                    const auto other = left.type == exception_type ? right.type : left.type;
                    if (other == exception_type || is_enum_type(other)) {
                        bound_operator op{ binary.operation, exception_type, boolean };
                        op.exception_enum = other;
                        op.enum_on_left = is_enum_type(left.type);
                        return { boolean, prvalue, {}, op };
                    }
                }
                if ((binary.operation == token_kind::double_equals || binary.operation == token_kind::bang_equals) &&
                    ((is_struct_type(left.type) && context.declarations.callable_type(left.type) != error) ||
                     (is_struct_type(right.type) && context.declarations.callable_type(right.type) != error))) {
                    file.binding_diagnostics.push_back({ binary.operator_span, language(msg::lambda_compare) });
                    return {};
                }
                if ((context.declarations.is_data_enum(left.type) || context.declarations.is_variant(left.type)) &&
                    (binary.operation == token_kind::double_equals || binary.operation == token_kind::bang_equals)) {
                    if (!binary.match_label) {
                        file.binding_diagnostics.push_back({ binary.operator_span, language(msg::variant_comparison) });
                        return {};
                    }
                    if (right.type != left.type && !context.declarations.accepts_variant(left.type, right.type)) {
                        report(binary.right, language(msg::variant_pattern));
                        return {};
                    }
                    if (!right.variant_index || std::holds_alternative<call_expression>(nodes[binary.right.index].value)) {
                        report(binary.right, language(msg::variant_pattern));
                        return {};
                    }
                    bound_operator test{ binary.operation, left.type, boolean };
                    test.variant_test = true;
                    test.field_index = *right.variant_index;
                    if (context.declarations.is_variant(left.type)) return { boolean, prvalue, true, test };
                    return { boolean, prvalue, {}, test };
                }

                if ((binary.operation == token_kind::double_equals || binary.operation == token_kind::bang_equals) &&
                    ((is_optional(left.type) && right.type == null_pointer) || (is_optional(right.type) && left.type == null_pointer))) {
                    const auto& item = is_optional(left.type) ? left : right;
                    bound_expression value{ boolean, prvalue, {}, bound_operator{ binary.operation, item.type, boolean } };
                    value.operation->presence_test = true;
                    if (const auto* known = std::get_if<constant_array>(&item.constant))
                        value.constant = (*known)->elements.empty() == (binary.operation == token_kind::double_equals);
                    return value;
                }
                if ((binary.operation == token_kind::double_equals || binary.operation == token_kind::bang_equals) &&
                    (is_optional(left.type) || is_optional(right.type))) {
                    // A plain operand supplies a present value, including zero.
                    // Pick the outer layer when comparing T?? with a typed T?.
                    const auto type = is_optional(left.type) && (!is_optional(right.type) || element_type(right.type) != left.type)
                        ? left.type : right.type;
                    const auto payload = element_type(type);
                    const auto base = optional_base(type);
                    if (left.type != type) fit_constant(left, payload);
                    if (right.type != type) fit_constant(right, payload);
                    if ((left.type == type || left.type == payload) && (right.type == type || right.type == payload) &&
                        !context.declarations.is_data_enum(base) && !context.declarations.is_variant(base) &&
                        bind_binary(token_kind::double_equals, base, base)) {
                        if (left.type != type) left.apply_conversion(implicit_conversion::optional_wrap, type);
                        if (right.type != type) right.apply_conversion(implicit_conversion::optional_wrap, type);
                        auto value = fold_binary(binary.operation, left.converted_constant(), right.converted_constant(), remaining_concat_bytes);
                        return { boolean, prvalue, std::move(value), bound_operator{ binary.operation, type, boolean } };
                    }
                }
                if ((binary.operation == token_kind::double_ampersand || binary.operation == token_kind::double_pipe) &&
                    (left.noreturn || right.noreturn)) {
                    if (!require_type(binary.left, boolean, msg::left_operand) || !require_type(binary.right, boolean, msg::right_operand)) return {};
                    const auto* condition = std::get_if<bool>(&left.constant);
                    const bool short_circuit = condition && *condition == (binary.operation == token_kind::double_pipe);
                    bound_expression result{ boolean, prvalue, {}, bound_operator{ binary.operation, boolean, boolean } };
                    if (short_circuit) result.constant = *condition;
                    result.noreturn = left.noreturn || (condition && !short_circuit && right.noreturn);
                    return result;
                }
                if (const auto type = fallback_type(left.type); binary.operation == token_kind::coalesce && type != error) {
                    // Choosing between two optionals preserves the selected value's
                    // tag. In particular a present null pointer stays present.
                    if (is_optional(left.type) && (right.type == left.type ||
                        (right.type == null_pointer && !conversion_to(null_pointer, type))) && !right.noreturn) {
                        require_type(binary.right, left.type, msg::right_operand);
                        constant_value value;
                        if (const auto take = needs_fallback(left.constant))
                            value = *take ? right.converted_constant() : left.constant;
                        return { left.type, prvalue, value, bound_operator{ binary.operation, left.type, left.type } };
                    }
                    require_type(binary.right, type, msg::right_operand);
                    return { type, prvalue, fold_binary(binary.operation, left.constant, right.converted_constant(), remaining_concat_bytes),
                             bound_operator{ binary.operation, left.type, type } };
                }
                if (is_distinct_type(left.type) || is_distinct_type(right.type)) {
                    if (left.type != right.type || (binary.operation != token_kind::double_equals && binary.operation != token_kind::bang_equals)) {
                        file.binding_diagnostics.push_back({ binary.operator_span, language(msg::binary_operator, binary.operator_text(source),
                            type_name(left.type, left.scalar), type_name(right.type, right.scalar)) });
                        file.binding_diagnostics.back().detail = binding_diagnostic::invalid_operator{left.type, right.type};
                        return {};
                    }
                    return { boolean, prvalue, fold_binary(binary.operation, left.constant, right.constant, remaining_concat_bytes),
                             bound_operator{ binary.operation, context.declarations.representation(left.type), boolean } };
                }
                if (!is_shift(binary.operation)) fit_integer_operands(left, right);
                if (binary.field_placement && is_unsigned_integer(left.type) && integer_width(left.type) < 32) {
                    require_type(binary.left, integer_type(32, true), msg::left_operand);
                }
                const auto operation = numeric_operation(binary.operation, left, right);
                if (!operation) {
                    file.binding_diagnostics.push_back({ binary.operator_span, language(msg::binary_operator, binary.operator_text(source),
                        spelling(left.type), spelling(right.type)) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::invalid_operator{left.type, right.type};
                    if ((binary.operation == token_kind::double_ampersand || binary.operation == token_kind::double_pipe) &&
                        !left.scalar && !right.scalar && (left.type == boolean || is_integer(left.type)) &&
                        (right.type == boolean || is_integer(right.type)))
                        file.binding_diagnostics.back().detail = binding_diagnostic::logical_operands{binary.left, binary.right};
                    return {};
                }
                if (native_memory(operation->operand_type)) {
                    if (is_pointer(operation->operand_type) && (binary.operation == token_kind::plus || binary.operation == token_kind::minus) &&
                        !require_complete(is_pointer(left.type) ? binary.left : binary.right, pointee(operation->operand_type))) return {};
                    bound_expression result{ operation->result_type, prvalue, {}, operation };
                    if (binary.operation != token_kind::double_equals && binary.operation != token_kind::bang_equals)
                        return result;
                    auto address = [](const bound_expression& value) -> std::optional<static_address> {
                        if (value.type == null_pointer) return static_address{};
                        if (const auto* pointer = std::get_if<static_address>(&value.constant)) return *pointer;
                        return {};
                    };
                    const auto a = address(left);
                    const auto b = address(right);
                    if (a && b) result.constant = (*a == *b) == (binary.operation == token_kind::double_equals);
                    return result;
                }
                require_type(binary.left, operation->operand_type, msg::left_operand);
                if (!is_shift(binary.operation)) require_type(binary.right, operation->operand_type, msg::right_operand);
                auto constant = fold_binary(binary.operation, left.converted_constant(), right.converted_constant(),
                                            remaining_concat_bytes);
                return { operation->result_type, prvalue, std::move(constant), operation };
            }

            static std::vector<node_id> index_arguments(const subscript_expression& item) {
                std::vector<node_id> args{ item.array, item.index };
                args.insert(args.end(), item.additional.begin(), item.additional.end());
                return args;
            }

            // A setter receives the value last, but a simple write evaluates
            // it first. A compound write prepares only the source operand
            // before evaluating the shared getter and setter arguments.
            void order_write(node_id node, const assignment_expression& update) {
                auto& call = std::get<call_expression>(file.syntax.tree.mutable_node(node).value);
                call.conditional_write = update.conditional_write;
                if (call.conditional_write || call.read_modify_write || call.arguments.size() < 2) return;
                call.evaluation_order.clear();
                call.evaluation_order.push_back(call.arguments.size() - 1);
                for (std::size_t i = 0; i + 1 < call.arguments.size(); ++i) call.evaluation_order.push_back(i);
            }

            bound_expression bind_property_update(node_id node, assignment_expression update, property_target property) {
                auto value = update.value;
                if (update.operation != token_kind::equals) {
                    if (!update.compound_call || expression(update.target).type == error) return {};
                    value = *update.compound_call;
                    const auto op = compound_operation(update.operation);
                    const binary_expression binary{ update.target, op, update.value, update.operator_span };
                    auto result = bind_operator_call(value, op, update.operator_span, { update.target, update.value });
                    if (!result) {
                        replace_operator(value, binary);
                        result = bind_binary_expression(binary);
                    }
                    file.expressions[value.index] = *result;
                    if (result->type == error) return {};
                }
                call_expression setter{ property.name, { property.receiver, value } };
                setter.method = true;
                setter.protocol_member = "$set";
                if (update.compound_call) {
                    setter.read_modify_write = update.target;
                    setter.postfix = update.postfix;
                }
                replace_operator(node, std::move(setter));
                auto result = bind_call(node, std::get<call_expression>(syntax_at(node).value), {});
                if (result.type != error) order_write(node, update);
                if (update.increment && result.type != error) return { expression(value).type, prvalue };
                return result;
            }

            std::optional<bound_expression> bind_index_update(node_id node, assignment_expression update, const subscript_expression& item) {
                using enum token_kind;
                const auto target = update.target;
                const auto setter = [&](node_id value) -> std::optional<bound_expression> {
                    auto args = index_arguments(item);
                    args.push_back(value);
                    return bind_operator_call(node, index_set, item.site, std::move(args));
                };
                if (update.operation == equals) {
                    // A write-only index need not provide a getter.
                    if (auto result = setter(update.value)) {
                        if (result->type != error) order_write(node, update);
                        return result;
                    }
                    if (expression(target).type == void_type) {
                        auto getter = bind_operator_call(target, index_get, item.site, index_arguments(item));
                        if (!getter) {
                            if (!item.additional.empty()) {
                                report(target, language(msg::index_not_writable));
                                return bound_expression{};
                            }
                            file.expressions[target.index] = bind_subscript(item);
                            return {};
                        }
                        file.expressions[target.index] = *getter;
                    }
                } else if (update.compound_call && context.declarations.overloaded_operators.contains(index_set)) {
                    const auto op = compound_operation(update.operation);
                    const auto calculation = *update.compound_call;
                    const binary_expression binary{ target, op, update.value, update.operator_span };
                    auto result = bind_operator_call(calculation, op, update.operator_span, { target, update.value });
                    if (!result) {
                        replace_operator(calculation, binary);
                        result = bind_binary_expression(binary);
                    }
                    file.expressions[calculation.index] = *result;
                    if (result->type == error) return bound_expression{};
                    if (auto selected = setter(calculation)) {
                        if (selected->type == error) return selected;
                        auto& call = std::get<call_expression>(file.syntax.tree.mutable_node(node).value);
                        call.read_modify_write = target;
                        call.postfix = update.postfix;
                        order_write(node, update);
                        if (update.increment) return bound_expression{ result->type, prvalue };
                        return selected;
                    }
                }
                if (!expression(target).reference_result || context.function_syntax(*file.symbol_for(target)).result_reference != borrow_kind::mut) {
                    report(target, language(msg::index_not_writable));
                    return bound_expression{};
                }
                return {};
            }

            bound_expression bind_assignment(node_id node, assignment_expression assignment) {
                auto target_node = assignment.target;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[target_node.index].value))
                    target_node = group->expression;
                if (std::holds_alternative<name_expression>(nodes[target_node.index].value)) {
                    if (const auto binding = file.binding_for(target_node)) {
                        const auto* variable = std::get_if<variable_symbol>(&context[*binding].value);
                        if (variable && variable->alias() &&
                            !std::get<variable_declaration>(nodes[variable->declaration.index].value).explicit_alias) {
                            report(target_node, language(msg::readonly_variable, nodes[target_node.index].span.text(source)));
                            return {};
                        }
                    }
                }
                require_write_access(assignment.target);
                const auto id = file.symbol_for(assignment.target);
                const auto& syntax = nodes[assignment.target.index].value;
                const auto& field = expression(assignment.target).operation;
                const bool initializing = in_constructor && field && !field->mapped_access && field->operation == token_kind::dot && id &&
                    context[*id].name == "this" && assignment.operation == token_kind::equals;
                if (field && field->bit_projection()) {
                    const auto cv = storage_qualifiers(context, file, nodes, assignment.target, true);
                    if (!cv || (*cv & 1)) {
                        report(assignment.target, language(msg::readonly_variable, nodes[assignment.target.index].span.text(source)));
                        return {};
                    }
                } else if (initializing) {
                    // Definite initialization checks each incoming path after CFG lowering.
                    if (is_fixed_array(field->result_type) && !std::holds_alternative<array_expression>(syntax_at(assignment.value).value)) {
                        const auto source_id = file.symbol_for(assignment.value);
                        const auto* parameter = source_id ? std::get_if<parameter_symbol>(&context[*source_id].value) : nullptr;
                        if (!parameter || parameter->borrow != borrow_kind::none) {
                            report(assignment.value, language(msg::fixed_value));
                            return {};
                        }
                    }
                } else if (!machine_body && std::holds_alternative<qualified_name_expression>(syntax) &&
                    field && is_class_type(field->operand_type)) {
                    if (!id || place(assignment.target).value_or(1) != 0) {
                        report(assignment.target, language(msg::class_field));
                        return {};
                    }
                } else if (machine_body && std::holds_alternative<qualified_name_expression>(syntax)) {
                    const auto& access = expression(assignment.target);
                    if (access.type == error) return {};
                    if (!id || !access.operation || !is_machine_record(access.operation->operand_type)) {
                        report(assignment.target, language(msg::machine_record_path));
                        return {};
                    }
                    const auto& record = context.record(access.operation->operand_type);
                    const auto& field = record.syntax.fields.at(access.operation->field_index);
                    if (field.read_only) {
                        report(assignment.target, language(msg::machine_record_readonly, field.id.text));
                        return {};
                    }
                    const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                    if (!variable || variable->read_only) {
                        report(assignment.target, language(msg::machine_record_path));
                        return {};
                    }
                    if (access.type == register_value && assignment.operation == token_kind::equals) {
                        if (!require_record_register(field, assignment.value)) return {};
                        return { register_value, lvalue };
                    }
                } else {
                    const auto cv = place(assignment.target);
                    if (!cv || (*cv & 1) || is_fixed_array(expression(assignment.target).type)) {
                        report(assignment.target, language(msg::readonly_variable, nodes[assignment.target.index].span.text(source)));
                        if (id && id->file_index == file.scope.file_index && std::holds_alternative<name_expression>(syntax) &&
                            !is_fixed_array(expression(assignment.target).type)) {
                            const auto* local = std::get_if<variable_symbol>(&context[*id].value);
                            if (local && local->read_only && !local->alias() && file.binding_for(assignment.target) == id)
                                file.binding_diagnostics.back().detail = binding_diagnostic::readonly_assignment{local->declaration};
                        }
                        return {};
                    }
                }

                const auto destination = expression(assignment.target).type;
                mark_handle_replacement(target_node, destination);
                const auto source_type = expression(assignment.value).type;
                if (destination == error || source_type == error) return {};

                if (assignment.operation == token_kind::equals) {
                    const auto scalar = expression(assignment.target).scalar;
                    if (!require_type(assignment.value, destination, msg::assignment, scalar)) return {};
                    bound_expression result{ destination, field && field->bit_projection() ? prvalue : lvalue };
                    result.scalar = scalar;
                    return result;
                }
                if (assignment.increment) {
                    const auto op = assignment.operation == token_kind::plus_equals ? token_kind::increment_operator : token_kind::decrement_operator;
                    if (auto result = bind_operator_call(node, op, assignment.operator_span, { assignment.target })) {
                        if (result->type == error || destinations.discarded_expressions.contains(node.index)) return *result;
                        if (!context.declarations.can_copy(destination)) {
                            report(node, language(msg::copy_unavailable, spelling(destination)));
                            return {};
                        }
                        auto& call = std::get<call_expression>(file.syntax.tree.mutable_node(node).value);
                        call.increment_result = true;
                        call.postfix = assignment.postfix;
                        return { destination, prvalue };
                    }
                    if (is_native_type(destination)) {
                        report_invalid_operator(assignment.operator_span, destination);
                        return {};
                    }
                } else if (auto result = bind_operator_call(node, assignment.operation, assignment.operator_span, { assignment.target, assignment.value })) {
                    if (result->type != error) order_write(node, assignment);
                    return *result;
                }
                const auto binary = compound_operation(assignment.operation);
                if (assignment.compound_call) {
                    const auto call = *assignment.compound_call;
                    if (auto result = bind_operator_call(call, binary, assignment.operator_span, { assignment.target, assignment.value })) {
                        file.expressions[call.index] = *result;
                        if (result->type == error) return {};
                        const auto scalar = expression(assignment.target).scalar;
                        if (result->type != destination || result->scalar != scalar) {
                            report_invalid_operator(assignment.operator_span, destination, source_type);
                            return {};
                        }
                        auto update = assignment;
                        update.value = call;
                        update.operation = token_kind::equals;
                        replace_operator(node, std::move(update));
                        bound_expression value{ destination, lvalue };
                        value.scalar = scalar;
                        return value;
                    }
                }
                if (destination == integer_type(1) && id && context[*id].is_implicit_local()) {
                    // A signed one-bit range can only advance from -1 to 0.
                    // Its unit bit pattern is not a positive signed literal.
                    auto& step = expression(assignment.value);
                    step.constant = fold_integer_cast(step.constant, destination, 0);
                    step.type = destination;
                }
                if (!is_shift(binary)) fit_constant(expression(assignment.value), destination);
                const auto operation = numeric_operation(binary, bound_expression{ destination }, expression(assignment.value));
                if (!operation || operation->result_type != destination) {
                    report_invalid_operator(assignment.operator_span, destination, source_type);
                    return {};
                }
                if (is_pointer(destination) && !require_complete(assignment.target, pointee(destination))) return {};
                if (!is_shift(binary) && !is_pointer(destination)) require_type(assignment.value, operation->operand_type, msg::right_operand);
                return { destination, assignment.increment || (field && field->bit_projection()) ? prvalue : lvalue, {}, operation };
            }
        };
    } // namespace

    bound_expression known_input(const file_semantics& owner, std::span<const syntax_node> nodes, node_id id) {
        const auto& file = owner.file;
        if (const auto* value = file.expression_for(id)) return *value;
        while (id.index < nodes.size()) {
            const auto& syntax = nodes[id.index].value;
            if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                id = group->expression;
                continue;
            }
            if (const auto* literal = std::get_if<literal_expression>(&syntax)) return literal_value(nodes, owner.source, id, *literal);
            const auto symbol = file.symbol_for(id);
            if (!symbol) return {};
            const auto& binding = owner.context[*symbol];
            bound_expression result;
            if (std::holds_alternative<name_expression>(syntax)) {
                if (const auto* param = std::get_if<parameter_symbol>(&binding.value)) result.type = param->type;
                if (const auto* var = std::get_if<variable_symbol>(&binding.value)) result.type = var->type.value_or(type_symbol::error);
            } else if (std::holds_alternative<call_expression>(syntax) && std::holds_alternative<function_symbol>(binding.value) &&
                       owner.context.function_overloads(*symbol).empty() && function_syntax_at(owner.context, file, nodes, *symbol).patterns.empty()) {
                result.type = std::get<function_symbol>(binding.value).return_type;
            }
            result.scalar = binding.scalar;
            return result;
        }
        return {};
    }

    std::optional<std::size_t> select_input_signature(const file_semantics& owner, call_expression call, std::span<const bound_expression> inputs, std::span<const signature_input> candidates) {
        compilation_unit_result scratch{};
        scratch.scope = owner.file.scope;
        scratch.syntax.language = owner.file.syntax.language;
        for (auto& argument : call.arguments) {
            const auto& input = owner.file.syntax.tree[argument];
            scratch.syntax.tree.nodes.push_back({ input.span, name_expression{} });
            scratch.syntax.tree.nodes.back().ref_prefix = input.ref_prefix;
            argument = node_id{ scratch.expressions.size() };
            scratch.expressions.emplace_back(inputs[argument.index]);
        }
        file_semantics trial{ owner.context, scratch, owner.source };
        trial.mode = file_semantics::binding_mode::requirement;
        return semantic_binder(trial, scratch.syntax.tree.nodes, nullptr).select_input_signature(call, candidates);
    }

    bound_expression file_semantics::common_return_type(std::span<const bound_expression> values) const {
        // The join can convert literals and diagnose incompatible arms. Keep
        // both effects local until the full body is checked.
        compilation_unit_result scratch{};
        scratch.syntax.language = file.syntax.language;
        scratch.syntax.tree.nodes.resize(values.size());
        for (const auto& value : values) scratch.expressions.emplace_back(value);
        file_semantics trial{ context, scratch, source };
        trial.templates = templates;
        return semantic_binder(trial, scratch.syntax.tree.nodes, nullptr).common_return_type();
    }

    type_symbol file_semantics::bind_initializer(std::optional<type_symbol> owner, const substitutions& values) {
        auto& nodes = file.syntax.tree.nodes;
        file.expressions.resize(nodes.size());
        auto scope = values;
        return semantic_binder(*this, nodes, &scope).bind_initializer(owner, scope);
    }

    void file_semantics::bind_defaults(symbol_id function) {
        auto& nodes = file.syntax.tree.nodes;
        if (file.expressions.size() < nodes.size()) file.expressions.resize(nodes.size());
        semantic_binder(*this, nodes, nullptr).bind_defaults(function);
    }

    bool file_semantics::try_bind_integer_constant(std::span<const syntax_node> nodes, member_range member) {
        const auto count = member.root.index - member.first;
        return (count == 1 || count == 2) && layout_type_ranges.empty() && bind_integer_constant(file, nodes, member);
    }

    void file_semantics::bind(std::span<const syntax_node> nodes, member_range member, const substitutions* bindings,
                              std::optional<node_id> through) {
        if (!bindings && !through && try_bind_integer_constant(nodes, member)) return;
        if (file.expressions.size() < nodes.size()) file.expressions.resize(nodes.size());
        semantic_binder(*this, nodes, bindings).bind(member, through.value_or(member.root));
    }
} // namespace mamba::detail
