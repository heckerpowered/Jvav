#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/access.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>
#include <code_analysis/instance_limits.h>
#include "pattern_names.h"
#include "type_constraints.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <boost/charconv/from_chars.hpp>
#include <cmath>
#include <cctype>
#include <initializer_list>
#include <set>
#include <tuple>
#include <utility>

namespace mamba {
    namespace {
        bool equal_constants(const constant_value& a, const constant_value& b) {
            if (a.index() != b.index()) return false;
            if (auto number = std::get_if<float>(&a))
                return std::bit_cast<std::uint32_t>(*number) == std::bit_cast<std::uint32_t>(std::get<float>(b));
            if (auto number = std::get_if<double>(&a))
                return std::bit_cast<std::uint64_t>(*number) == std::bit_cast<std::uint64_t>(std::get<double>(b));
            if (auto text = std::get_if<constant_string>(&a)) return **text == *std::get<constant_string>(b);
            if (auto fields = std::get_if<constant_array>(&a))
                return std::ranges::equal((*fields)->elements, std::get<constant_array>(b)->elements, equal_constants);
            return a == b;
        }

        template<class Float>
        std::string format_floating(Float value) {
            char buffer[64];
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
            std::string text(buffer, result.ptr);
            if (std::isfinite(value) && text.find_first_of(".eE") == text.npos) text += ".0";
            return text;
        }
    }

    std::string floating_literal(float value) { return format_floating(value) + "f"; }
    std::string floating_literal(double value) { return format_floating(value); }

    bool template_argument::operator==(const template_argument& other) const {
        return type == other.type && scalar == other.scalar && read_only == other.read_only &&
               record_template == other.record_template && equal_constants(value, other.value);
    }
}

namespace mamba::detail {
    using enum type_symbol;

    const function_type_syntax* type_deduction::function_pattern(std::string_view spelling) const {
        if (!function_type_spelling(spelling)) return nullptr;
        for (const auto& pattern : tree.function_types) {
            const auto written = path_name(pattern.span.text(source));
            if (written == spelling || (spelling.starts_with('(') && spelling.ends_with(')') && spelling.substr(1, spelling.size() - 2) == written))
                return &pattern;
        }
        return nullptr;
    }

    namespace {
        // Quoted commas and the parameters of nested types stay together.
        std::string_view next_argument(std::string_view& list) {
            std::size_t end = 0, depth = 0;
            bool quoted = false, raw = false;
            for (; end < list.size(); ++end) {
                const char c = list[end];
                if (quoted && !raw && c == '\\' && end + 1 < list.size()) { ++end; continue; }
                if (c == '"') {
                    if (!quoted) raw = end && list[end - 1] == 'r';
                    quoted = !quoted;
                }
                if (quoted) continue;
                if (c == ',' && !depth) break;
                if (c == '<' || c == '(') ++depth;
                if ((c == '>' && (!end || list[end - 1] != '-')) || c == ')') {
                    if (!depth) return {};
                    --depth;
                }
            }
            if (!end || depth || quoted || end + 1 == list.size()) return {};
            const auto part = list.substr(0, end);
            list.remove_prefix(end + (end < list.size()));
            return part;
        }
    }

    // Deduction follows the parsed signature, including the result of a
    // higher-order function. Repeated occurrences must agree.
    std::optional<type_symbol> type_deduction::component(std::string_view name, type_symbol actual, std::string_view parameter) const {
        if ((pointer_spelling(name) || (name.contains('<') && name.ends_with('>'))) && !function_type_spelling(name)) {
            const auto result = argument(name, {actual, {}, {}}, parameter);
            if (!result || !std::holds_alternative<std::monostate>(result->value)) return {};
            return result->type;
        }
        if (const auto* fn = function_pattern(name)) {
            const auto callable = context.declarations.callable_type(actual);
            if (callable == error) return {};
            const auto& signature = context.declarations.signature(callable);
            if (signature.receiver != fn->receiver || signature.parameters.size() != fn->parameters.size()) return {};
            auto result = component(path_name(fn->result.text(source)), signature.result, parameter);
            for (std::size_t i = 0; i < fn->parameters.size(); ++i) {
                const auto part = component(path_name(fn->parameters[i].text(source)), signature.parameters[i], parameter);
                if (!part) continue;
                if (result && result != part) return error;
                result = part;
            }
            return result;
        }
        if (name == parameter) return actual;
        if (name.ends_with('?') && is_optional(actual))
            return component(name.substr(0, name.size() - 1), element_type(actual), parameter);
        if (name.ends_with("[]") && is_array_type(actual))
            return component(name.substr(0, name.size() - 2), element_type(actual), parameter);
        return {};
    }

    std::optional<template_argument> type_deduction::argument(std::string_view name, const template_argument& actual, std::string_view parameter) const {
        if (name == parameter) return actual;
        if (!std::holds_alternative<std::monostate>(actual.value)) return {};
        if (name.ends_with('?') && is_optional(actual.type))
            return argument(name.substr(0, name.size() - 1), {element_type(actual.type), {}, {}}, parameter);
        if (name.ends_with("[]") && is_array_type(actual.type))
            return argument(name.substr(0, name.size() - 2), {element_type(actual.type), {}, {}}, parameter);
        if (pointer_spelling(name) && !function_type_spelling(name)) {
            // Match the pointee pattern first (including port<T> in port<T>*).
            // Rebuild the written pointer to check qualifiers at every depth.
            const auto first = name.find('*', name.rfind('>') + 1);
            if (first == name.npos) return {};
            auto base = actual.type;
            for (const auto ch : name.substr(first)) {
                if (ch == '*') base = is_pointer(base) ? pointee(base) : error;
            }
            auto pointee_name = name.substr(0, first);
            while ((pointee_name.ends_with('?') && is_optional(base)) || (pointee_name.ends_with("[]") && is_array_type(base))) {
                pointee_name.remove_suffix(is_optional(base) ? 1 : 2);
                base = element_type(base);
            }
            std::optional<template_argument> inferred;
            const auto expected = storage_type(name, [&](std::string_view part) {
                inferred = argument(part, {base, {}, {}}, parameter);
                return inferred ? base : error;
            });
            if (!inferred) return {};
            if (expected == error || !conversion_to(actual.type, expected)) return template_argument{error, {}, {}};
            return inferred;
        }
        const auto open = name.find('<');
        if (open == name.npos || !name.ends_with('>')) {
            const auto result = component(name, actual.type, parameter);
            if (!result) return {};
            return template_argument{*result, actual.scalar, {}};
        }
        const auto written = name.substr(0, open);
        auto list = name.substr(open + 1, name.size() - open - 2);
        std::optional<template_argument> result;
        if (written == "bitfloat$") {
            const auto format = context.declarations.floating_format(actual.type);
            if (!format) return {};
            for (const auto dimension : {format->width, format->exponent}) {
                if (list.empty()) break;
                if (next_argument(list) != parameter) continue;
                if (result && std::get<std::int32_t>(result->value) != dimension)
                    return template_argument{error, {}, {}};
                result = template_argument{integer, {}, dimension};
            }
            return list.empty() ? result : std::nullopt;
        }
        // A transparent alias has no instance identity on the argument.
        // Deduce against its definition, then match each written argument.
        if (owner && owner->templates && alias_depth < 128) {
            const auto& records = owner->templates->records;
            bool ambiguous = false;
            const auto it = owner->file.scope.lookup_type_path(records, written, ambiguous);
            if (it != records.end() && it->second.primary && it->second.primary->declaration.scalar == scalar_kind::alias) {
                if (!it->second.specializations.empty()) return {};
                const auto& primary = *it->second.primary;
                const auto& origin = primary.declaration;
                const auto& scope = origin.owner->semantics;
                const auto& syntax = scope.file.syntax.tree;
                const auto& alias = std::get<scalar_declaration>(syntax[origin.range.root].value);
                auto target = path_name(alias.base.text(scope.source));
                if (!alias.reflected_operands.empty()) {
                    // Only typeof(type) preserves the deduction pattern. A
                    // projection such as element_type cannot identify its input.
                    const auto& root = syntax[alias.reflected_operands.front()];
                    const auto* layout = std::get_if<layout_expression>(&root.value);
                    if (!layout || !layout->type.length || root.span.length != alias.base.length) return {};
                    target = path_name(layout->type.text(scope.source));
                }
                const type_deduction nested{context, syntax, scope.source, &scope, alias_depth + 1};
                for (const auto& formal : primary.patterns) {
                    if (list.empty()) break;
                    const auto spelling = next_argument(list);
                    if (!spelling.contains(parameter)) continue;
                    const auto input = nested.argument(target, actual, formal.parameter);
                    if (!input) continue;
                    const auto part = argument(spelling, *input, parameter);
                    if (!part) continue;
                    if (result && *result != *part) return template_argument{error, {}, {}};
                    result = part;
                }
                return list.empty() ? result : std::nullopt;
            }
        }
        std::string_view family;
        std::span<const template_argument> inputs;
        if (is_distinct_type(actual.type) || actual.scalar) {
            const auto& scalar = is_distinct_type(actual.type) ? context.declarations.distinct_definition(actual.type) : context.declarations.scalars[*actual.scalar];
            family = scalar.name;
            inputs = scalar.type_arguments;
        } else if (is_native_type(actual.type)) {
            const auto& record = context.declarations.native_definition(actual.type);
            if (record.object || record.closure_environment || record.file_index >= context.files.size()) return {};
            family = record.name;
            inputs = record.type_arguments;
        }
        family = family.substr(0, family.find('<'));
        if (family != written && !family.ends_with("." + std::string(written))) return {};
        for (const auto& input : inputs) {
            if (list.empty()) break;
            auto spelling = next_argument(list);
            if (spelling.empty()) return {};
            if (spelling.starts_with("view ") && !is_pointer(input.type)) spelling.remove_prefix(5);
            const auto part = argument(spelling, input, parameter);
            if (!part) continue;
            if (result && *result != *part) return template_argument{error, {}, {}};
            result = part;
        }
        return list.empty() ? result : std::nullopt;
    }

    namespace {
        type_deduction deduction_for(const file_semantics& owner) {
            return {owner.context, owner.file.syntax.tree, owner.source, &owner};
        }

        bool type_access(std::string_view& name, const substitutions* bindings) {
            if (read_only_pointer(name)) {
                name.remove_suffix(4);
                return true;
            }
            if (name.ends_with('*') && name.starts_with("view ")) return false;
            const bool view = name.starts_with("view ");
            if (view || name.starts_with("mut ")) name.remove_prefix(view ? 5 : 4);
            return view || (bindings && bindings->view_types.contains(name));
        }

        std::string decimal(const constant_value& value) {
            if (const auto* n = std::get_if<std::int32_t>(&value)) return std::to_string(*n);
            if (const auto* n = std::get_if<sized_integer>(&value)) return n->decimal;
            return {};
        }

        std::string dimension_value(const substitutions& bindings, std::string_view expression) {
            const auto split = expression.find_first_of("+-*/%");
            if (split == expression.npos) {
                const auto value = bindings.values.find(expression);
                return value == bindings.values.end() ? std::string{} : decimal(value->second.constant);
            }
            auto operand = [&](std::string_view part) -> constant_value {
                if (const auto it = bindings.values.find(part); it != bindings.values.end())
                    return resize_integer(it->second.constant, integer);
                std::int32_t number;
                const auto end = part.data() + part.size();
                const auto parsed = std::from_chars(part.data(), end, number);
                if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
                return number;
            };
            const auto left = operand(expression.substr(0, split));
            const auto right = operand(expression.substr(split + 1));
            if (left.index() == 0 || right.index() == 0) return {};
            token_kind op;
            switch (expression[split]) {
                case '+': op = token_kind::plus; break;
                case '-': op = token_kind::minus; break;
                case '*': op = token_kind::star; break;
                case '/': op = token_kind::slash; break;
                default: op = token_kind::percent; break;
            }
            std::size_t budget = 0;
            return decimal(fold_binary(op, left, right, budget));
        }

        int default_exponent(int width) {
            if (width < 4) return 0;
            if (width < 16) return std::min(4, width - 2);
            if (width < 32) return 5;
            if (width < 64) return 8;
            const auto log2 = static_cast<int>(std::bit_width(static_cast<unsigned>(width))) - 1;
            return std::min(60, 4 * log2 - 13);
        }

        std::optional<float_format> bitfloat_dimensions(std::string_view list, const substitutions* bindings) {
            auto dimension = [&](std::string_view part) -> std::int32_t {
                if (part.empty()) return 0;
                const auto value = bindings ? dimension_value(*bindings, part) : std::string{};
                if (!value.empty()) part = value;
                std::int32_t n = 0;
                const auto end = part.data() + part.size();
                const auto parsed = std::from_chars(part.data(), end, n);
                return parsed.ec == std::errc{} && parsed.ptr == end ? n : 0;
            };
            const auto width = dimension(next_argument(list));
            const auto exponent = list.empty() ? default_exponent(width) : dimension(next_argument(list));
            const float_format format{width, exponent};
            if (!list.empty() || !format.supported()) return {};
            return format;
        }

        // Substitute numeric dimensions here. Resolve the base type by identity
        // so a pointer to an instantiated record never depends on its spelling.
        std::string specialize_dimension(const substitutions& bindings, std::string_view name) {
            std::string result(name);
            const auto open = name.find_first_of("([");
            if (open != name.npos) {
                const auto close = name.find_first_of(")]", open);
                if (close != name.npos) {
                    const auto value = dimension_value(bindings, name.substr(open + 1, close - open - 1));
                    if (!value.empty()) result.replace(open + 1, close - open - 1, value);
                }
            }
            return result;
        }

        template<std::size_t N>
        void diagnose(compilation_unit_result& file, source_span span, message_id<N> message, const auto&... values) {
            file.binding_diagnostics.push_back(binding_diagnostic::at(span, file.syntax.language, message, values...));
        }

        std::string type_name(const declaration_index& declarations, type_argument arg) {
            return arg.scalar ? declarations.scalars[*arg.scalar].name : declarations.spelling(arg.type);
        }

        bool value_type(type_symbol type) {
            return is_integer(type) || type == boolean || is_floating(type) || is_enum_type(type) || is_distinct_type(type) ||
                   (is_text(type) && !is_string_view(type)) || is_struct_type(type) || is_pointer(type);
        }

        // Literals need no name lookup. Other expressions run through the
        // expression binder once signatures and template families are visible.
        type_symbol immediate_field(const file_semantics& owner, node_id node) {
            if (const auto* literal = std::get_if<literal_expression>(&owner.file.syntax.tree[node].value)) return type_of(*literal);
            return error;
        }

        // A dotted call is parsed as a method until the prefix resolves
        // to a namespace rather than a value. Only mutate scratch syntax.
        bool qualify_call(const file_semantics& owner, const substitutions& values, source_span prefix, call_expression& call) {
            const auto qualifier = path_name(prefix.text(owner.source));
            bool ambiguous = false;
            if (values.values.contains(qualifier) || (!owner.context.declarations.namespaces.contains(qualifier) &&
                owner.file.scope.imported_namespace(qualifier, ambiguous).empty())) return false;
            call.name = { prefix.offset, call.name.offset + call.name.length - prefix.offset };
            call.arguments.erase(call.arguments.begin());
            call.method = false;
            call.instruction = instruction_kind::none;
            return true;
        }

        bound_expression bind_initializer(const file_semantics& owner, std::optional<type_symbol> type, const substitutions& values, node_id root, type_argument* reflected = nullptr, binding_diagnostic* issue = nullptr, bool probe = false) {
            // Keep the real nodes untouched. In particular, resolving a call
            // can reorder arguments or insert a receiver, conversions and
            // defaults. The actual constructor binds its own expression once.
            const auto& tree = owner.file.syntax.tree;
            std::vector<node_id> pending{ root };
            auto first = root.index;
            while (!pending.empty()) {
                const auto id = pending.back();
                pending.pop_back();
                first = std::min(first, id.index);
                auto syntax = tree[id].value;
                if (std::holds_alternative<lambda_expression>(syntax)) return {};
                bool complete = true;
                visit_children(syntax, [&](node_id& child) {
                    if (child.index < id.index) pending.push_back(child);
                    else complete = false;
                });
                if (!complete && probe) return {};
            }
            compilation_unit_result scratch{};
            scratch.scope = owner.file.scope;
            scratch.syntax.language = owner.file.syntax.language;
            auto& nodes = scratch.syntax.tree.nodes;
            nodes.assign(tree.nodes.begin() + first, tree.nodes.begin() + root.index + 1);
            file_semantics trial{ owner.context, scratch, owner.source };
            trial.templates = owner.templates;
            if (probe) trial.mode = file_semantics::binding_mode::requirement;
            else if (reflected) trial.mode = file_semantics::binding_mode::alias;
            const auto& context = owner.context;
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                auto& syntax = nodes[i].value;
                visit_children(syntax, [&](node_id& child) { child.index -= first; });
                if (auto* call = std::get_if<call_expression>(&syntax)) {
                    if ((reflected || probe) && call->method && !call->implicit_receiver && !call->arguments.empty()) {
                        const auto receiver = call->arguments.front();
                        if (!qualify_call(owner, values, nodes[receiver.index].span, *call)) continue;
                        auto first = receiver;
                        while (const auto* part = std::get_if<unary_expression>(&nodes[first.index].value)) {
                            if (!part->path_prefix) break;
                            first = part->operand;
                        }
                        trial.layout_type_ranges.emplace(first.index, receiver.index);
                    }
                    if ((call->method && !call->implicit_receiver) || call->instruction != instruction_kind::none) continue;
                    const auto name = path_name(call->name.text(owner.source));
                    bool ambiguous = false;
                    if ((reflected || probe) && owner.templates && !owner.templates->prepare_alias_call(scratch.scope, name)) {
                        if (issue) *issue = { call->name, scratch.syntax.language(msg::unresolved_alias, name) };
                        return {};
                    }
                    const auto fn = context.lookup_call(scratch.scope, name, ambiguous);
                    if (fn != context.functions.end() && !ambiguous) scratch.bindings.emplace(i, fn->second);
                    else if (owner.templates && !ambiguous && !call->global && !call->invoke_value && !call->method && !call->arguments.empty() &&
                             !name.contains('.') && !owner.templates->has_record(scratch.scope, name) &&
                             !values.types.contains(name) && context.declarations.resolve(scratch.scope, name, ambiguous) == error && !ambiguous)
                        trial.pending_adl.insert(i);
                    else if (issue && !call->invoke_value && !owner.templates->has_record(scratch.scope, name) &&
                             context.declarations.resolve(scratch.scope, name, ambiguous) == error)
                        *issue = { call->name, scratch.syntax.language(ambiguous ? msg::ambiguous_name : msg::undeclared_function, name) };
                    if (call->implicit_receiver && call->method &&
                        (fn != context.functions.end() || owner.templates->has_record(scratch.scope, name) ||
                         context.declarations.resolve(scratch.scope, name, ambiguous) != error)) {
                        call->arguments.erase(call->arguments.begin());
                        call->method = false;
                    }
                } else if (auto* layout = std::get_if<layout_expression>(&syntax); layout && layout->operand) {
                    // A bare name in typeof may be either a type or a value.
                    const auto operand = *layout->operand;
                    auto base = operand;
                    if (const auto* subscript = std::get_if<subscript_expression>(&nodes[base.index].value)) base = subscript->array;
                    if (!std::holds_alternative<name_expression>(nodes[base.index].value) &&
                        !std::holds_alternative<qualified_name_expression>(nodes[base.index].value)) continue;
                    const auto span = nodes[operand.index].span;
                    const auto path = path_name(span.text(owner.source));
                    bool ambiguous = false;
                    if (!values.values.contains(path) && values.resolve(owner, path, ambiguous) != error && !ambiguous) {
                        layout->type = span;
                        trial.layout_type_ranges.emplace(base.index, operand.index);
                    }
                } else if (std::holds_alternative<name_expression>(syntax)) {
                    const auto name = nodes[i].span.text(owner.source);
                    if (values.values.contains(name)) continue;
                    bool ambiguous = false;
                    auto constant = scratch.scope.lookup(context.constants, name, ambiguous);
                    if (!ambiguous && constant != context.constants.end()) scratch.constant_references.emplace(i, constant->second);
                }
            }
            const node_id result{ root.index - first };
            const auto bound = trial.bind_initializer(type, values);
            if (reflected) {
                const auto failure = std::ranges::find(scratch.binding_diagnostics, diagnostic_severity::error, &binding_diagnostic::severity);
                if (failure != scratch.binding_diagnostics.end()) {
                    if (issue && issue->message.empty() && std::ranges::any_of(nodes, [](const auto& n) { return std::holds_alternative<call_expression>(n.value); }))
                        *issue = std::move(*failure);
                    return {};
                }
                if (trial.reflections.contains(result.index)) {
                    *reflected = template_type(trial, result, &values);
                    // The descriptor carries the type ID. A direct typeof also
                    // has the source annotation's interval and access mode.
                    const auto* layout = std::get_if<layout_expression>(&nodes[result.index].value);
                    if (layout && layout->type.length) {
                        const auto name = path_name(layout->type.text(owner.source));
                        reflected->scalar = values.scalar(owner, name);
                        reflected->read_only = values.view_types.contains(name) || read_only_pointer(name) || context.declarations.read_only_alias(owner.file.scope, name);
                    } else if (layout && layout->operand) {
                        if (const auto* operand = scratch.expression_for(*layout->operand)) reflected->scalar = operand->scalar;
                    }
                }
            }
            if (bound == error || (probe && !scratch.binding_diagnostics.empty())) return {};
            return *scratch.expression_for(result);
        }

        // Implicit receiver lookup runs before initializer and width inference.
        void declare_projected_members(native_type& record, const native_type_declaration& decl, std::string_view source) {
            record.properties.clear();
            for (std::size_t i = 0; i < decl.properties.size(); ++i)
                record.properties.emplace(decl.properties[i].member.name.text(source), i);
            record.mapped_fields.clear();
            for (const auto& field : decl.mapped_fields)
                record.mapped_fields.push_back({ std::string(field.member.name.text(source)), error, 0, record.mapped_fields.size() });
        }

        std::optional<mapped_field> resolve_mapping(file_semantics& owner, type_symbol type, const native_type_declaration& decl, const substitutions& values, std::size_t ordinal) {
            const auto& mapping = decl.mapped_fields[ordinal];
            const auto& member = mapping.member;
            auto& file = owner.file;
            auto& declarations = owner.context.declarations;
            const member_access_scope access{ owner.context, file, owner.source, {}, decl.name, type };
            auto position = [&](node_id node) -> std::optional<unsigned> {
                const auto value = bind_initializer(owner, type, values, node);
                if (is_integer(value.type)) {
                    const auto number = resize_integer(value.constant, integer);
                    if (auto n = std::get_if<std::int32_t>(&number); n && *n >= 0) return static_cast<unsigned>(*n);
                }
                diagnose(file, file.syntax.tree[node].span, msg::mapping_position);
                return {};
            };
            mapped_field result{ std::string(member.name.text(owner.source)), type, 0, ordinal };
            auto select_field = [&](source_span name, bool root) {
                const auto container = result.type;
                if (!root && !is_struct_type(container)) return false;
                const auto& record = declarations.native_definition(container);
                if (record.is_union || record.erased() || record.cpp_object || record.properties.contains(name.text(owner.source))) return false;
                const auto it = std::ranges::find_if(record.fields, [&](const auto& entry) { return entry.first == name.text(owner.source); });
                const auto slot = static_cast<std::size_t>(it - record.fields.begin());
                if (it == record.fields.end() || it->second == error || record.reference(slot)) return false;
                if (!root && !access.allows(record, slot, container)) return false;
                if (member.access != field_access::val && record.access[slot] == field_access::val) return false;
                if (root && member.access == field_access::mut_var && record.access[slot] != field_access::mut_var) return false;
                if (root) result.storage = slot;
                else result.path.push_back({ container, slot });
                result.type = it->second;
                return true;
            };
            if (!select_field(mapping.storage, true)) {
                diagnose(file, mapping.storage, msg::invalid_field_mapping);
                return {};
            }
            const auto spelling = path_name(member.type.text(owner.source));
            bool ambiguous = false;
            const auto declared = member.type.length ? values.resolve(owner, spelling, ambiguous) : error;
            if (member.type.length && (ambiguous || declared == error || values.scalar(owner, spelling))) {
                diagnose(file, member.type, msg::invalid_field_mapping);
                return {};
            }
            for (const auto& selector : mapping.selectors) {
                if (const auto* field = std::get_if<source_span>(&selector)) {
                    if (!select_field(*field, false)) {
                        diagnose(file, *field, msg::invalid_field_mapping);
                        return {};
                    }
                    continue;
                }
                const auto& subscript = std::get<mapping_index>(selector);
                const auto begin = position(subscript.first);
                if (!begin) return {};
                if (is_fixed_array(result.type) && !subscript.last) {
                    const auto length = fixed_length(result.type);
                    if (*begin >= length) {
                        diagnose(file, file.syntax.tree[subscript.first].span, msg::array_bounds, std::to_string(*begin), std::to_string(length));
                        return {};
                    }
                    result.path.push_back({ result.type, *begin });
                    result.type = fixed_element(result.type);
                    continue;
                }
                if (!is_integer(result.type) || &selector != &mapping.selectors.back() ||
                    (member.type.length && !is_integer(declared) && declared != boolean)) {
                    diagnose(file, mapping.path, msg::invalid_field_mapping);
                    return {};
                }
                const auto width = integer_width(result.type);
                std::optional<unsigned> length;
                if (subscript.last) {
                    const auto end = position(*subscript.last);
                    if (!end) return {};
                    const auto limit = *end + subscript.inclusive;
                    if (limit <= *begin || limit > width) {
                        diagnose(file, member.name, msg::bit_field_width);
                        return {};
                    }
                    length = limit - *begin;
                }
                result.bit_storage = result.type;
                result.bit_offset = *begin;
                result.type = member.type.length ? declared : length ? integer_type(*length, true) : boolean;
                const auto bits = result.type == boolean ? 1u : integer_width(result.type);
                if (*begin >= width || bits > width - *begin || (length && *length != bits)) {
                    diagnose(file, member.name, msg::bit_field_width);
                    return {};
                }
            }
            if (member.type.length && declared != result.type) {
                diagnose(file, member.type, msg::mapping_type, declarations.spelling(result.type));
                return {};
            }
            return result;
        }

        void resolve_mapped_fields(file_semantics& owner, type_symbol type, const native_type_declaration& decl, const substitutions& values) {
            std::set<std::string_view> names;
            for (const auto& entry : *decl.fields) names.insert(entry.name.text(owner.source));
            for (const auto& property : decl.properties) names.insert(property.member.name.text(owner.source));
            std::vector<mapped_field> mappings;
            for (std::size_t index = 0; index < decl.mapped_fields.size(); ++index) {
                const auto& member = decl.mapped_fields[index].member;
                const auto name = member.name.text(owner.source);
                if (!names.insert(name).second) diagnose(owner.file, member.name, msg::duplicate_declaration, name);
                else if (auto mapping = resolve_mapping(owner, type, decl, values, index)) mappings.push_back(std::move(*mapping));
            }
            owner.context.declarations.mutable_definition(type).mapped_fields = std::move(mappings);
        }

        bool field_type(type_symbol type, bool is_class) {
            return native_field_type(type) || (is_class && is_reference_type(type) && !contains_string_view(type));
        }

        bound_expression enumerator(const file_semantics& owner, std::string_view name) {
            const auto dot = name.rfind('.');
            if (dot == name.npos) return {};
            bool ambiguous = false;
            const auto& declarations = owner.context.declarations;
            const auto type = declarations.resolve(owner.file.scope, name.substr(0, dot), ambiguous);
            if (!is_enum_type(type)) return {};
            const auto& members = declarations.definition(type).members;
            const auto it = std::ranges::find(members, name.substr(dot + 1));
            if (it == members.end()) return {};
            return { type, value_category::prvalue, static_cast<std::int32_t>(it - members.begin()) };
        }
    }

    std::optional<binding_diagnostic> invalid_numeric_width(source_span span, const language_pack& language, std::string_view name, const substitutions* bindings) {
        while (name.starts_with("view ") || name.starts_with("volatile ")) name.remove_prefix(name.find(' ') + 1);
        constexpr std::string_view prefix = "bitfloat$<";
        if (name.starts_with(prefix)) {
            name.remove_prefix(prefix.size());
            const auto end = name.find('>');
            if (end != name.npos && !bitfloat_dimensions(name.substr(0, end), bindings))
                return binding_diagnostic::at(span, language, msg::bitfloat_dimensions);
            return {};
        }
        if (!name.starts_with("bitint(") && !name.starts_with("ubitint(")) return {};
        name = name.substr(0, name.find(')') + 1);
        const auto spelling = bindings ? specialize_dimension(*bindings, name) : std::string(name);
        if (lookup_type(spelling) != type_symbol::error) return {};
        return binding_diagnostic::at(span, language, msg::integer_width_limit, spelling, std::to_string(max_integer_width));
    }

    bool template_registry::pattern::operator==(const pattern& other) const {
        return type == other.type && read_only == other.read_only && parameter == other.parameter && pointers == other.pointers &&
               scalar == other.scalar && pack == other.pack && inferred == other.inferred && deferred_parameter == other.deferred_parameter &&
               record_template == other.record_template && equal_constants(value, other.value);
    }

    bool template_registry::constant_argument(pattern& result, const pattern& parameter, const bound_expression& input) {
        const auto inferred = input.type == null_pointer ? pointer_to(void_type) : input.type;
        const auto type = parameter.inferred ? inferred : parameter.type;
        if (!value_type(type) || std::holds_alternative<std::monostate>(input.constant) || contains_evaluation_storage(input.constant)) return false;
        result.type = type;
        if (parameter.inferred) result.scalar = input.scalar;
        if (type == input.type || (is_pointer(type) && input.type == null_pointer)) result.value = input.constant;
        else if (is_integer(type) && is_integer(input.type)) result.value = resize_integer(input.constant, type);
        else if (is_floating(type) && (is_integer(input.type) || (type == real && input.type == single)))
            result.value = fold_floating_cast(input.constant, type);
        else return false;
        if (const auto* number = std::get_if<float>(&result.value)) return std::isfinite(*number);
        if (const auto* number = std::get_if<double>(&result.value)) return std::isfinite(*number);
        return !std::holds_alternative<std::monostate>(result.value);
    }

    type_symbol substitutions::resolve(const file_semantics& owner, std::string_view name, bool& ambiguous) const {
        if (const auto found = types.find(name); found != types.end()) return found->second;
        if (const auto* fn = deduction_for(owner).function_pattern(name)) {
            if (fn->abi == external_abi::invalid) return error;
            auto component = [&](source_span part) {
                const auto spelling = path_name(part.text(owner.source));
                const auto type = resolve(owner, spelling, ambiguous);
                if (ambiguous || owner.context.declarations.incomplete(type) || scalar(owner, spelling)) return error;
                if (type == void_type || function_value_type(type)) return type;
                return error;
            };
            function_signature signature{ fn->abi, {}, component(fn->result), fn->receiver };
            if (signature.result == error) return error;
            for (const auto parameter : fn->parameters) {
                const auto type = component(parameter);
                if (type == error || type == void_type) return error;
                signature.parameters.push_back(type);
            }
            const auto type = owner.context.declarations.intern_signature(std::move(signature));
            return name.starts_with("extern\"") && !owner.context.declarations.native_callback_type(type) ? error : type;
        }
        if (owner.templates && name.contains('<')) return owner.templates->record_type(owner, name, this, ambiguous);
        if (name.ends_with('?')) {
            const auto item = name.substr(0, name.size() - 1);
            if (scalar(owner, item)) return error;
            return optional_of(resolve(owner, item, ambiguous));
        }
        const auto& declarations = owner.context.declarations;
        if (name.find_first_of("*[(") == name.npos) return declarations.resolve(owner.file.scope, name, ambiguous);
        auto spelling = specialize_dimension(*this, name);
        const auto star = spelling.find('*');
        if (star != spelling.npos) {
            const auto base = std::string_view(spelling).substr(0, star);
            if (view_types.contains(base) || declarations.read_only_alias(owner.file.scope, base)) spelling.insert(0, "view ");
        }
        return storage_type(spelling, [&](std::string_view base) {
            if (base != spelling && scalar(owner, base)) return error;
            if (const auto found = types.find(base); found != types.end()) return found->second;
            return declarations.resolve(owner.file.scope, base, ambiguous);
        });
    }

    namespace {
        type_argument resolve_annotation(const file_semantics& owner, std::string_view spelling, const substitutions& captured, bool& ambiguous) {
            type_argument result{ error, {} };
            if (owner.templates && spelling.contains('<') && !function_type_spelling(spelling)) {
                result.type = owner.templates->record_type(owner, spelling, &captured, ambiguous, &result);
            } else {
                result.type = captured.resolve(owner, spelling, ambiguous);
                result.scalar = captured.scalar(owner, spelling);
                result.read_only = captured.view_types.contains(spelling) || read_only_pointer(spelling) || owner.context.declarations.read_only_alias(owner.file.scope, spelling);
            }
            return result;
        }

        type_argument resolve_alias(const file_semantics& owner, const scalar_declaration& decl, const substitutions& captured, bool& ambiguous, binding_diagnostic* issue = nullptr) {
            const auto spelling = decl.base.text(owner.source);
            if (decl.reflected_operands.empty()) return resolve_annotation(owner, path_name(spelling), captured, ambiguous);

            // Bind in declaration scope, replacing nested expressions with fresh
            // substitution keys. Reflected types need never round-trip through text.
            auto bindings = captured;
            std::string target;
            std::size_t cursor = 0;
            // An inferred callee can append a specialization to the same tree.
            const auto base = decl.base;
            const auto operands = decl.reflected_operands;
            for (const auto root : operands) {
                const auto span = owner.file.syntax.tree[root].span;
                type_argument reflected{ error, {} };
                const auto value = bind_initializer(owner, std::nullopt, captured, root, &reflected, issue);
                if (span.offset == base.offset && span.length == base.length) return reflected;
                const auto key = "$reflection" + std::to_string(root.index);
                if (reflected.type != error) {
                    bindings.types.emplace(key, reflected.type);
                    if (reflected.scalar) bindings.scalars.emplace(key, *reflected.scalar);
                    if (reflected.read_only) bindings.view_types.insert(key);
                } else if (value.type != error && !std::holds_alternative<std::monostate>(value.constant)) {
                    bindings.values.emplace(key, value);
                } else return { error, {} };
                const auto start = span.offset - base.offset;
                target.append(spelling.substr(cursor, start - cursor));
                target += key;
                cursor = start + span.length;
            }
            target.append(spelling.substr(cursor));
            return resolve_annotation(owner, path_name(target), bindings, ambiguous);
        }
    }

    std::optional<std::size_t> substitutions::scalar(const file_semantics& owner, std::string_view name) const {
        if (const auto found = scalars.find(name); found != scalars.end()) return found->second;
        if (owner.templates && name.contains('<')) return owner.templates->scalar_type(owner, name, this);
        return owner.context.declarations.scalar(owner.file.scope, name);
    }

    std::optional<std::size_t> template_registry::scalar_type(const file_semantics& caller, std::string_view name, const substitutions* bindings) {
        if (const auto open = name.find('<'); open != name.npos && name.ends_with('>')) {
            bool ambiguous = false;
            const auto base = name.substr(0, open);
            const auto* bound = bindings ? bindings->record_template(base) : nullptr;
            const auto it = bound ? records.find(bound->name) : caller.file.scope.lookup_type_path(records, base, ambiguous);
            if (it == records.end() || !it->second.primary || !it->second.primary->declaration.scalar) return {};
            type_argument applied{ error, {} };
            record_type(caller, name, bindings, ambiguous, &applied);
            return applied.scalar;
        }
        if (bindings) {
            if (const auto it = bindings->scalars.find(name); it != bindings->scalars.end()) return it->second;
        }
        return context.declarations.scalar(caller.file.scope, name);
    }

    type_argument template_type(const file_semantics& caller, node_id argument, const substitutions* bindings) {
        const auto& node = caller.file.syntax.tree[argument];
        if (const auto found = caller.reflections.find(argument.index); found != caller.reflections.end()) {
            const auto& descriptor = found->second;
            if (descriptor.category != reflection_kind::type || !std::holds_alternative<std::monostate>(descriptor.constant)) {
                caller.file.binding_diagnostics.push_back({ node.span, caller.file.syntax.language(msg::reflection_operation) });
                return { error, {} };
            }
            caller.file.substituted_types[argument.index] = descriptor.owner;
            return { descriptor.owner, {} };
        }
        const auto spelling = path_name(node.span.text(caller.source));
        std::string_view name = spelling;
        const bool read_only = type_access(name, bindings) || caller.context.declarations.read_only_alias(caller.file.scope, name);
        bool ambiguous = false;
        const auto* ref = std::get_if<name_expression>(&node.value);
        auto type = error;
        type_argument applied{ error, {} };
        if (ref && ref->template_argument) {
            if (bindings && bindings->elements.contains(argument.index)) {
                const auto& element = bindings->pack.at(bindings->elements.at(argument.index));
                if (name == bindings->pack_name && std::holds_alternative<std::monostate>(element.constant)) {
                    caller.file.substituted_types[argument.index] = element.type;
                    return { element.type, element.scalar, read_only || bindings->view_elements.contains(bindings->elements.at(argument.index)) };
                }
            }
            type = caller.templates && name.contains('<') && !function_type_spelling(name) ? caller.templates->record_type(caller, name, bindings, ambiguous, &applied)
                 : bindings ? bindings->resolve(caller, name, ambiguous)
                            : caller.context.declarations.resolve(caller.file.scope, name, ambiguous);
        }
        if (type != error) caller.file.substituted_types[argument.index] = type;
        else if (auto issue = invalid_numeric_width(node.span, caller.file.syntax.language, name, bindings)) {
            caller.file.binding_diagnostics.push_back(std::move(*issue));
        } else diagnose(caller.file, node.span, ambiguous ? msg::ambiguous_name : msg::unknown_type, name);
        if (applied.type != error) return { type, applied.scalar, read_only || applied.read_only };
        return { type, bindings ? bindings->scalar(caller, name) : caller.context.declarations.scalar(caller.file.scope, name), read_only };
    }

    void template_registry::collect_records(std::size_t index, file_binding& binding) {
        auto& owner = binding.semantics;
        owner.templates = this;
        auto& file = owner.file;
        const auto& tree = file.syntax.tree;
        // Incremental rebinds can reuse a parsed tree without streaming
        // a member first. Alias calls already need the provider's file ID.
        file.scope.file_index = index;
        owners[index] = &binding;
        // Function signatures can name a record defined in a later file.
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto& value = tree[node].value;
            if (const auto* directive = std::get_if<namespace_directive>(&value)) {
                const auto path = path_name(directive->name.text(owner.source));
                if (!directive->is_import) file.scope.name = path;
                else if (context.declarations.namespaces.contains(path) && !std::ranges::contains(file.scope.imports, path))
                    file.scope.imports.push_back(path);
            }
            if (const auto* scalar = std::get_if<scalar_declaration>(&value); scalar && !scalar->patterns.empty()) {
                definition origin{ { index, node.index }, &binding, { node.index, node }, scalar->name, true };
                origin.scalar = scalar->kind;
                add_definition(origin, scalar->patterns, {});
                continue;
            }
            const auto* record = std::get_if<native_type_declaration>(&value);
            if (!record || !record->name.length) continue;
            definition origin{ { index, node.index }, &binding, { node.index, node }, record->name, true, record->is_class };
            if (!record->patterns.empty()) add_definition(origin, record->patterns, {});
            else if (record->fields && (record->is_class || !record->properties.empty() || !record->mapped_fields.empty() || std::ranges::any_of(*record->fields, [&](const auto& field) {
                const auto text = field.type.text(owner.source);
                return !field.type.length || text.contains('<') || text.contains("bitfloat");
            }))) records_with_deferred_fields.push_back(origin);
        }
        // Make record contracts available before publish_records can
        // instantiate a handle referenced by another file's signature.
        register_operations(file, owner.source);
        if (file.operations.empty()) return;
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto& value = tree[node].value;
            source_span name;
            if (const auto* record = std::get_if<native_type_declaration>(&value)) name = record->name;
            else if (const auto* enumeration = std::get_if<enum_declaration>(&value)) name = enumeration->name;
            else continue;
            auto role = file.operation(name, "library_type");
            if (role.empty()) role = file.operation(name, "frame_type");
            if (!role.empty()) library_types.emplace(role, qualify(file.scope.name, name.text(owner.source)));
        }
    }

    std::string_view template_registry::library_type(std::string_view role) const {
        const auto it = library_types.find(role);
        return it == library_types.end() ? std::string_view{} : std::string_view(it->second);
    }

    std::optional<symbol_id> template_registry::protocol_template(std::string_view space, std::string_view member) const {
        // Generated calls have no importing source. Look up the declaring
        // namespace, including file-private templates in that provider only.
        const auto name = qualify(space, member);
        if (const auto it = families.find(name); it != families.end() && it->second.primary) {
            const auto id = it->second.primary->declaration.id;
            if (context.module(id.file_index) == "$std") return id;
        }
        for (const auto& file : context.files) {
            if (file.scope.name != space || context.module(file.scope.file_index) != "$std") continue;
            const auto it = families.find(private_name(name, file.scope.file_index));
            if (it != families.end() && it->second.primary) return it->second.primary->declaration.id;
        }
        return {};
    }

    static frame_kind frame_for(const compilation_unit_result& file, source_span name) {
        const auto kind = file.operation(name, "frame_type");
        if (kind.empty()) return frame_kind::none;
        if (kind == "awaitable") return frame_kind::awaitable;
        if (kind == "coroutine") return frame_kind::coroutine;
        if (kind == "generator") return frame_kind::generator;
        if (kind == "async_generator") return frame_kind::async_generator;
        if (kind == "generator_iterator") return frame_kind::generator_iterator;
        if (kind == "async_generator_iterator") return frame_kind::async_generator_iterator;
        return frame_kind::none;
    }

    bool template_registry::awaitable_parameter(symbol_id function, std::size_t index) const {
        const auto it = families.find(context.template_key(function));
        if (it == families.end() || !it->second.primary) return false;
        const auto& origin = it->second.primary->declaration;
        const auto& owner = origin.owner->semantics;
        const auto& parameters = context.function_syntax(origin.id).parameters;
        if (index >= parameters.size()) {
            if (parameters.empty() || !parameters.back().pack) return false;
            index = parameters.size() - 1;
        }
        const auto& parameter = parameters[index];
        if (parameter.reference || parameter.borrow != borrow_kind::none || parameter.requires_constant) return false;
        const auto name = parameter_type_name(parameter, owner.source);
        const auto open = name.find('<');
        if (open == name.npos || !name.ends_with('>')) return false;
        bool ambiguous = false;
        const auto record = owner.file.scope.lookup_type_path(records, std::string_view(name).substr(0, open), ambiguous);
        if (ambiguous || record == records.end() || !record->second.primary) return false;
        const auto& declaration = record->second.primary->declaration;
        return frame_for(declaration.owner->semantics.file, declaration.name) == frame_kind::awaitable;
    }

    bool template_registry::has_record(const namespace_scope& scope, std::string_view name, bool* ambiguous) const {
        bool conflict = false;
        const bool found = scope.lookup_type_path(records, name, conflict) != records.end();
        if (ambiguous) *ambiguous = conflict;
        // Keep ambiguous constructors on the template path for a precise diagnostic.
        return found || conflict;
    }

    std::optional<std::vector<std::string>> template_registry::variant_fields(const namespace_scope& scope, std::string_view path) const {
        bool ambiguous = false;
        std::vector<std::string> fields;
        const auto type = context.declarations.resolve(scope, path, ambiguous);
        if (context.declarations.is_variant(type)) {
            for (const auto& [name, field] : context.declarations.native_definition(type).fields) fields.push_back(name);
            return fields;
        }
        const auto it = scope.lookup_type_path(records, path, ambiguous);
        if (it == records.end() || !it->second.primary || ambiguous) return {};
        const auto& origin = it->second.primary->declaration;
        const auto& owner = origin.owner->semantics;
        if (origin.scalar) return {};
        const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[origin.range.root].value);
        if (!decl.enum_owner.length) return {};
        for (const auto& field : *decl.fields) fields.emplace_back(field.name.length ? field.name.text(owner.source) : "it");
        return fields;
    }

    type_symbol template_registry::common_enum(std::span<const type_symbol> members) {
        const auto& types = context.declarations;
        if (members.empty()) return error;
        const auto first = members.front();
        if (std::ranges::all_of(members, [&](auto member) { return member == first; })) return first;
        for (auto type : members) {
            if (types.is_data_enum(type)) {
                for (auto item : members) if (item != type && !types.accepts_variant(type, item)) return error;
                return type;
            }
            if (!types.is_variant(type)) return error;
        }
        const auto family = types.native_definition(first).enum_owner;
        for (const auto type : members) if (types.native_definition(type).enum_owner != family) return error;
        if (const auto concrete = types.types.find(family); concrete != types.types.end()) return concrete->second;
        const auto it = records.find(family);
        if (it == records.end() || !it->second.primary) return error;
        arguments args(it->second.primary->patterns.size());
        for (const auto type : members) {
            const auto& member = types.native_definition(type);
            if (member.enum_parameters.empty()) continue;
            const auto& actual = context.files[member.file_index].record_arguments.at(type);
            for (std::size_t i = 0; i < member.enum_parameters.size(); ++i) {
                auto& target = args.at(member.enum_parameters[i]);
                pattern input;
                input.type = actual[i].type;
                input.value = actual[i].value;
                input.scalar = actual[i].scalar;
                input.read_only = actual[i].read_only;
                if (target.type != error && !(target == input)) return error;
                target = std::move(input);
            }
        }
        if (std::ranges::any_of(args, [](const pattern& arg) { return arg.type == error; })) return error;
        return instantiate_record(it->second, it->first, std::move(args));
    }

    type_symbol template_registry::construct(file_semantics& caller, const call_expression& call, const substitutions* bindings, type_argument& applied, type_symbol desired) {
        const auto name = path_name(call.name.text(caller.source));
        bool ambiguous = false;
        const auto* bound = bindings ? bindings->record_template(name) : nullptr;
        if (bound && bound->arity != call.template_arguments.size() && (desired == error || !call.template_arguments.empty())) {
            diagnose(caller.file, call.name, msg::template_count, name, std::to_string(bound->arity), std::to_string(call.template_arguments.size()));
            return error;
        }
        auto it = bound ? records.find(bound->name) : caller.file.scope.lookup_type_path(records, name, ambiguous);
        if (ambiguous) {
            diagnose(caller.file, call.name, msg::ambiguous_name, name);
            return error;
        }
        if (it == records.end() || !it->second.primary) return error;
        const auto& primary = it->second.primary->declaration;
        const template_source definition_site{ primary.id.file_index, primary.range.root.index };
        const auto& params = it->second.primary->patterns;
        const auto size = call.template_arguments.size();
        // An already formed destination supplies the complete application,
        // including defaults, value arguments and the allocator identity.
        // Never use arguments from a different template or override <...>.
        if (!size && desired != error) {
            const auto target = optional_base(desired);
            const auto& group = it->second;
            for (const auto& [args, type] : group.records) {
                if (type != target || (bound && bound->arity != args.size())) continue;
                applied = { type, {} };
                return type;
            }
            for (const auto& [args, type] : group.aliases) {
                if (type.type != target || (bound && bound->arity != args.size())) continue;
                applied = type;
                return type.type;
            }
        }
        const auto& owner = primary.owner->semantics;
        // Field constructors and enum variants use the same deduction
        // patterns as function parameters. Never guess the argument order of
        // a custom constructor from its storage layout.
        const auto* record = std::get_if<native_type_declaration>(&owner.file.syntax.tree[primary.range.root].value);
        arguments inferred;
        if (!size && record && record->fields && (record->enum_owner.length || record->fieldwise_constructor) &&
            record->fields->size() >= call.arguments.size() && !call.arguments.empty() && !params.back().pack) {
            const auto& fields = *record->fields;
            for (const auto& param : params) {
                std::optional<template_argument> input;
                for (std::size_t j = 0; j < call.arguments.size(); ++j) {
                    const auto* value = caller.file.expression_for(call.arguments[j]);
                    if (!value || value->type == error) return error;
                    auto field = fields.begin() + j;
                    if (call.is_trailing_lambda(j)) field = fields.end() - 1;
                    else if (j >= call.positional_count()) {
                        const auto label = call.labels[j - call.positional_count()].text(caller.source);
                        field = std::ranges::find_if(fields, [&](const auto& f) { return f.name.text(owner.source) == label; });
                        if (field == fields.end()) break;
                    }
                    const auto pattern = path_name(field->type.text(owner.source));
                    auto part = deduction_for(owner).argument(pattern, {value->type, value->scalar, {}}, param.parameter);
                    if (!part || part->type == null_pointer || part->type == void_type) continue;
                    if (part->type == error || (input && *input != *part)) {
                        diagnose(caller.file, call.name, msg::template_deduction, param.parameter, name);
                        return error;
                    }
                    input = std::move(part);
                }
                if (!input) break;
                auto& arg = inferred.emplace_back();
                arg.type = input->type;
                arg.scalar = input->scalar;
                arg.read_only = input->read_only;
                arg.value = input->value;
            }
        }
        auto required = params.size() - params.back().pack;
        while (required && !params[required - 1].default_type.empty()) --required;
        if (std::max(size, inferred.size()) < required || (!params.back().pack && size > params.size())) {
            const auto span = size > params.size() ? caller.file.syntax.tree[call.template_arguments[params.size()]].span : call.name;
            diagnose(caller.file, span, params.back().pack ? msg::template_min_count : msg::template_count,
                     name, std::to_string(size < required ? required : params.size()), std::to_string(size));
            caller.file.binding_diagnostics.back().candidates.push_back(definition_site);
            return error;
        }
        arguments actual = size ? arguments(size) : std::move(inferred);
        for (std::size_t i = 0; i < size; ++i) {
            if (!explicit_argument(actual[i], params[std::min(i, params.size() - 1)], caller, call.template_arguments[i], bindings)) {
                caller.file.binding_diagnostics.back().candidates.push_back(definition_site);
                return error;
            }
        }
        const auto& group = it->second;
        if (!complete_record_arguments(*group.primary, actual)) {
            diagnose(caller.file, call.name, msg::record_template, name);
            return error;
        }
        constraint_check failure;
        const auto* selected = select(group, actual, &failure);
        if (!selected) {
            if (!failure.failed.empty()) {
                diagnose(caller.file, call.name, msg::constraint_failure, name, failure.failed);
                if (failure.note) caller.file.binding_diagnostics.back().requirements.push_back(std::move(*failure.note));
                caller.file.binding_diagnostics.back().candidates.push_back(definition_site);
                return error;
            }
            diagnose(caller.file, call.name, msg::template_ambiguous, name);
            for (const auto& spec : group.specializations) {
                if (matches(spec.patterns, actual))
                    caller.file.binding_diagnostics.back().candidates.push_back({ spec.declaration.id.file_index, spec.declaration.range.root.index });
            }
            return error;
        }
        applied = apply_type(records.at(it->first), it->first, std::move(actual));
        const auto type = applied.type;
        if (type == error) {
            diagnose(caller.file, call.name, primary.scalar ? msg::unresolved_alias : it->first.starts_with("cpp.") ? msg::cpp_element : msg::record_template, name);
            const auto& origin = selected->declaration;
            caller.file.binding_diagnostics.back().candidates.push_back({ origin.id.file_index, origin.range.root.index });
        }
        return type;
    }

    type_symbol template_registry::record_type(const file_semantics& caller, std::string_view name,
                                              const substitutions* bindings, bool& ambiguous, type_argument* applied) {
        if (name.ends_with('?')) {
            type_argument item{ error, {} };
            const auto type = record_type(caller, name.substr(0, name.size() - 1), bindings, ambiguous, &item);
            return item.scalar ? error : optional_of(type);
        }
        if (pointer_spelling(name) || name.ends_with(']')) {
            return storage_type(name, [&](std::string_view base) {
                type_argument item{ error, {} };
                const auto type = record_type(caller, base, bindings, ambiguous, &item);
                return item.scalar || item.read_only ? error : type;
            });
        }
        const auto open = name.find('<');
        if (open == name.npos || !name.ends_with('>') || record_depth >= 128) return error;
        const auto base = name.substr(0, open);
        if (base == "bitfloat$") {
            const auto format = bitfloat_dimensions(name.substr(open + 1, name.size() - open - 2), bindings);
            if (!format) return error;
            auto type = format->builtin();
            if (type == error) {
                const auto family = records.find(library_type("binary_float"));
                if (family == records.end() || !family->second.primary) return error;
                arguments dimensions{ {"", 0, integer, format->width}, {"", 0, integer, format->exponent} };
                type = instantiate_record(family->second, family->first, std::move(dimensions));
            }
            if (applied) *applied = {type, {}};
            if (type != error && (!bindings || bindings->values.empty())) caller.file.record_annotations.emplace(name, type);
            return type;
        }
        const auto* bound = bindings ? bindings->record_template(base) : nullptr;
        auto it = bound ? records.find(bound->name) : caller.file.scope.lookup_type_path(records, base, ambiguous);
        if (it == records.end() || !it->second.primary) return error;
        const auto& params = it->second.primary->patterns;
        auto list = name.substr(open + 1, name.size() - open - 2);
        arguments actual;
        // Split only at the outer commas of a type annotation. Constructor
        // expressions carry normal syntax nodes and go through construct().
        while (!list.empty()) {
            auto part = next_argument(list);
            if (part.empty() || params.empty() || (actual.size() >= params.size() && !params.back().pack)) return error;
            const auto& param = params[std::min(actual.size(), params.size() - 1)];
            auto& arg = actual.emplace_back();
            if (param.type == error) {
                arg.read_only = type_access(part, bindings) || context.declarations.read_only_alias(caller.file.scope, part);
                if (part.contains('<')) {
                    ++record_depth;
                    type_argument nested{ error, {} };
                    arg.type = record_type(caller, part, bindings, ambiguous, &nested);
                    arg.scalar = nested.scalar;
                    arg.read_only |= nested.read_only;
                    --record_depth;
                } else {
                    arg.type = bindings ? bindings->resolve(caller, part, ambiguous)
                                        : context.declarations.resolve(caller.file.scope, part, ambiguous);
                    arg.scalar = bindings ? bindings->scalar(caller, part) : context.declarations.scalar(caller.file.scope, part);
                }
                if (arg.type == error) return error;
            } else {
                bound_expression value;
                if (bindings && bindings->values.contains(part)) value = bindings->values.find(part)->second;
                else if ((part.starts_with("sizeof(") || part.starts_with("alignof(")) && part.ends_with(')')) {
                    // Type annotations have no expression nodes. Resolve the operand
                    // after substitution, then use the normal target layout.
                    const auto open_paren = part.find('(');
                    const auto operand = part.substr(open_paren + 1, part.size() - open_paren - 2);
                    ++record_depth;
                    const auto type = bindings ? bindings->resolve(caller, operand, ambiguous) : substitutions{}.resolve(caller, operand, ambiguous);
                    --record_depth;
                    if (type == error || ambiguous || context.declarations.incomplete(type)) return error;
                    const auto layout = context.declarations.value_layout(type);
                    if (!layout.size) return error;
                    const auto bytes = part.starts_with("sizeof(") ? layout.size : layout.alignment;
                    value = { usize_type, value_category::prvalue, sized_integer{ usize_type, std::to_string(bytes) } };
                } else if (part == "true" || part == "false") value = { boolean, value_category::prvalue, part == "true" };
                else if (part == "null") value = { null_pointer, value_category::prvalue, static_address{} };
                else if ((part.starts_with('"') || part.starts_with("r\"")) && part.ends_with('"') && part.size() >= 2) {
                    token literal{ token_kind::string_literal, 0, part.size() };
                    literal.has_escapes = part.contains('\\');
                    std::string scratch;
                    const auto decoded = literal.try_string_value(part, scratch);
                    if (!decoded) return error;
                    value = { string, value_category::prvalue, std::make_shared<const std::string>(*decoded) };
                } else if (part.find_first_of(".eE") != part.npos && (part.front() == '.' || part.front() == '-' || (part.front() >= '0' && part.front() <= '9'))) {
                    const bool suffix = part.ends_with('f') || part.ends_with('F');
                    const auto last = part.data() + part.size() - suffix;
                    auto parse = [&](auto number, type_symbol type) {
                        const auto parsed = boost::charconv::from_chars(part.data(), last, number);
                        if (parsed.ec == std::errc{} && parsed.ptr == last)
                            value = { type, value_category::prvalue, number };
                    };
                    if (suffix) parse(0.0f, single);
                    else parse(0.0, real);
                    if (value.type == error) return error;
                } else {
                    const auto digits = part.substr(part.starts_with('-'));
                    const bool octal = digits.starts_with("0o") || digits.starts_with("0O");
                    const auto magnitude = digits.substr(octal ? 2 : 0);
                    if (!magnitude.empty() && magnitude.find_first_not_of(octal ? "01234567" : "0123456789") == digits.npos) {
                        value = bind_large_integer(digits);
                        if (auto* n = std::get_if<sized_integer>(&value.constant); n && part.starts_with('-') && n->decimal != "0")
                            n->decimal.insert(n->decimal.begin(), '-');
                        if (auto small = resize_integer(value.constant, integer); !std::holds_alternative<std::monostate>(small))
                            value = { integer, value_category::prvalue, small };
                    } else value = enumerator(caller, part);
                }
                if (!constant_argument(arg, param, value)) return error;
            }
        }
        if (bound && actual.size() != bound->arity) return error;
        if (!complete_record_arguments(*it->second.primary, actual)) return error;
        const auto result = apply_type(records.at(it->first), it->first, std::move(actual));
        if (applied) *applied = result;
        const auto type = result.type;
        if (type != error && (!bindings || (bindings->values.empty() && bindings->types.empty() &&
                                          bindings->record_templates.empty() && bindings->pack_name.empty())))
            caller.file.record_annotations.emplace(name, type);
        return type;
    }

    bool template_registry::complete_record_arguments(const candidate& primary, arguments& actual) {
        const auto& params = primary.patterns;
        const auto fixed = params.size() - params.back().pack;
        if (actual.size() >= fixed) return true;
        if (record_depth >= 128) return false;
        const auto& owner = primary.declaration.owner->semantics;
        substitutions earlier;
        for (std::size_t i = 0; i < fixed; ++i) {
            const auto& param = params[i];
            if (i == actual.size()) {
                if (param.default_type.empty()) return false;
                bool ambiguous = false;
                auto& arg = actual.emplace_back();
                ++record_depth;
                arg.type = earlier.resolve(owner, param.default_type, ambiguous);
                --record_depth;
                if (ambiguous || arg.type == error) return false;
                arg.scalar = earlier.scalar(owner, param.default_type);
                arg.read_only = earlier.view_types.contains(param.default_type);
            }
            const auto& arg = actual[i];
            if (arg.read_only) earlier.view_types.insert(param.parameter);
            if (arg.scalar) earlier.scalars.emplace(param.parameter, *arg.scalar);
            if (std::holds_alternative<std::monostate>(arg.value)) earlier.types.emplace(param.parameter, arg.type);
            else earlier.values.emplace(param.parameter, bound_expression{ arg.type, value_category::prvalue, arg.value });
        }
        return true;
    }

    bool template_registry::can_release_records(std::size_t first) const {
        const auto& types = context.declarations.native_types;
        // A cached alias can retain a type ID anywhere in its arguments or target.
        if (first < types.size() && std::ranges::any_of(records, [](const auto& item) { return !item.second.aliases.empty(); })) return false;
        for (std::size_t i = first; i < types.size(); ++i) {
            const auto& record = types[i];
            const auto type = static_cast<type_symbol>(first_struct_type + i);
            const auto& owner = context.files[record.file_index];
            if (!owner.record_arguments.contains(type) || record.incomplete || record.invalid_layout || record.recursive ||
                record.hierarchy() || record.erased() || record.abstract || record.cpp_object || !record.variants.empty() ||
                !record.enum_owner.empty() || deferred_initializers.contains(type)) return false;
            if (record.has_destructor || record.copy != special_member::implicit || record.move != special_member::implicit ||
                deferred_copies.contains(type) || context.copy_constructors.contains(type) || context.move_constructors.contains(type) ||
                context.class_destructors.contains(type)) return false;
            const auto& decl = std::get<native_type_declaration>(owner.syntax.tree[{record.node_index}].value);
            if (!decl.interfaces.empty() || !decl.mapped_fields.empty() || !decl.properties.empty() || !decl.fields ||
                std::ranges::any_of(*decl.fields, [](const auto& field) { return field.initializer.has_value(); })) return false;
        }
        return true;
    }

    bool template_registry::release_local_functions(const compilation_unit_result& file) {
        std::size_t released = 0;
        for (const auto& [node, info] : file.template_definitions) {
            const auto id = file.symbol_for({node});
            if (!id || info.primary != template_source{file.scope.file_index, node} || info.constrained) return false;
            const auto key = context.template_key(*id);
            const auto found = families.find(key);
            if (found == families.end() || records.contains(key)) return false;
            const auto& group = found->second;
            if (!group.primary || group.primary->declaration.id != *id ||
                !group.overloads.empty() || !group.specializations.empty() || !context.function_overloads(*id).empty()) return false;
            const auto published = context.functions.find(context[*id].name);
            if (published == context.functions.end() || published->second != *id) return false;
            // IDs and linkage suffixes will be assigned in the new call
            // order. No surviving family may reference any of these slots.
            for (const auto& instance : group.instances) {
                if (instance.id.file_index != file.scope.file_index || !file.function_arguments.contains(instance.id.index)) return false;
                const auto linkage = context.functions.find(context[instance.id].name);
                if (linkage == context.functions.end() || linkage->second != instance.id) return false;
                context.functions.erase(linkage);
                ++released;
            }
            context.functions.erase(published);
            families.erase(found);
        }
        if (released != file.function_arguments.size() || released > count) return false;
        if (selections && released) {
            const auto index = file.scope.file_index;
            std::erase_if(selections->owners, [&](const auto& entry) {
                return entry.first.first == index || entry.second.file_index == index;
            });
        }
        count -= released;
        return true;
    }

    bool template_registry::release_records(std::size_t first) {
        auto& types = context.declarations.native_types;
        if (first > types.size() || types.size() - first > count) return false;
        while (types.size() > first) {
            const auto type = static_cast<type_symbol>(first_struct_type + types.size() - 1);
            const auto& record = types.back();
            // Nested requests publish their type IDs before resolving fields.
            // Reversing that order also unwinds each family's lookup table.
            const auto group = records.find(std::string_view(record.name).substr(0, record.name.find('<')));
            if (group == records.end() || group->second.records.empty() || group->second.records.back().second != type) return false;
            group->second.records.pop_back();
            context.files[record.file_index].record_arguments.erase(type);
            types.pop_back();
            --count;
        }
        return true;
    }

    std::string template_registry::applied_name(const std::string& name, const arguments& actual, std::size_t slot) const {
        // An argument repeated in a nested specialization can double the
        // spelling at each step, well before the instance or depth limit.
        // Reject the application instead of truncating its type identity.
        constexpr std::size_t max_name_bytes = 64 * 1024;
        auto result = name + "<";
        for (std::size_t i = 0; i < actual.size(); ++i) {
            const auto& arg = actual[i];
            if (i) result += ", ";
            if (arg.read_only && !is_pointer(arg.type)) result += "view ";
            if (std::holds_alternative<std::monostate>(arg.value))
                result += arg.scalar ? context.declarations.scalars[*arg.scalar].name : context.declarations.spelling(arg.type);
            else if (auto flag = std::get_if<bool>(&arg.value)) result += *flag ? "true" : "false";
            else if (auto f = std::get_if<float>(&arg.value)) result += floating_literal(*f);
            else if (auto real_value = std::get_if<double>(&arg.value)) result += floating_literal(*real_value);
            else if (auto text = std::get_if<constant_string>(&arg.value)) result += "\"" + **text + "\"";
            else if (is_integer(arg.type)) result += decimal(arg.value);
            else result += context.declarations.spelling(arg.type) + "#" + std::to_string(slot);
            if (arg.read_only && is_pointer(arg.type)) result += " view";
            if (result.size() >= max_name_bytes) return {};
        }
        result += ">";
        return result;
    }

    static bound_expression trial_call(const file_semantics& owner, call_expression call, symbol_id callee, auto input, auto check) {
        // Give the ordinary template deduction engine a private argument
        // list. It may annotate explicit type arguments and report errors.
        compilation_unit_result scratch{};
        scratch.scope = owner.file.scope;
        scratch.syntax.language = owner.file.syntax.language;
        file_semantics trial{ owner.context, scratch, owner.source };
        trial.templates = owner.templates;
        trial.mode = file_semantics::binding_mode::requirement;
        auto append = [&](node_id& id, bound_expression value) {
            scratch.syntax.tree.nodes.push_back(owner.file.syntax.tree[id]);
            id = node_id{ scratch.expressions.size() };
            scratch.expressions.emplace_back(std::move(value));
        };
        for (auto& arg : call.template_arguments) {
            const auto& syntax = owner.file.syntax.tree[arg].value;
            if (std::holds_alternative<name_expression>(syntax)) append(arg, {});
            else if (std::holds_alternative<literal_expression>(syntax)) append(arg, input(arg));
            else return {};
        }
        for (auto& arg : call.arguments) {
            auto value = input(arg);
            if (value.type == error) return {};
            append(arg, std::move(value));
        }
        std::vector<std::size_t> order;
        if (!trial.argument_order(call, callee, order, false)) return {};
        call.order_arguments(std::move(order));
        return check(trial, call);
    }

    // Each declaration or specialization contributes one result equation.
    // Join available exits with the same conversions as finish_result.
    // No trial binds a real body or evaluates a variable initializer.
    struct template_registry::result_inference {
        template_registry& registry;
        std::map<std::size_t, type_constraints::variable> aliases;
        const family* alias_template = nullptr;
        bool used_template = false;
        using key_type = std::pair<std::size_t, std::size_t>;
        type_constraints constraints;
        std::map<key_type, std::vector<std::pair<arguments, type_constraints::variable>>> results;
        std::size_t instances = 0;

        bound_expression solve(const file_semantics& owner, const substitutions& scope, node_id operand) {
            const auto root = constraints.add([&] { return expression(owner, scope, operand); });
            return constraints.solve(root);
        }

        bound_expression annotation(const file_semantics& owner, const substitutions& scope, source_span span) const {
            const auto name = path_name(span.text(owner.source));
            bool ambiguous = false;
            const auto type = resolve_annotation(owner, name, scope, ambiguous);
            if (ambiguous) return {};
            bound_expression result{ type.type };
            result.scalar = type.scalar;
            return result;
        }

        static std::optional<node_id> direct_operand(const syntax_tree& tree, const scalar_declaration& decl) {
            if (decl.reflected_operands.size() != 1) return {};
            const auto& root = tree[decl.reflected_operands.front()];
            const auto* layout = std::get_if<layout_expression>(&root.value);
            if (!layout || !layout->reflect || root.span.offset != decl.base.offset || root.span.length != decl.base.length) return {};
            auto operand = layout->operand;
            while (operand) {
                const auto* group = std::get_if<parenthesized_expression>(&tree[*operand].value);
                if (!group) break;
                operand = group->expression;
            }
            return operand;
        }

        type_constraints::variable alias_variable(std::size_t id) {
            if (const auto it = aliases.find(id); it != aliases.end()) return it->second;
            const auto slot = constraints.add([this, id]() -> bound_expression {
                const auto& declarations = registry.context.declarations;
                const auto& entry = declarations.scalars[id];
                if (entry.kind != scalar_kind::alias || !registry.owners.contains(entry.file_index)) return {};
                if (entry.base != error) {
                    bound_expression result{ entry.base };
                    result.scalar = entry.alias_of;
                    return result;
                }
                const auto& owner = registry.owners.at(entry.file_index)->semantics;
                const auto& tree = owner.file.syntax.tree;
                const auto& decl = std::get<scalar_declaration>(tree[node_id{ entry.node_index }].value);
                if (const auto operand = direct_operand(tree, decl)) return expression(owner, {}, *operand);
                const auto next = declarations.named_type(owner.file.scope, path_name(decl.base.text(owner.source)));
                return next ? constraints.read(alias_variable(*next)) : bound_expression{};
            });
            aliases.emplace(id, slot);
            return slot;
        }

        std::optional<bound_expression> declared_type(const file_semantics& owner, const substitutions& scope, source_span span) {
            auto result = annotation(owner, scope, span);
            if (result.type != error) return result;
            const auto name = path_name(span.text(owner.source));
            if (alias_template && name.contains('<') && name.ends_with('>')) {
                bool ambiguous = false;
                const auto found = owner.file.scope.lookup_type_path(registry.records, name.substr(0, name.find('<')), ambiguous);
                if (!ambiguous && found != registry.records.end() && &found->second == alias_template) {
                    used_template = true;
                    return std::nullopt;
                }
            }
            const auto& declarations = owner.context.declarations;
            const auto id = declarations.named_type(owner.file.scope, name);
            if (!id || declarations.scalars[*id].kind != scalar_kind::alias) return result;
            const auto slot = alias_variable(*id);
            result = constraints.read(slot);
            if (result.type == error && constraints.allow_body_or_defer(slot)) return std::nullopt;
            return result;
        }

        bound_expression variable(const file_semantics& owner, const substitutions& scope, const variable_declaration& var) {
            if (var.type) {
                if (auto declared = declared_type(owner, scope, *var.type)) return *declared;
            }
            return expression(owner, scope, var.initializer);
        }

        bound_expression expression(const file_semantics& owner, const substitutions& scope, node_id node) {
            const auto& file = owner.file;
            if (const auto* value = file.expression_for(node); value && value->type != error) return *value;
            auto syntax = file.syntax.tree[node].value;
            if (auto* call = std::get_if<call_expression>(&syntax); call && call->method && !call->implicit_receiver && !call->arguments.empty())
                qualify_call(owner, scope, file.syntax.tree[call->arguments.front()].span, *call);
            if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return expression(owner, scope, group->expression);
            if (const auto* match = std::get_if<match_statement>(&syntax); match && match->form == match_form::value) {
                std::vector<bound_expression> arms;
                auto add = [&](node_id arm) {
                    auto value = expression(owner, scope, arm);
                    if (value.type != error && !value.noreturn) arms.push_back(std::move(value));
                };
                for (const auto& arm : match->arms) add(arm.body);
                if (match->fallback) add(*match->fallback);
                return arms.empty() ? bound_expression{} : owner.common_return_type(arms);
            }
            if (std::holds_alternative<name_expression>(syntax)) {
                const auto name = file.syntax.tree[node].span.text(owner.source);
                if (auto value = scope.values.find(name); value != scope.values.end()) return value->second;
                auto& variables = registry.index_declarations().variables;
                bool ambiguous = false;
                const auto found = file.scope.lookup(variables, name, ambiguous);
                if (!ambiguous && found != variables.end() && found->second.size() == 1) {
                    const auto& target = found->second.front();
                    const auto& source = target.file->semantics;
                    const auto& var = std::get<variable_declaration>(source.file.syntax.tree[target.member.root].value);
                    if (&source.file != &file && !(var.requires_constant && var.keyword == token_kind::val_keyword)) return {};
                    return declaration(source, target.member.root, {});
                }
            }
            if (const auto* call = std::get_if<call_expression>(&syntax); call && !call->method && !call->invoke_value && call->instruction == instruction_kind::none) {
                if (const auto id = file.symbol_for(node); id && std::holds_alternative<function_symbol>(owner.context[*id].value))
                    return function(*id);
                // Before publication there is no selected symbol. Only follow
                // an unambiguous declaration. Real overload resolution and
                // argument checking still run after the alias is available.
                const auto name = path_name(call->name.text(owner.source));
                auto& functions = registry.index_declarations().functions;
                bool ambiguous = false;
                const auto found = file.scope.lookup_function(functions, name, ambiguous);
                if (!ambiguous && found != functions.end()) {
                    const auto* target = found->second.size() == 1 ? &found->second.front() : select_inputs(owner, scope, *call, found->second);
                    if (!target) return {};
                    const auto& callee = target->file->semantics;
                    const auto root = target->member.root;
                    const auto& fn = std::get<function_declaration>(callee.file.syntax.tree[root].value);
                    if (fn.patterns.empty()) return declaration(callee, root, {});
                    return specialization(owner, scope, *call, name);
                }
            }
            return bind_initializer(owner, std::nullopt, scope, node, nullptr, nullptr, true);
        }

        const indexed_declaration* select_inputs(const file_semantics& owner, const substitutions& scope, const call_expression& call, const std::vector<indexed_declaration>& candidates) {
            std::vector<bound_expression> inputs;
            for (const auto arg : call.arguments) {
                auto value = expression(owner, scope, arg);
                if (value.type == error) return nullptr;
                inputs.push_back(std::move(value));
            }
            std::vector<signature_input> signatures;
            std::vector<const indexed_declaration*> ordinary;
            const indexed_declaration* generic = nullptr;
            for (const auto& item : candidates) {
                const auto& callee = item.file->semantics;
                const auto& fn = std::get<function_declaration>(callee.file.syntax.tree[item.member.root].value);
                if (!fn.patterns.empty()) {
                    generic = &item;
                    continue;
                }
                if (!call.template_arguments.empty()) continue;
                ordinary.push_back(&item);
                auto& candidate = signatures.emplace_back(callee.source, fn.parameters);
                for (const auto& param : candidate.parameters)
                    candidate.types.push_back(annotation(callee, {}, param.type).type);
            }
            const auto selected = select_input_signature(owner, call, inputs, signatures);
            return selected ? ordinary[*selected] : ordinary.empty() ? generic : nullptr;
        }

        bound_expression specialization(const file_semantics& owner, const substitutions& scope, call_expression call, const std::string& name) {
            if (!registry.prepare_alias_call(owner.file.scope, name)) return {};
            bool ambiguous = false;
            auto family = owner.file.scope.lookup_function(registry.families, name, ambiguous);
            if (ambiguous || family == registry.families.end() || !family->second.primary) return {};

            auto input = [&](node_id arg) { return expression(owner, scope, arg); };
            return trial_call(owner, std::move(call), family->second.primary->declaration.id, input, [&](file_semantics& trial, const call_expression& request) -> bound_expression {
                const auto actual = registry.deduce(trial, request, *family->second.primary, &scope);
                const auto* selected = actual ? registry.select(family->second, *actual) : nullptr;
                substitutions captured;
                if (!selected || !registry.matches(selected->patterns, *actual, &captured)) return {};
                const auto& origin = selected->declaration;
                return declaration(origin.owner->semantics, origin.range.root, std::move(captured), *actual);
            });
        }

        void collect(const file_semantics& owner, substitutions& scope, node_id node, std::vector<bound_expression>& exits) {
            auto syntax = owner.file.syntax.tree[node].value;
            if (const auto* jump = std::get_if<return_statement>(&syntax)) {
                auto value = jump->expression ? expression(owner, scope, *jump->expression) : bound_expression{ void_type };
                if (value.type != error && !value.noreturn) exits.push_back(std::move(value));
            } else if (const auto* block = std::get_if<block_statement>(&syntax)) {
                auto locals = scope;
                for (auto statement : block->statements) collect(owner, locals, statement, exits);
            } else if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                auto value = variable(owner, scope, *var);
                value.constant = {};
                scope.values.insert_or_assign(std::string(var->name.text(owner.source)), std::move(value));
            } else if (const auto* branch = std::get_if<if_statement>(&syntax); branch && branch->constant_begin) {
                // Do not infer from an unselected compile-time branch.
                return;
            } else if (!std::holds_alternative<lambda_expression>(syntax)) {
                visit_children(syntax, [&](node_id& child) { if (child.index < node.index) collect(owner, scope, child, exits); });
            }
        }

        bound_expression declaration(const file_semantics& owner, node_id root, substitutions scope, const arguments& actual = {}) {
            auto& instances_for_decl = results[{ owner.file.scope.file_index, root.index }];
            for (const auto& [args, variable] : instances_for_decl)
                if (args == actual) return constraints.read(variable);
            // Match the specialization budget, independently of chain depth.
            if (!actual.empty() && ++instances > specialization_limits.total) return {};
            const auto variable = constraints.add([this, &owner, root, scope = std::move(scope)] {
                return infer_declaration(owner, root, scope);
            });
            instances_for_decl.emplace_back(actual, variable);
            return constraints.read(variable);
        }

        bound_expression infer_declaration(const file_semantics& owner, node_id root, substitutions scope) {
            const auto syntax = owner.file.syntax.tree[root].value;
            if (const auto* var = std::get_if<variable_declaration>(&syntax)) return variable(owner, scope, *var);
            const auto& fn = std::get<function_declaration>(syntax);
            if (fn.return_type) {
                if (auto result = declared_type(owner, scope, *fn.return_type)) return *result;
            }
            if (!fn.body()) return {};
            for (const auto& param : fn.parameters) {
                const auto name = param.name.text(owner.source);
                if (scope.values.contains(name)) continue;
                const auto type = parameter_type_name(param, owner.source);
                bool ambiguous = false;
                bound_expression value{ scope.resolve(owner, type, ambiguous) };
                value.scalar = scope.scalar(owner, type);
                scope.values.emplace(name, std::move(value));
            }
            std::vector<bound_expression> exits;
            collect(owner, scope, *fn.body(), exits);
            return exits.empty() ? bound_expression{} : owner.common_return_type(exits);
        }

        bound_expression function(symbol_id id) {
            const auto& symbol = registry.context[id];
            const auto& fn = std::get<function_symbol>(symbol.value);
            if (fn.return_type != error) {
                bound_expression result{ fn.return_type };
                result.scalar = symbol.scalar;
                return result;
            }
            if (!registry.owners.contains(id.file_index)) return {};
            substitutions scope;
            for (auto param : fn.parameters) {
                const auto& binding = registry.context[param];
                if (const auto* p = std::get_if<parameter_symbol>(&binding.value)) {
                    bound_expression value{ p->type };
                    value.scalar = binding.scalar;
                    scope.values.emplace(binding.name, std::move(value));
                }
            }
            return declaration(registry.owners.at(id.file_index)->semantics, fn.declaration, std::move(scope));
        }
    };

    bound_expression template_registry::infer_result(symbol_id id) {
        result_inference inference{ *this };
        const auto root = inference.constraints.add([&] { return inference.function(id); });
        return inference.constraints.solve(root);
    }

    type_argument template_registry::apply_type(family& group, const std::string& name, arguments actual) {
        if (!group.primary->declaration.scalar) return { instantiate_record(group, name, std::move(actual)), {} };
        for (const auto& [key, result] : group.aliases) if (key == actual) return result;
        const type_argument invalid{ error, {} };
        if (specialization_limits.reached(count, group.aliases.size()) || record_depth >= 128) return invalid;
        const auto* selected = select(group, actual);
        substitutions captured;
        if (!selected || !matches(selected->patterns, actual, &captured)) return invalid;

        const auto& origin = selected->declaration;
        const auto& owner = origin.owner->semantics;
        const auto& decl = std::get<scalar_declaration>(owner.file.syntax.tree[origin.range.root].value);
        // Resolve the RHS in its declaring namespace. An unfinished entry
        // breaks recursive aliases without manufacturing a new record type.
        const auto slot = group.aliases.size();
        group.aliases.emplace_back(actual, invalid);
        ++record_depth;
        bool ambiguous = false;
        const auto operand = result_inference::direct_operand(owner.file.syntax.tree, decl);
        const bool direct_call = decl.kind == scalar_kind::alias && operand && std::holds_alternative<call_expression>(owner.file.syntax.tree[*operand].value);
        auto result = resolve_alias(owner, decl, captured, ambiguous);
        if (direct_call && result.type == error && !ambiguous) {
            // Only this application is provisional. Substitution of the
            // selected signature must reproduce the same type and range.
            result_inference inference{ *this, {}, &group };
            const auto value = inference.solve(owner, captured, *operand);
            if (inference.used_template && value.type != error && value.type != reflection && value.type != null_pointer) {
                group.aliases[slot].second = { value.type, value.scalar };
                const auto& current = std::get<scalar_declaration>(owner.file.syntax.tree[origin.range.root].value);
                result = resolve_alias(owner, current, captured, ambiguous);
                if (result != group.aliases[slot].second) result = invalid;
            }
        }
        --record_depth;
        const auto& completed = std::get<scalar_declaration>(owner.file.syntax.tree[origin.range.root].value);
        if (result.type == error || ambiguous || (completed.kind != scalar_kind::alias && result.scalar)) {
            group.aliases.erase(group.aliases.begin() + slot);
            return invalid;
        }
        if (completed.kind != scalar_kind::alias) {
            auto spelling = applied_name(name, actual, slot);
            if (spelling.empty()) {
                group.aliases.erase(group.aliases.begin() + slot);
                diagnose(owner.file, completed.name, msg::template_limit, name);
                return invalid;
            }
            auto& scalars = context.declarations.scalars;
            const auto index = scalars.size();
            scalars.push_back({ std::move(spelling), result.type, completed.kind, completed.lower, completed.upper, origin.id.file_index, origin.range.root.index });
            for (const auto& arg : actual) scalars.back().type_arguments.push_back({ arg.type, arg.scalar, arg.value, arg.read_only });
            if (completed.kind == scalar_kind::distinct) result.type = distinct_type(index);
            else result.scalar = index;
        }
        ++count;
        group.aliases[slot].second = result;
        return result;
    }

    type_symbol template_registry::instantiate_record(family& group, const std::string& name, arguments actual) {
        for (const auto& [key, type] : group.records) if (actual == key) return type;
        if (specialization_limits.reached(count, group.records.size()) || record_depth >= 128) return error;
        const auto* selected = select(group, actual);
        if (!selected) return error;
        substitutions captured;
        if (!matches(selected->patterns, actual, &captured)) return error;
        const auto& origin = selected->declaration;
        const auto& owner = origin.owner->semantics;
        std::optional<float_format> binary_format;
        const auto role = owner.file.operation(origin.name, "library_type");
        if (role == "binary_float") {
            if (actual.size() != 2) return error;
            const auto* width = std::get_if<std::int32_t>(&actual[0].value);
            const auto* exponent = std::get_if<std::int32_t>(&actual[1].value);
            if (!width || !exponent) return error;
            binary_format = float_format{*width, *exponent};
            if (!binary_format->supported() || binary_format->builtin() != error) return error;
        }
        const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[origin.range.root].value);
        const auto slot = group.records.size();
        auto spelling = applied_name(name, actual, slot);
        if (spelling.empty()) {
            diagnose(owner.file, decl.name, msg::template_limit, name);
            return error;
        }
        // Binding bases, method signatures and interface witnesses can all
        // instantiate further records, even after field layout has finished.
        struct depth_guard {
            std::size_t& depth;
            ~depth_guard() { --depth; }
        } guard{record_depth};
        ++count;
        ++record_depth;
        native_type record{ std::move(spelling), origin.id.file_index, origin.range.root.index, {} };
        // Only a trusted class declaration can describe runtime-owned storage.
        if (decl.is_class) record.frame = frame_for(owner.file, decl.name);
        record.cpp_object = context.c_calls.cpp_binding_file == origin.id.file_index && decl.is_class && decl.fields;
        record.binary_format = binary_format;
        record.implicit_copy = decl.implicit_copy;
        record.copy = decl.copy;
        record.move = decl.move;
        record.explicit_copy = decl.explicit_copy;
        record.has_destructor = decl.has_destructor;
        record.field_initializers = decl.field_initializers;
        record.abstract = decl.abstract;
        record.final_ = decl.final_;
        record.polymorphic = decl.polymorphic;
        record.is_interface = decl.is_interface;
        if (decl.enum_owner.length) {
            record.enum_owner = qualify(owner.file.scope.name, decl.enum_owner.text(owner.source));
            record.variant_index = decl.variant_index;
            record.enum_parameters = decl.enum_parameters;
        }
        if (record.is_interface)
            for (const auto& parameter : decl.patterns) record.variances.push_back(parameter.direction);
        for (const auto& arg : actual) record.type_arguments.push_back({ arg.type, arg.scalar, arg.value, arg.read_only });
        // Publish identity before resolving fields. A pointer can name this
        // incomplete instance, but embedding it by value would require its size.
        const auto index = context.declarations.native_types.size();
        const auto base = decl.is_class ? first_class_type : first_struct_type;
        const auto instance = static_cast<type_symbol>(base + index);
        group.records.emplace_back(actual, instance);
        context.declarations.native_types.push_back(record);
        context.declarations.native_types.back().incomplete = true;
        bool valid = true;
        std::set<std::string_view> names;
        for (const auto& field : *decl.fields) {
            bool ambiguous = false;
            const auto spelling = path_name(field.type.text(owner.source));
            const auto annotation = !field.type.length && field.initializer ? type_argument{ immediate_field(owner, *field.initializer), {} }
                                                                            : resolve_annotation(owner, spelling, captured, ambiguous);
            const auto type = annotation.type;
            const auto element = inline_element(type);
            const auto local = field.name.length ? field.name.text(owner.source) : std::string_view("it");
            const bool pending_field = type == error && !field.type.length && field.initializer;
            if (!names.insert(local).second || annotation.scalar ||
                (!pending_field && !field_type(type, decl.is_class)) ||
                (!decl.is_class && is_struct_type(element) && !reference_field(field.access) && !context.declarations.erased(element) &&
                 !context.declarations.incomplete(element) && context.declarations.native_definition(element).fields.empty() &&
                 !context.declarations.is_variant(element) && !context.declarations.native_definition(element).hierarchy())) {
                valid = false;
                break;
            }
            record.fields.emplace_back(local, type);
            record.visibility.push_back(field.visibility);
            record.access.push_back(annotation.read_only ? field_access::val : field.access);
        }
        for (const auto& variant : decl.variants) {
            const auto local = std::string(variant.name.text(owner.source));
            const auto member = qualify(name, local);
            type_symbol type = error;
            if (variant.type_parameters.empty()) {
                if (const auto it = context.declarations.types.find(member); it != context.declarations.types.end()) type = it->second;
            } else if (const auto it = records.find(member); it != records.end()) {
                arguments args;
                for (const auto i : variant.type_parameters) if (i < actual.size()) args.push_back(actual[i]);
                type = instantiate_record(it->second, it->first, std::move(args));
            }
            valid &= type != error;
            record.variants.emplace_back(local, variant.arity);
            record.fields.emplace_back("$" + local, type);
            record.access.push_back(field_access::val);
            record.visibility.push_back(member_visibility::private_);
        }
        if (valid && !decl.is_class) {
            // A template argument can mention the enclosing instance across a
            // pointer edge. Reject only cycles in the actual storage graph.
            std::vector<type_symbol> pending;
            std::set<type_symbol> seen;
            auto include = [&](const native_type& value) {
                if (is_struct_type(value.base)) pending.push_back(value.base);
                for (std::size_t i = 0; i < value.fields.size(); ++i) pending.push_back(value.storage_type(i));
            };
            include(record);
            while (!pending.empty()) {
                auto element = pending.back();
                pending.pop_back();
                element = inline_element(element);
                if (!is_struct_type(element) || !seen.insert(element).second) continue;
                if (element == instance) {
                    valid = false;
                    diagnose(owner.file, decl.name, msg::native_cycle, record.name);
                    break;
                }
                include(context.declarations.native_definition(element));
            }
        }
        if (record.cpp_object) {
            // The C++ bridge copies scalars and UTF-8 strings. Proxies, views
            // and nonstandard integer widths have no adapter ABI.
            for (const auto& arg : actual) {
                const auto width = integer_width(arg.type);
                valid &= !arg.read_only && !arg.scalar && (is_floating(arg.type) || arg.type == char8 || arg.type == string ||
                    (is_integer(arg.type) && !is_character(arg.type) &&
                        (width == 8 || width == 16 || width == 32 || width == 64)));
            }
        }
        if (role == "contiguous_view" && !decl.is_class) {
            valid &= actual.size() == 1 && actual.front().type != void_type &&
                record.fields.size() == 2 &&
                record.fields[0].second == pointer_to(actual.front().type, actual.front().read_only) &&
                record.fields[1].second == usize_type && record.access[0] == field_access::val && record.access[1] == field_access::val;
            if (valid) record.span_pointer = record.fields.front().second;
        }
        if (!valid) {
            group.records[slot].second = error;
            return error;
        }
        declare_projected_members(record, decl, owner.source);
        context.declarations.native_types[index] = std::move(record);
        owner.file.record_arguments.emplace(instance, context.declarations.native_definition(instance).type_arguments);
        if (!decl.interfaces.empty()) resolve_bases(origin.owner->semantics, captured, decl, instance);
        if (!decl.mapped_fields.empty() || std::ranges::any_of(context.declarations.native_definition(instance).fields, [](const auto& field) { return field.second == error; })) {
            if (can_bind_initializers) {
                if (!infer_fields(instance, captured, true)) {
                    group.records[slot].second = error;
                    return error;
                }
            } else deferred_initializers.emplace(instance, captured);
        }
        if (published) {
            bind_hierarchy(instance);
            apply_extensions(instance);
            validate_extensions(instance);
            validate_implementations(instance);
        }
        return instance;
    }

    std::string template_registry::extension_name(definition& origin, const function_declaration& fn) {
        auto& owner = origin.owner->semantics;
        auto& file = owner.file;
        const auto member = method_name(fn, owner.source);
        for (const auto& block : file.syntax.tree.extensions)
            if (block.receiver.offset == fn.owner.offset) origin.extension = &block;
        const auto receiver = path_name(fn.owner.text(owner.source));
        const auto open = receiver.find('<');
        bool ambiguous = false;
        if (open == receiver.npos) {
            const auto type = context.declarations.resolve(file.scope, receiver, ambiguous);
            if (type != error) return extension_key(member, type, context.declarations.scalar(file.scope, receiver));
            for (const auto& pattern : fn.patterns) {
                if (!ambiguous && !pattern.pack && !pattern.value_parameter && pattern.spelling.text(owner.source) == receiver)
                    return extension_key(member);
            }
        } else {
            auto base = file.scope.lookup_type_path(records, receiver.substr(0, open), ambiguous);
            if (base != records.end() && base->second.primary) {
                const auto count = base->second.primary->patterns.size();
                if (!fn.patterns.empty() && receiver.ends_with('>')) {
                    auto list = std::string_view(receiver).substr(open + 1, receiver.size() - open - 2);
                    std::size_t deduced = 0;
                    std::map<std::size_t, template_argument> fixed;
                    for (std::size_t i = 0; i < count && !list.empty(); ++i) {
                        auto part = next_argument(list);
                        if (part.empty()) break;
                        if (deduced < fn.patterns.size() && part == path_name(fn.patterns[deduced].spelling.text(owner.source))) {
                            ++deduced;
                            continue;
                        }
                        if (base->second.primary->patterns[i].type != error) break;
                        const bool view = type_access(part, nullptr) || context.declarations.read_only_alias(file.scope, part);
                        type_argument arg{ error, {} };
                        if (part.contains('<')) arg.type = record_type(owner, part, nullptr, ambiguous, &arg);
                        else arg = { context.declarations.resolve(file.scope, part, ambiguous), context.declarations.scalar(file.scope, part) };
                        if (ambiguous || arg.type == error) break;
                        fixed.emplace(i, template_argument{ arg.type, arg.scalar, {}, view || arg.read_only });
                    }
                    const auto supplied = deduced + fixed.size();
                    if (deduced && list.empty() && (supplied == count || (origin.extension && supplied < count &&
                        !base->second.primary->patterns[supplied].default_type.empty()))) {
                        origin.receiver_defaults = count - supplied;
                        origin.receiver_arguments = deduced;
                        origin.fixed_receiver_types = std::move(fixed);
                        return extension_key(member, base->first);
                    }
                }
                const auto type = record_type(owner, receiver, nullptr, ambiguous);
                if (type != error) return extension_key(member, type, {});
            }
        }
        diagnose(file, fn.owner, ambiguous ? msg::ambiguous_name : msg::unknown_type, receiver);
        return {};
    }

    void template_registry::collect(std::size_t index, file_binding& binding) {
        owners[index] = &binding;
        binding.semantics.templates = this;
        collect_functions(index, binding, binding.template_members);
    }

    void template_registry::collect_functions(std::size_t index, file_binding& binding, std::span<const member_range> members) {
        auto& semantics = binding.semantics;
        auto& file = semantics.file;
        if (members.empty()) return;
        auto count = members.size();
        for (const auto range : members)
            count += std::get<function_declaration>(file.syntax.tree[range.root].value).parameters.size();
        file.symbols.reserve(file.symbols.size() + count);
        for (const auto range : members) {
            if (file.symbol_for(range.root)) continue;
            const auto& fn = std::get<function_declaration>(file.syntax.tree[range.root].value);
            const auto local = fn.name.text(semantics.source);
            auto name = qualify(file.scope.name, local);
            const symbol_id id{ index, file.symbols.size() };
            definition origin{ id, &binding, range, fn.name };
            if (fn.interface_default) {
                name = method_key(qualify(file.scope.name, fn.owner.text(semantics.source)), local);
            } else if (fn.overloaded_operator != token_kind::bad_token) {
                name = qualify(file.scope.name, operator_key(fn.overloaded_operator, fn.parameters.size()));
                if (fn.owner.length) name += "$member$" + std::string(fn.owner.text(semantics.source));
            } else if (fn.extension) {
                auto key = extension_name(origin, fn);
                if (key.empty()) continue;
                name = qualify(file.scope.name, key);
            } else if (fn.owner.length) {
                name = method_key(qualify(file.scope.name, fn.owner_name(semantics.source)), method_name(fn, semantics.source));
            }
            if (fn.contracts.file_private) name = private_name(name, index);
            file.bindings.emplace(range.root.index, id);
            file.symbols.push_back({ name, fn.name, function_symbol{ range.root, error, {} } });
            function_symbol signature{ range.root, error, {} };
            const bool owner_parameters = fn.owner.length && !fn.extension && !fn.interface_default && !fn.method_template();
            if (fn.interface_default) signature.member_signature = "$default";
            else if (fn.method_template()) signature.member_signature = "$generic";
            signature.parameters.reserve(fn.parameters.size());
            bool has_defaults = false;
            for (const auto& p : fn.parameters) {
                has_defaults |= p.default_value.has_value();
                if (owner_parameters && fn.overloaded_operator == token_kind::bad_token && p.name.length) {
                    const auto type = parameter_type_name(p, semantics.source);
                    signature.member_signature += "$p" + std::to_string(type.size()) + "_" + type;
                }
                signature.parameters.push_back({ index, file.symbols.size() });
                file.symbols.push_back({ fn.has_receiver() && !p.name.length ? "this" : std::string(p.name.text(semantics.source)), p.name,
                                         parameter_symbol{ id, error, p.requires_constant, p.borrow, false, {}, false, false, p.reference } });
            }
            signature.variadic = !fn.parameters.empty() && fn.parameters.back().pack;
            file.symbols[id.index].value = std::move(signature);
            if (has_defaults) semantics.bind_defaults(id);

            // Interface lookup supplies the implicit receiver separately.
            add_definition(origin, std::span(fn.patterns).subspan(fn.interface_default ? 1 : 0), fn.parameters);
        }
    }

    // Different primary methods or operators may have the same spelling
    // and arity. Normalize their parameter names before comparing signatures.
    // For specialization lookup, substitute the written arguments instead.
    std::string template_registry::deduction_signature(const candidate& form, const candidate* specialization) const {
        const auto& fn = context.function_syntax(form.declaration.id);
        const auto source = form.declaration.owner->semantics.source;
        std::string signature;
        auto append = [&](std::string type) {
            if (!specialization) type = substitute_pattern_names(type, form.patterns, pattern_index);
            else if (specialization != &form) {
                const auto& spec = context.function_syntax(specialization->declaration.id);
                const auto text = specialization->declaration.owner->semantics.source;
                const auto patterns = std::span(spec.patterns).subspan(spec.interface_default ? 1 : 0);
                type = substitute_pattern_names(type, form.patterns, [&](std::size_t i) { return path_name(patterns[i].spelling.text(text)); });
            }
            signature += "$p" + std::to_string(type.size()) + "_" + type;
        };
        const bool is_operator = fn.overloaded_operator != token_kind::bad_token;
        if (fn.overloaded_operator == token_kind::index_get && fn.has_receiver() && fn.receiver_access != borrow_kind::none)
            signature += fn.receiver_access == borrow_kind::mut ? "$mut_this" : "$view_this";
        if (!specialization && !is_operator) {
            for (const auto& parameter : form.patterns) {
                signature += "$t" + std::to_string(static_cast<std::size_t>(parameter.type)) + (parameter.pack ? "..." : "");
                if (parameter.record_template.arity) signature += "$c" + std::to_string(parameter.record_template.arity);
            }
        }
        for (const auto& input : fn.parameters) {
            if (is_operator && input.reference) signature += input.borrow == borrow_kind::mut ? "$mutref" : "$ref";
            if (input.pack) signature += "$pack";
            if (input.deferred) {
                signature += "$defer";
                append(path_name(input.type.text(source)));
            } else append(parameter_type_name(input, source));
        }
        if (fn.overloaded_operator == token_kind::conversion_operator && fn.return_type) append(path_name(fn.return_type->text(source)));
        return signature;
    }

    void template_registry::associate_specializations() {
        for (auto& spec : pending_specializations) {
            const auto& name = context[spec.declaration.id].name;
            const auto signature = deduction_signature(spec, &spec);
            const auto& declaration = context.function_syntax(spec.declaration.id);
            std::vector<family*> candidates;
            for (auto it = families.lower_bound(name); it != families.end() && it->first.starts_with(name); ++it) {
                const auto& primary = it->second.primary;
                if (!primary || context[primary->declaration.id].name != name) continue;
                const auto& fn = context.function_syntax(primary->declaration.id);
                if (fn.interface_default != declaration.interface_default || fn.method_template() != declaration.method_template()) continue;
                candidates.push_back(&it->second);
            }
            if (candidates.size() > 1) std::erase_if(candidates, [&](const family* group) {
                return group->primary->patterns.size() != spec.patterns.size() || deduction_signature(*group->primary, &spec) != signature;
            });
            if (candidates.size() != 1) {
                auto& owner = spec.declaration.owner->semantics;
                diagnose(owner.file, spec.declaration.name, candidates.empty() ? msg::template_primary : msg::template_ambiguous, spec.declaration.name.text(owner.source));
                continue;
            }
            candidates.front()->specializations.push_back(std::move(spec));
        }
        pending_specializations.clear();
    }

    std::string template_registry::inherited_signature(type_symbol receiver, symbol_id method) const {
        const auto& fn = context.function_syntax(method);
        std::string signature;
        if (fn.patterns.empty()) {
            const auto& parameters = std::get<function_symbol>(context[method].value).parameters;
            for (auto id : std::span(parameters).subspan(fn.has_receiver())) {
                const auto& param = context[id];
                signature += ":";
                signature += param.scalar ? context.declarations.scalars[*param.scalar].name :
                    context.declarations.spelling(std::get<parameter_symbol>(param.value).type);
            }
            return signature;
        }
        const auto& form = *families.at(context.template_key(method)).primary;
        const auto& owner = form.declaration.owner->semantics;
        const auto instance = context.declaring_receiver(receiver, method);
        const auto& args = context.declarations.native_definition(instance).type_arguments;
        // Alpha-rename method parameters, but substitute the arguments fixed
        // by the base specialization before comparing explicit inputs.
        for (const auto& p : std::span(form.patterns).subspan(std::min(args.size(), form.patterns.size()))) {
            signature += "$" + std::to_string(static_cast<std::size_t>(p.type)) + (p.pack ? "..." : "");
            if (p.record_template.arity) signature += "$c" + std::to_string(p.record_template.arity);
        }
        for (const auto& p : std::span(fn.parameters).subspan(fn.has_receiver())) {
            signature += ":";
            signature += substitute_pattern_names(parameter_type_name(p, owner.source), form.patterns, [&](std::size_t i) {
                if (i >= args.size()) return pattern_index(i - args.size());
                const auto& arg = args[i];
                if (!std::holds_alternative<std::monostate>(arg.value)) return decimal(arg.value);
                return arg.scalar ? context.declarations.scalars[*arg.scalar].name : context.declarations.spelling(arg.type);
            });
        }
        return signature;
    }

    bool template_registry::same_signature(const candidate& a, const candidate& b) {
        const auto& context = a.declaration.owner->semantics.context;
        const auto& left = context.function_syntax(a.declaration.id);
        const auto& right = context.function_syntax(b.declaration.id);
        auto normalize = [](const candidate& form, const parameter& p) {
            const auto text = parameter_type_name(p, form.declaration.owner->semantics.source);
            return substitute_pattern_names(text, form.patterns, pattern_index);
        };
        return std::ranges::equal(a.patterns, b.patterns, [](const pattern& x, const pattern& y) {
            return x.type == y.type && x.pack == y.pack && x.inferred == y.inferred &&
                   x.record_template.arity == y.record_template.arity;
        }) && std::ranges::equal(left.parameters, right.parameters, [&](const parameter& x, const parameter& y) {
            // Constraints select the overload by type before arguments are
            // bound. A value and a mut parameter deduce the same type.
            const bool same_passing = x.borrow == y.borrow || (!x.reference && !x.pack &&
                x.borrow != borrow_kind::view && y.borrow != borrow_kind::view);
            return same_passing && x.reference == y.reference && x.pack == y.pack && x.requires_constant == y.requires_constant &&
                   normalize(a, x) == normalize(b, y);
        });
    }

    bool template_registry::bind_parameter_constraint(file_semantics& owner, const template_pattern& parameter, candidate* target) {
        auto& file = owner.file;
        const auto name = path_name(parameter.spelling.text(owner.source));
        const auto annotation = path_name(parameter.annotation->text(owner.source));
        const auto open = annotation.find('<');
        const auto base = annotation.substr(0, open);
        bool ambiguous = false;
        if ((!target || !target->declaration.record) && deduction_for(owner).function_pattern(annotation)) {
            if (target) target->callable_bounds.emplace(name, annotation);
        } else if (file.scope.lookup(interfaces, base, ambiguous) != interfaces.end()) {
            if (target) target->interfaces.emplace_back(name, *parameter.annotation);
        } else if (open != annotation.npos && file.scope.lookup(concepts, base, ambiguous) != concepts.end()) {
            if (target) target->bounds.push_back(*parameter.annotation);
        } else {
            diagnose(file, *parameter.annotation, msg::expected_template_constraint, name, annotation);
            return false;
        }
        if (ambiguous) diagnose(file, *parameter.annotation, msg::ambiguous_name, base);
        return !ambiguous;
    }

    void template_registry::add_definition(definition origin, std::span<const template_pattern> patterns,
                                           std::span<const parameter> params) {
        auto& binding = *origin.owner;
        auto& semantics = binding.semantics;
        auto& file = semantics.file;
        const auto local = origin.record && !origin.scalar ? std::get<native_type_declaration>(file.syntax.tree[origin.range.root].value).local_name(semantics.source)
                                         : std::string(origin.name.text(semantics.source));
        candidate entry{ origin, {} };
        if (!origin.record) entry.constraint = context.function_syntax(origin.id).constraint;
        std::set<std::string, std::less<>> parameters;
        std::set<std::string, std::less<>> value_parameters;
        bool primary = true;
        const auto local_symbol = binding.globals.lookup(local);
        bool valid = !local_symbol || (!origin.record && (context.function_syntax(origin.id).owner.length ||
            std::holds_alternative<function_symbol>(context[*local_symbol].value)));
        for (const auto& syntax : patterns) {
            auto text = path_name(syntax.spelling.text(semantics.source));
            pattern item;
            item.pack = syntax.pack;
            if (origin.record && syntax.default_type) item.default_type = path_name(syntax.default_type->text(semantics.source));
            bool ambiguous = false;
            if (syntax.implicit) {
                item.parameter = implicit_parameter_key(syntax.spelling);
                for (std::size_t i = 0; i < params.size(); ++i)
                    if (params[i].deferred && params[i].name.offset == syntax.spelling.offset) item.deferred_parameter = i;
                parameters.insert(item.parameter);
            } else if (syntax.record_template_arity) {
                item.parameter = text.substr(0, text.find('<'));
                item.record_template.arity = syntax.record_template_arity;
                valid &= !item.parameter.empty() && !item.pack && item.parameter.find_first_of(".*[?(") == text.npos &&
                         parameters.insert(item.parameter).second;
            } else if (syntax.value_parameter) {
                item.parameter = text;
                value_parameters.insert(text);
                const auto spelling = path_name(syntax.annotation->text(semantics.source));
                item.inferred = spelling == "auto";
                item.type = item.inferred ? void_type :
                    spelling.contains('<') && !origin.record ? record_type(semantics, spelling, nullptr, ambiguous) :
                    context.declarations.resolve(file.scope, spelling, ambiguous);
                if (!item.inferred && !value_type(item.type)) {
                    diagnose(file, *syntax.annotation, ambiguous ? msg::ambiguous_name :
                             item.type == error ? msg::unknown_type : msg::template_value_type, spelling);
                    return;
                }
                valid &= parameters.insert(text).second &&
                    context.declarations.resolve(file.scope, text, ambiguous) == error && !ambiguous && !text.empty() &&
                    text.find_first_of(".*[(") == text.npos;
            } else if (syntax.annotation) {
                if (!bind_parameter_constraint(semantics, syntax, &entry)) return;
                valid &= !text.empty() && !item.pack && parameters.insert(text).second;
                item.parameter = text;
            } else if (syntax.integer_literal) {
                const auto literal = syntax.integer_literal->text(semantics.source);
                if (literal.empty()) {
                    valid = false;
                    break;
                }
                const auto number = bind_large_integer(literal);
                item.type = number.type;
                item.value = number.constant;
                if (auto* n = std::get_if<sized_integer>(&item.value)) {
                    if (syntax.negative && n->decimal != "0") n->decimal.insert(n->decimal.begin(), '-');
                } else valid = false;
                if (auto small = resize_integer(item.value, integer); !std::holds_alternative<std::monostate>(small)) {
                    item.type = integer;
                    item.value = small;
                }
                primary = false;
            } else if (const auto* number = std::get_if<float>(&syntax.literal)) {
                item.type = single;
                item.value = *number;
                primary = false;
            } else if (const auto* number = std::get_if<double>(&syntax.literal)) {
                item.type = real;
                item.value = *number;
                primary = false;
            } else if (const auto* bytes = std::get_if<std::string>(&syntax.literal)) {
                item.type = text.starts_with("U") ? string32 : text.starts_with("u") ? string16 : string;
                item.value = std::make_shared<const std::string>(*bytes);
                primary = false;
            } else if (const auto* c = std::get_if<character_value>(&syntax.literal)) {
                item.type = c->width == 8 ? char8 : c->width == 16 ? char16 : char32;
                item.value = sized_integer{ item.type, std::to_string(c->unit) };
                primary = false;
            } else if (auto value = enumerator(semantics, text); value.type != error) {
                item.type = value.type;
                item.value = value.constant;
                primary = false;
            } else if (text == "null") {
                item.type = null_pointer;
                item.value = static_address{};
                primary = false;
            } else if (text == "true" || text == "false") {
                item.type = boolean;
                item.value = text == "true";
                primary = false;
            } else {
                item.type = text.contains('<') && !origin.record ? record_type(semantics, text, nullptr, ambiguous)
                                                               : context.declarations.resolve(file.scope, text, ambiguous);
                if (item.type != error) {
                    item.scalar = context.declarations.scalar(file.scope, text);
                    primary = false;
                } else {
                    while (text.ends_with('*')) {
                        ++item.pointers;
                        text.pop_back();
                    }
                    valid &= !ambiguous && !text.empty() && !value_parameters.contains(text) && text.find_first_of(".*[?(<") == text.npos;
                    if (item.pointers) valid &= context.declarations.resolve(file.scope, text, ambiguous) == error && !ambiguous;
                    if (!parameters.insert(text).second || item.pointers) primary = false;
                    item.parameter = std::move(text);
                }
            }
            if (!item.default_type.empty() && (!primary || item.parameter.empty() || item.type != error || item.pack)) valid = false;
            if (item.pack && (item.parameter.empty() || item.pointers || &syntax != &patterns.back())) valid = false;
            entry.patterns.push_back(std::move(item));
        }
        for (const auto& p : params) {
            if (parameters.contains(p.name.text(semantics.source))) {
                diagnose(file, p.name, msg::template_shadow, p.name.text(semantics.source));
                return;
            }
            if (!p.pack) continue;
            const auto spelling = parameter_type_name(p, semantics.source);
            const auto open = spelling.find('<');
            const auto element = open != spelling.npos && spelling.ends_with('>') ?
                std::string_view(spelling).substr(open + 1, spelling.size() - open - 2) : std::string_view(spelling);
            if (entry.patterns.empty() || !entry.patterns.back().pack || entry.patterns.back().type != error ||
                element != entry.patterns.back().parameter || &p != &params.back()) {
                diagnose(file, p.type, msg::template_pack_type);
                return;
            }
        }
        if (!valid) {
            diagnose(file, origin.name, msg::template_pattern, local);
            return;
        }
        if (!origin.record) {
            const auto& fn = context.function_syntax(origin.id);
            const auto& inputs = std::get<function_symbol>(file.symbols[origin.id.index].value).parameters;
            // Resolve the pattern first. A concrete specialization spelling
            // such as <int> must not turn an ordinary int into a forwarder.
            if (!fn.resumable() && fn.constructor == constructor_kind::none && fn.machine_target.empty()) {
                for (std::size_t i = 0; i < params.size(); ++i) {
                    const auto& p = params[i];
                    if (p.borrow != borrow_kind::none || p.view_pack || p.reference || p.requires_constant || p.inline_block ||
                        p.move_parameter || p.value_parameter || p.deferred || p.primary_field || !p.name.length) continue;
                    const auto type = parameter_type_name(p, semantics.source);
                    const auto match = std::ranges::find(entry.patterns, type, &pattern::parameter);
                    if (match == entry.patterns.end() || match->type != error || match->record_template.arity) continue;
                    const auto slot = static_cast<std::size_t>(match - entry.patterns.begin());
                    if (fn.owner.length && !fn.extension && patterns[slot].spelling.offset < fn.name.offset) continue;
                    std::get<parameter_symbol>(file.symbols[inputs[i].index].value).forwarding_pattern = slot;
                }
            }
        }
        template_definition info{ { origin.id.file_index, origin.range.root.index }, {} };
        std::set<std::string_view> introduced;
        for (std::size_t i = 0; i < patterns.size(); ++i) {
            const auto& parameter = entry.patterns[i].parameter;
            if (patterns[i].implicit || parameter.empty() || !introduced.insert(parameter).second) continue;
            info.parameters.push_back({ patterns[i].spelling.offset, parameter.size() });
        }
        info.constrained = entry.constrained();
        file.template_definitions.emplace(origin.range.root.index, std::move(info));
        if (!origin.record && (!origin.fixed_receiver_types.empty() || context.function_syntax(origin.id).overloaded_operator != token_kind::bad_token ||
                               context.function_syntax(origin.id).method_template() || context.function_syntax(origin.id).interface_default)) {
            if (!primary) {
                pending_specializations.push_back(std::move(entry));
                return;
            }
            auto& symbol = std::get<function_symbol>(file.symbols[origin.id.index].value);
            if (context.function_syntax(origin.id).overloaded_operator != token_kind::bad_token) symbol.member_signature.clear();
            symbol.member_signature += deduction_signature(entry);
        }
        const auto name = origin.record ? qualify(file.scope.name, local) : context.template_key(origin.id);
        auto& group = (origin.record ? records : families)[name];
        if (!primary) group.specializations.push_back(std::move(entry));
        else if (!group.primary) group.primary = std::move(entry);
        else if (origin.record || (!entry.constrained() && !group.primary->constrained()))
            diagnose(file, origin.name, msg::duplicate_declaration, local);
        else {
            // A single deduction signature is shared by all constrained forms.
            if (!same_signature(*group.primary, entry)) {
                diagnose(file, origin.name, msg::constraint_signature, local);
                return;
            }
            if (!entry.constrained()) std::swap(*group.primary, entry);
            group.overloads.push_back(std::move(entry));
        }
    }

    void template_registry::publish() {
        alias_calls.reset();
        for (const auto& [name, group] : records) {
            if (!group.primary || !context.functions.contains(name)) continue;
            const auto& origin = group.primary->declaration;
            // A nullary factory can supply the otherwise undeducible type of
            // an alias, alongside a factory deducing T from a value.
            const auto factory = context.functions.at(name);
            if (origin.scalar == scalar_kind::alias && factory.file_index == origin.id.file_index) {
                const auto& fn = context.function_syntax(factory);
                if (fn.parameters.empty() && fn.return_type && path_name(fn.return_type->text(origin.owner->semantics.source)).starts_with(std::string(short_name(name)) + "<")) continue;
            }
            diagnose(origin.owner->semantics.file, origin.name, msg::duplicate_declaration, name);
        }
        associate_specializations();
        publish(families);
        published = true;
        std::vector<type_symbol> concrete;
        for (const auto& [name, type] : context.declarations.types)
            if (is_struct_type(type) || is_class_type(type)) concrete.push_back(type);
        for (const auto& [name, group] : records)
            for (const auto& [args, type] : group.records) if (type != error) concrete.push_back(type);
        for (auto type : concrete) bind_hierarchy(type);
        publish_extensions();
        for (auto type : concrete) validate_implementations(type);
    }

    template_registry::alias_lookup& template_registry::index_declarations() {
        if (!alias_calls) {
            auto& entries = alias_calls.emplace().functions;
            for (const auto& [index, binding] : owners) {
                const auto& owner = binding->semantics;
                const auto& tree = owner.file.syntax.tree;
                std::size_t first = 0;
                for (const auto root : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const member_range range{ first, root };
                    first = root.index + 1;
                    if (const auto* var = std::get_if<variable_declaration>(&tree[root].value)) {
                        alias_calls->variables[qualify(owner.file.scope.name, var->name.text(owner.source))].push_back({ binding, range });
                        continue;
                    }
                    const auto* fn = std::get_if<function_declaration>(&tree[root].value);
                    if (!fn || fn->template_origin || !fn->name.length || fn->has_receiver() || fn->owner.length ||
                        fn->overloaded_operator != token_kind::bad_token || !fn->machine_target.empty()) continue;
                    auto key = qualify(owner.file.scope.name, fn->name.text(owner.source));
                    if (fn->contracts.file_private) key = private_name(key, index);
                    entries[key].push_back({ binding, range });
                }
            }
        }
        return *alias_calls;
    }

    bool template_registry::prepare_alias_call(const namespace_scope& scope, std::string_view name) {
        if (published) return true;
        auto& lookup = index_declarations();
        bool ambiguous = false;
        const auto group = scope.lookup_function(lookup.functions, name, ambiguous);
        if (ambiguous) return false;
        if (group == lookup.functions.end() || lookup.declared.contains(group->first)) return true;
        // A back edge between deferred results needs only a signature.
        // Bodies are bound once the entire group has been declared.
        if (!lookup.resolving.insert(group->first).second) return true;
        // Do not select an overload until every signature is available. A
        // pending alias in a signature can become ready on the next pass.
        auto ready = [&] {
            for (const auto& [binding, range] : group->second) {
                const auto& owner = binding->semantics;
                const auto& tree = owner.file.syntax.tree;
                const auto& fn = std::get<function_declaration>(tree[range.root].value);
                auto known = [&](source_span span) {
                    bool conflict = false;
                    return substitutions{}.resolve(owner, path_name(span.text(owner.source)), conflict) != error && !conflict;
                };
                if (fn.patterns.empty()) {
                    if (fn.return_type && !known(*fn.return_type)) return false;
                    for (const auto& param : fn.parameters) if (!known(param.type)) return false;
                }
                // Evaluating a predicate needs the callees of its body even
                // when the predicate already declares a concrete result.
                if (!fn.deduce_result && fn.evaluation == evaluation_policy::ordinary) continue;
                for (auto i = range.first; i < range.root.index; ++i) {
                    const auto& syntax = tree.nodes[i].value;
                    if (const auto* local = std::get_if<variable_declaration>(&syntax); fn.deduce_result && local && local->type && !known(*local->type)) return false;
                    if (fn.deduce_result && std::holds_alternative<name_expression>(syntax)) {
                        const auto key = qualify(owner.file.scope.name, tree.nodes[i].span.text(owner.source));
                        if (const auto found = lookup.variables.find(key); found != lookup.variables.end()) {
                            for (const auto& value : found->second) {
                                if (value.file != binding) continue;
                                const auto& var = std::get<variable_declaration>(tree[value.member.root].value);
                                if (var.requires_constant && var.type && !known(*var.type)) return false;
                            }
                        }
                    }
                    const auto* call = std::get_if<call_expression>(&syntax);
                    if (!call || (call->method && !call->implicit_receiver) || call->instruction != instruction_kind::none) continue;
                    const auto callee = path_name(call->name.text(owner.source));
                    if (callee != name && !prepare_alias_call(owner.file.scope, callee)) return false;
                }
            }
            return true;
        }();
        lookup.resolving.erase(group->first);
        if (!ready) return false;
        for (const auto& [binding, range] : group->second) {
            auto& owner = binding->semantics;
            const auto& fn = std::get<function_declaration>(owner.file.syntax.tree[range.root].value);
            if (!fn.patterns.empty()) {
                collect_functions(owner.file.scope.file_index, *binding, { &range, 1 });
                continue;
            }
            if (!owner.file.symbol_for(range.root)) binding->declare_for_alias(range);
            if (const auto id = owner.file.symbol_for(range.root)) publish_functions(context, { &*id, 1 }, owner.source, false);
        }
        if (const auto it = families.find(group->first); it != families.end() && it->second.primary) {
            const auto& origin = it->second.primary->declaration;
            publish_functions(context, { &origin.id, 1 }, origin.owner->semantics.source, false);
        }
        lookup.declared.insert(group->first);
        return true;
    }

    void template_registry::publish_records(pending_types& pending) {
        validate_concepts();
        publish(records);
        // A base can depend on an alias, and a reflected alias can in turn
        // name a base. Publish ready parents before evaluating projections.
        const substitutions empty;
        std::vector<type_symbol> pending_parents;
        for (const auto& [name, type] : context.declarations.types) {
            if (!is_native_type(type)) continue;
            const auto& record = context.declarations.native_definition(type);
            if (!owners.contains(record.file_index) || record.object || record.name != name) continue;
            const auto& owner = owners.at(record.file_index)->semantics;
            const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[node_id{ record.node_index }].value);
            if (!decl.interfaces.empty()) pending_parents.push_back(type);
        }
        auto publish_parents = [&](bool defer_unresolved) {
            std::erase_if(pending_parents, [&](type_symbol type) {
                const auto& record = context.declarations.native_definition(type);
                auto& owner = owners.at(record.file_index)->semantics;
                const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[node_id{ record.node_index }].value);
                if (defer_unresolved) {
                    for (const auto bound : decl.interfaces) {
                        bool ambiguous = false;
                        if (empty.resolve(owner, path_name(bound.text(owner.source)), ambiguous) == error) return false;
                    }
                }
                resolve_bases(owner, empty, decl, type);
                return true;
            });
        };
        // Failures are provisional while another alias can still supply a signature.
        std::map<std::size_t, binding_diagnostic> alias_errors;
        std::map<std::size_t, substitutions> candidates;
        while (!pending.aliases.empty() || !pending.function_types.empty()) {
            alias_errors.clear();
            publish_parents(true);
            const auto signatures = std::erase_if(pending.function_types, [&](const auto& ref) {
                if (!ref.spelling.contains('<') || !owners.contains(ref.file_index)) return false;
                bool ambiguous = false;
                const auto type = empty.resolve(owners.at(ref.file_index)->semantics, ref.spelling, ambiguous);
                if (ambiguous || !is_function_pointer(type)) return false;
                context.declarations.publish_signature(pending, ref, type);
                return true;
            });
            const auto added = std::erase_if(pending.aliases, [&](const auto& alias) {
                const auto& ref = alias.second;
                if (!owners.contains(ref.file_index)) return false;
                auto& owner = owners.at(ref.file_index)->semantics;
                const node_id id{ context.declarations.scalars[alias.first].node_index };
                const auto& decl = std::get<scalar_declaration>(owner.file.syntax.tree[id].value);
                if (decl.reflected_operands.empty() && (!ref.target.contains('<') || function_type_spelling(ref.target))) return false;
                bool ambiguous = false;
                const auto reflected = !decl.reflected_operands.empty();
                const auto span = decl.base;
                binding_diagnostic issue{};
                const auto candidate = candidates.find(alias.first);
                const auto applied = resolve_alias(owner, decl, candidate == candidates.end() ? empty : candidate->second, ambiguous, &issue);
                const auto type = applied.type;
                if (type == error || ambiguous) {
                    if (reflected) {
                        if (issue.message.empty()) issue = { span, owner.file.syntax.language(msg::reflection_operation) };
                        alias_errors.emplace(alias.first, std::move(issue));
                    }
                    return false;
                }
                auto& entry = context.declarations.scalars[alias.first];
                if (candidate != candidates.end() && (type != entry.base || applied.scalar != entry.alias_of)) {
                    alias_errors.emplace(alias.first, binding_diagnostic{ span, owner.file.syntax.language(msg::unresolved_alias, entry.name) });
                    return false;
                }
                entry.base = type;
                entry.alias_of = applied.scalar;
                entry.read_only = applied.read_only || read_only_pointer(ref.target);
                context.declarations.types.at(entry.name) = type;
                return true;
            });
            if (!added && !signatures) {
                // Only a direct typeof equates its operand with the alias.
                // Projections and compound types cannot be inverted here.
                const auto before = candidates.size();
                result_inference inference{ *this };
                for (const auto& [id, ref] : pending.aliases) {
                    if (candidates.contains(id) || !owners.contains(ref.file_index)) continue;
                    const auto& owner = owners.at(ref.file_index)->semantics;
                    const auto& tree = owner.file.syntax.tree;
                    const auto& decl = std::get<scalar_declaration>(tree[node_id{ context.declarations.scalars[id].node_index }].value);
                    const auto direct = result_inference::direct_operand(tree, decl);
                    if (!direct) continue;
                    const auto operand = *direct;
                    const auto& syntax = tree[operand].value;
                    const bool variable = std::holds_alternative<name_expression>(syntax);
                    if (!variable && !std::holds_alternative<call_expression>(syntax)) continue;
                    const auto inferred = inference.constraints.solve(inference.alias_variable(id));
                    if (inferred.type == error || inferred.type == reflection || inferred.type == null_pointer) continue;
                    auto& scope = candidates[id];
                    if (variable) {
                        bound_expression value{ inferred.type };
                        value.scalar = inferred.scalar;
                        scope.values.emplace(tree[operand].span.text(owner.source), std::move(value));
                    }
                    auto& entry = context.declarations.scalars[id];
                    entry.base = inferred.type;
                    entry.alias_of = inferred.scalar;
                    context.declarations.types.at(entry.name) = inferred.type;
                }
                // Keep candidates pending until normal name lookup, overload
                // resolution and reflection confirm the proposed identities.
                if (before == candidates.size()) break;
            }
            context.declarations.resolve_types(pending);
        }
        for (auto& [id, issue] : alias_errors) {
            auto& entry = context.declarations.scalars[id];
            if (candidates.contains(id)) {
                entry.base = error;
                entry.alias_of.reset();
                context.declarations.types.at(entry.name) = error;
            }
            context.files[entry.file_index].binding_diagnostics.push_back(std::move(issue));
        }
        publish_parents(false);
        // A non-template record can have a field whose type is a specialization
        // declared in another file. Resolve it after all families are visible.
        bool deferred_layouts = false;
        for (const auto& origin : records_with_deferred_fields) {
            const auto& owner = origin.owner->semantics;
            auto& file = owner.file;
            const auto name = qualify(file.scope.name, std::get<native_type_declaration>(file.syntax.tree[origin.range.root].value).local_name(owner.source));
            const auto type = context.declarations.types.at(name);
            if (!is_class_type(type) && !is_struct_type(type)) continue;
            const auto index = static_cast<std::size_t>(type) - (is_class_type(type) ? first_class_type : first_struct_type);
            const auto& decl = std::get<native_type_declaration>(file.syntax.tree[origin.range.root].value);
            const auto& current = context.declarations.native_types[index];
            if (current.file_index != origin.id.file_index || current.node_index != origin.range.root.index) continue;
            if (!decl.properties.empty() || !decl.mapped_fields.empty())
                declare_projected_members(context.declarations.native_types[index], decl, owner.source);
            if (!decl.mapped_fields.empty()) deferred_initializers.try_emplace(type);
            for (std::size_t i = 0; i < decl.fields->size(); ++i) {
                const auto& syntax = (*decl.fields)[i];
                const auto span = syntax.type;
                const auto spelling = path_name(span.text(owner.source));
                if (span.length && !decl.is_class && !spelling.contains('<')) continue;
                bool ambiguous = false;
                const auto annotation = !span.length && syntax.initializer ? type_argument{ immediate_field(owner, *syntax.initializer), {} }
                                                                           : resolve_annotation(owner, spelling, empty, ambiguous);
                const auto field = annotation.type;
                if (!span.length && field == error) {
                    deferred_initializers.try_emplace(type);
                    continue;
                }
                if (context.declarations.incomplete(field)) {
                    diagnose(file, span, msg::incomplete_structure, spelling);
                    continue;
                }
                if (!decl.is_class && !native_field_type(field)) {
                    file.binding_diagnostics.push_back({ span, file.syntax.language(msg::native_fields) });
                    continue;
                }
                if (annotation.scalar || !field_type(field, true)) {
                    diagnose(file, span, msg::class_field_type, spelling);
                    continue;
                }
                // Nested instantiation may have reallocated native_types.
                auto& resolved = context.declarations.native_types[index];
                resolved.fields[i].second = field;
                if (annotation.read_only) resolved.access[i] = field_access::val;
                deferred_layouts |= !decl.is_class;
            }
        }
        for (auto& record : context.declarations.native_types) if (record.hierarchy()) {
            record.layout = {};
            deferred_layouts = true;
        }
        if (deferred_layouts) context.declarations.resolve_record_layouts();
    }

    bool template_registry::infer_fields(type_symbol type, substitutions values, bool diagnose_failure) {
        const auto& original = context.declarations.native_definition(type);
        const auto origin = original.node_index;
        auto& binding = *owners.at(original.file_index);
        auto& owner = binding.semantics;
        auto& file = owner.file;
        const auto& tree = file.syntax.tree;
        // Binding an initializer can instantiate a function and relocate
        // both the syntax and the record tables. Retain stable IDs and spans.
        const auto decl = std::get<native_type_declaration>(tree[node_id{ origin }].value);
        const auto& fields = *decl.fields;
        const bound_expression receiver{ type, value_category::lvalue };
        values.values.insert_or_assign("this", receiver);
        // The declaration binder uses an empty qualifier for implicit this.
        values.values.insert_or_assign("", receiver);
        for (auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto* fn = std::get_if<function_declaration>(&tree[member].value);
            if (!fn || fn->constructor != constructor_kind::primary || fn->owner.offset != decl.name.offset) continue;
            for (const auto& param : fn->parameters) {
                bool ambiguous = false;
                auto resolved = values.resolve(owner, path_name(param.type.text(owner.source)), ambiguous);
                if (resolved != error && !ambiguous)
                    values.values.insert_or_assign(std::string(param.name.text(owner.source)), bound_expression{ resolved, value_category::lvalue });
            }
            break;
        }

        bool complete = true;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const auto& field = fields[i];
            const auto name = field.name.text(owner.source);
            auto result = context.declarations.native_definition(type).fields.at(i).second;
            if (result == error && !field.type.length) {
                if (field.initializer) result = bind_initializer(owner, type, values, *field.initializer).type;
                if (result == error || !field_type(result, decl.is_class)) {
                    complete = false;
                    if (!diagnose_failure) continue;
                    const auto read = field.initializer ? tree[*field.initializer].span : field.name;
                    const auto spelling = read.text(owner.source);
                    if (std::ranges::any_of(std::span(fields).subspan(i), [&](const auto& entry) { return entry.name.text(owner.source) == spelling; }))
                        diagnose(file, read, msg::field_read_before_init, spelling);
                    else diagnose(file, field.name, msg::inferred_field, name);
                    continue;
                }
                context.declarations.mutable_definition(type).fields[i].second = result;
            }
            if (result != error) values.values.insert_or_assign(std::string(name), bound_expression{ result, value_category::lvalue });
        }
        if (complete && !decl.mapped_fields.empty()) resolve_mapped_fields(owner, type, decl, values);
        // A synthesized aggregate constructor exposes each field as a
        // parameter. The default evaluator has the very same result type.
        for (auto id : binding.functions) {
            const auto& signature = std::get<function_symbol>(context[id].value);
            const auto& fn = context.function_syntax(id);
            if (fn.accessor_name.starts_with("$set$") && !fn.parameters.back().type.length && signature.parameters.size() == 2 &&
                std::get<parameter_symbol>(context[signature.parameters.front()].value).type == type) {
                for (const auto& [name, field_type] : context.declarations.native_definition(type).fields)
                    if (name == fn.name.text(owner.source))
                        std::get<parameter_symbol>(file.symbols[signature.parameters.back().index].value).type = field_type;
            }
            if (signature.return_type != type) continue;
            if (fn.constructor != constructor_kind::field_defaults && fn.constructor != constructor_kind::inherited_fields) continue;
            for (std::size_t i = 0; i < std::min(fn.parameters.size(), signature.parameters.size()); ++i) {
                const auto& parameter = fn.parameters[i];
                if (parameter.type.length || !parameter.primary_field) continue;
                auto& param = std::get<parameter_symbol>(file.symbols[signature.parameters[i].index].value);
                param.type = context.declarations.native_definition(type).fields.at(*parameter.primary_field).second;
                if (param.default_function) std::get<function_symbol>(file.symbols[param.default_function->index].value).return_type = param.type;
            }
        }
        return complete;
    }

    void template_registry::resolve_initializers() {
        can_bind_initializers = true;
        if (deferred_initializers.empty()) return;
        // A later declaration can supply an earlier initializer's receiver.
        // Retry incomplete records only when at least one type became known.
        while (!deferred_initializers.empty()) {
            const auto resolved = std::erase_if(deferred_initializers, [&](const auto& entry) {
                return infer_fields(entry.first, entry.second, false);
            });
            if (resolved) continue;
            for (const auto& [type, values] : deferred_initializers) infer_fields(type, values, true);
            deferred_initializers.clear();
        }
        context.declarations.resolve_record_layouts();
    }

    void template_registry::publish(families_by_name& definitions) {
        for (auto& [name, group] : definitions) {
            if (!group.primary) {
                for (const auto& spec : group.specializations) {
                    auto& owner = spec.declaration.owner->semantics;
                    diagnose(owner.file, spec.declaration.name, msg::template_primary, spec.declaration.name.text(owner.source));
                }
                continue;
            }
            const auto& primary = *group.primary;
            const auto id = primary.declaration.id;
            const bool interface_default = !primary.declaration.record && context.function_syntax(id).interface_default;
            if (interface_default) {
                defaults.emplace(context[id].name, &primary);
                default_names.insert(primary.declaration.name.text(primary.declaration.owner->semantics.source));
            } else if (!primary.declaration.record) {
                publish_functions(context, { &id, 1 }, primary.declaration.owner->semantics.source);
            }
            // A generic alias has no constructors of its own. A factory
            // returning that alias can deduce a type from its arguments.
            const auto alias_factory = [&] {
                const auto it = records.find(name);
                if (it == records.end() || !it->second.primary || it->second.primary->declaration.scalar != scalar_kind::alias) return false;
                const auto result = context.function_syntax(id).return_type;
                return result && path_name(result->text(primary.declaration.owner->semantics.source)).starts_with(std::string(short_name(name)) + "<");
            };
            if ((primary.declaration.record && context.declarations.types.contains(name)) ||
                (!primary.declaration.record && records.contains(name) && !alias_factory()))
                diagnose(primary.declaration.owner->semantics.file, primary.declaration.name, msg::duplicate_declaration, name);
            std::vector<candidate> valid;
            for (auto& spec : group.specializations) {
                auto& file = spec.declaration.owner->semantics.file;
                const auto span = spec.declaration.name;
                file.template_definitions.at(spec.declaration.range.root.index).primary =
                    { id.file_index, primary.declaration.range.root.index };
                const auto local = span.text(spec.declaration.owner->semantics.source);
                if (primary.patterns.empty()) {
                    diagnose(file, span, msg::not_template, local);
                    continue;
                }
                const auto fixed = primary.patterns.size() - primary.patterns.back().pack;
                const auto& node = file.syntax.tree[spec.declaration.range.root];
                const auto patterns = spec.declaration.scalar ? std::span(std::get<scalar_declaration>(node.value).patterns)
                    : spec.declaration.record ? std::span(std::get<native_type_declaration>(node.value).patterns)
                    : std::span(std::get<function_declaration>(node.value).patterns).subspan(interface_default ? 1 : 0);
                const auto before = file.binding_diagnostics.size();
                if (primary.declaration.scalar != spec.declaration.scalar || primary.declaration.is_class != spec.declaration.is_class) {
                    diagnose(file, span, msg::template_record_kind, local);
                } else if (spec.patterns.size() < fixed || (!primary.patterns.back().pack && spec.patterns.size() > fixed)) {
                    const auto site = spec.patterns.size() > fixed ? patterns[fixed].spelling : span;
                    diagnose(file, site, primary.patterns.back().pack ? msg::template_min_count : msg::template_count,
                             local, std::to_string(fixed), std::to_string(spec.patterns.size()));
                } else {
                    for (std::size_t i = 0; i < spec.patterns.size(); ++i) {
                        auto& item = spec.patterns[i];
                        const auto& param = primary.patterns[std::min(i, primary.patterns.size() - 1)];
                        const auto site = patterns[i].spelling;
                        if (item.pack && i < fixed) {
                            diagnose(file, site, msg::template_pack_position);
                            break;
                        }
                        if (param.type == error) {
                            if (std::holds_alternative<std::monostate>(item.value) &&
                                (item.parameter.empty() || item.type == error)) continue;
                            diagnose(file, site, msg::template_pattern_type, param.parameter);
                        } else {
                            if (item.parameter.empty() ? constant_argument(item, param, { item.type, value_category::prvalue, item.value })
                                                       : item.type == param.type) continue;
                            if (param.inferred) diagnose(file, site, msg::template_require_constant, param.parameter);
                            else diagnose(file, site, msg::template_pattern_value, param.parameter, context.declarations.spelling(param.type));
                        }
                        break;
                    }
                }
                if (file.binding_diagnostics.size() != before) {
                    file.binding_diagnostics.back().candidates.push_back({ id.file_index, primary.declaration.range.root.index });
                    continue;
                }
                const auto duplicate = std::ranges::find_if(valid, [&](const auto& other) {
                    return matches(other.patterns, spec.patterns) && matches(spec.patterns, other.patterns);
                });
                if (duplicate != valid.end()) {
                    diagnose(file, span, msg::duplicate_declaration, span.text(spec.declaration.owner->semantics.source));
                    file.binding_diagnostics.back().candidates.push_back({ duplicate->declaration.id.file_index, duplicate->declaration.range.root.index });
                } else valid.push_back(std::move(spec));
            }
            group.specializations = std::move(valid);
        }
    }

    // With symbolic arguments this is the partial ordering test. The same
    // unification with concrete arguments supplies the selected body's bindings.
    bool template_registry::matches(const arguments& patterns, const arguments& actual, substitutions* result) {
        std::map<std::string, pattern> captures;
        const bool variadic = !patterns.empty() && patterns.back().pack;
        const auto fixed = patterns.size() - variadic;
        if (actual.size() < fixed || (!variadic && actual.size() != fixed)) return false;
        if (!actual.empty() && actual.back().pack && (!variadic || actual.size() <= fixed)) return false;
        if (variadic && result) {
            result->pack_name = patterns.back().parameter;
            for (std::size_t i = fixed; i < actual.size(); ++i) {
                auto& value = result->pack.emplace_back(bound_expression{ actual[i].type, value_category::prvalue, actual[i].value });
                value.scalar = actual[i].scalar;
                if (actual[i].read_only) result->view_elements.insert(i - fixed);
            }
        }
        for (std::size_t i = 0; i < fixed; ++i) {
            const auto& expected = patterns[i];
            auto argument = actual[i];
            if (expected.record_template.arity != argument.record_template.arity) return false;
            if (expected.parameter.empty()) {
                if (argument != expected) return false;
                continue;
            }
            for (unsigned n = 0; n < expected.pointers; ++n) {
                if (argument.pointers) --argument.pointers;
                else if (is_pointer(argument.type) && !qualifiers(argument.type)) argument.type = pointee(argument.type);
                else return false;
            }
            const auto [it, inserted] = captures.emplace(expected.parameter, argument);
            if (!inserted && it->second != argument) return false;
        }
        if (result) {
            for (const auto& [name, arg] : captures) {
                if (arg.read_only) result->view_types.insert(name);
                if (arg.scalar) result->scalars.emplace(name, *arg.scalar);
                if (arg.record_template.arity) result->record_templates.emplace(name, arg.record_template);
                else if (std::holds_alternative<std::monostate>(arg.value)) result->types.emplace(name, arg.type);
                else {
                    auto& value = result->values[name];
                    value.type = arg.type;
                    value.constant = arg.value;
                    value.scalar = arg.scalar;
                }
            }
        }
        return true;
    }

    bool template_registry::explicit_argument(pattern& arg, const pattern& param, file_semantics& caller,
                                               node_id node, const substitutions* bindings) {
        if (const auto arity = param.record_template.arity) {
            const auto site = caller.file.syntax.tree[node].span;
            const auto name = path_name(site.text(caller.source));
            const auto* bound = bindings ? bindings->record_template(name) : nullptr;
            bool ambiguous = false;
            const auto it = bound ? records.find(bound->name) : caller.file.scope.lookup_type_path(records, name, ambiguous);
            if (ambiguous) {
                diagnose(caller.file, site, msg::ambiguous_name, name);
                return false;
            }
            if (it != records.end() && it->second.primary && (!bound || bound->arity == arity)) {
                const auto& params = it->second.primary->patterns;
                const auto fixed = params.size() - (!params.empty() && params.back().pack);
                const auto supplied = std::span(params).first(std::min(arity, params.size()));
                const auto omitted = std::span(params).first(fixed).subspan(std::min(fixed, arity));
                if ((arity <= params.size() || fixed < params.size()) &&
                    std::ranges::all_of(supplied, [](const pattern& p) { return p.type == error; }) &&
                    std::ranges::all_of(omitted, [](const pattern& p) { return !p.default_type.empty(); })) {
                    arg.record_template = { it->first, arity };
                    return true;
                }
            }
            diagnose(caller.file, site, msg::template_expected_record, param.parameter, std::to_string(arity), name);
            return false;
        }
        if (param.type == error) {
            const auto& syntax = caller.file.syntax.tree[node];
            const auto* ref = std::get_if<name_expression>(&syntax.value);
            if ((!ref || !ref->template_argument) && !caller.reflections.contains(node.index)) {
                if (const auto* value = caller.file.expression_for(node); value && value->type != error) {
                    diagnose(caller.file, syntax.span, msg::template_expected_type, param.parameter,
                             type_name(context.declarations, { value->type, value->scalar }));
                    return false;
                }
            }
            const auto type = template_type(caller, node, bindings);
            arg.type = type.type;
            arg.scalar = type.scalar;
            arg.read_only = type.read_only;
            return arg.type != error;
        }
        auto& file = caller.file;
        const auto& syntax = file.syntax.tree[node];
        if (const auto* value = file.expression_for(node); value && value->type != error) {
            if (constant_argument(arg, param, *value)) return true;
            if (std::holds_alternative<std::monostate>(value->constant) && value_type(value->type) && !is_pointer(value->type)) {
                auto folded = *value;
                folded.constant = evaluate_constant(file, node);
                if (constant_argument(arg, param, folded)) return true;
            }
        }
        const auto text = path_name(syntax.span.text(caller.source));
        if (std::holds_alternative<name_expression>(syntax.value)) {
            if (constant_argument(arg, param, enumerator(caller, text))) return true;
        }
        if (text == "null" && constant_argument(arg, param, { null_pointer, value_category::prvalue, static_address{} }))
            return true;
        if (const auto* op = std::get_if<unary_expression>(&syntax.value); op && op->operation == token_kind::ampersand) {
            const auto symbol = file.symbol_for(op->operand);
            const auto* variable = symbol ? std::get_if<variable_symbol>(&context[*symbol].value) : nullptr;
            const auto& members = std::get<compilation_unit>(file.syntax.tree[file.syntax.tree.root].value).members;
            if (variable && std::holds_alternative<name_expression>(file.syntax.tree[op->operand].value) &&
                std::ranges::contains(members, variable->declaration.index, &node_id::index) &&
                !std::get<variable_declaration>(file.syntax.tree[variable->declaration].value).requires_constant) {
                const auto* address = file.expression_for(node);
                const auto type = address ? address->type : error;
                if (is_pointer(type) && (param.inferred || type == param.type)) {
                    arg.type = type;
                    arg.value = static_address{ symbol->file_index, symbol->index };
                    file.address_arguments.insert(symbol->index);
                    return true;
                }
            }
        }
        if (param.inferred) diagnose(file, syntax.span, msg::template_require_constant, param.parameter);
        else diagnose(file, syntax.span, msg::template_value, param.parameter, context.declarations.spelling(param.type));
        return false;
    }

    // Only unresolved type parameters may use a result constraint. A real
    // argument or an explicit argument always wins over the destination.
    static std::optional<template_argument> result_argument(const file_semantics& owner, const function_declaration& fn, type_symbol desired, std::string_view parameter) {
        if (desired == error || desired == void_type || desired == null_pointer || !fn.return_type || fn.resumable()) return {};
        const auto pattern = path_name(fn.return_type->text(owner.source));
        const auto inferred = deduction_for(owner).argument(pattern, { desired, {}, {} }, parameter);
        if (!inferred || inferred->type == error || !std::holds_alternative<std::monostate>(inferred->value)) return {};
        return inferred;
    }

    // A later argument may itself be a generic call. Propagate facts from
    // its inputs through the declared signature without instantiating a body.
    struct argument_inference {
        const file_semantics& owner;
        const substitutions* bindings;
        type_constraints constraints;
        std::map<std::size_t, type_constraints::variable> pending;

        bound_expression read(node_id node) {
            const auto& tree = owner.file.syntax.tree;
            const auto value = known_input(owner, tree.nodes, node);
            if (value.type != error || node.index >= tree.nodes.size()) return value;
            if (const auto it = pending.find(node.index); it != pending.end()) return constraints.read(it->second);
            const auto id = constraints.add([this, node] { return infer(node); });
            pending.emplace(node.index, id);
            return constraints.read(id);
        }

        bound_expression infer(node_id node) {
            const auto& file = owner.file;
            const auto& syntax = file.syntax.tree[node].value;
            if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return read(group->expression);
            if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                const auto left = read(binary->left).type;
                const auto right = read(binary->right).type;
                if (left == error || right == error) return {};
                if (const auto op = bind_binary(binary->operation, left, right)) return { op->result_type };
                return {};
            }
            const auto* call = std::get_if<call_expression>(&syntax);
            if (!call || call->method || call->invoke_value || call->instruction != instruction_kind::none) return {};
            const auto id = file.symbol_for(node);
            if (!id || !std::holds_alternative<function_symbol>(owner.context[*id].value) || !owner.context.function_overloads(*id).empty()) return {};
            const auto& fn = owner.context.function_syntax(*id);
            if (fn.patterns.empty() || !fn.return_type || fn.resumable()) return {};
            return trial_call(owner, *call, *id, [&](node_id arg) { return read(arg); }, [&](file_semantics& trial, const call_expression& request) {
                return owner.templates->probe_call(trial, request, *id, bindings);
            });
        }

        bound_expression solve(node_id node) {
            auto result = read(node);
            if (const auto it = pending.find(node.index); it != pending.end()) return constraints.solve(it->second);
            return result;
        }
    };

    // Unknown callback results are left for their bodies. Only full deduction
    // selects a definition, reports conflicts or instantiates a function.
    template_registry::argument_context template_registry::parameter_context(file_semantics& caller, const call_expression& call, symbol_id id, std::size_t argument, const substitutions* bindings, type_symbol desired, const substitutions* enclosing) {
        argument_context hint;
        const auto family = families.find(context.template_key(id));
        if (family == families.end() || !family->second.primary) return {};
        const auto& primary = *family->second.primary;
        const auto& owner = primary.declaration.owner->semantics;
        const auto fn = context.function_syntax(primary.declaration.id);
        const auto positional = call.positional_count();
        auto parameter = [&](std::size_t i) -> std::string {
            if (call.is_trailing_lambda(i)) {
                if (fn.parameters.empty()) return {};
                i = fn.parameters.size() - 1;
            } else if (i >= positional) {
                const auto label = call.labels[i - positional].text(caller.source);
                i = 0;
                while (i < fn.parameters.size() && fn.parameters[i].name.text(owner.source) != label) ++i;
            }
            if (i >= fn.parameters.size()) return {};
            return parameter_type_name(fn.parameters[i], owner.source);
        };
        auto spelling = parameter(argument);
        const auto parameter_name = spelling;
        if (auto bound = primary.callable_bounds.find(spelling); bound != primary.callable_bounds.end())
            spelling = bound->second;
        auto known = enclosing ? *enclosing : substitutions{};
        argument_inference inputs{ caller, bindings };
        std::vector<bound_expression> values(call.arguments.size());
        for (std::size_t j = 0; j < call.arguments.size(); ++j)
            if (j != argument) values[j] = inputs.solve(call.arguments[j]);
        const auto inherited = call.method && (!fn.extension || primary.declaration.extension) ? primary.declaration.receiver_arguments : 0;
        if (inherited && !call.arguments.empty()) {
            if (const auto* receiver = caller.file.expression_for(call.arguments.front())) {
                const auto type = context.declaring_receiver(receiver->type, id);
                if (is_native_type(type)) {
                    const auto& args = context.declarations.native_definition(type).type_arguments;
                    for (std::size_t i = 0; i < std::min({ args.size(), inherited, primary.patterns.size() }); ++i) {
                        const auto& name = primary.patterns[i].parameter;
                        known.types.emplace(name, args[i].type);
                        if (args[i].scalar) known.scalars.emplace(name, *args[i].scalar);
                    }
                }
            }
        }
        for (std::size_t i = 0; i < primary.patterns.size(); ++i) {
            const auto& pattern = primary.patterns[i];
            if (pattern.pack || pattern.type != error || pattern.record_template.arity || known.types.contains(pattern.parameter)) continue;
            if (i >= inherited && i - inherited < call.template_arguments.size()) {
                known.types[pattern.parameter] = template_type(caller, call.template_arguments[i - inherited], bindings).type;
                continue;
            }
            if (pattern.parameter == parameter_name && i >= inherited) hint.concrete = true;
            for (std::size_t j = 0; j < call.arguments.size(); ++j) {
                if (j == argument) continue;
                const auto& value = values[j];
                if (value.type == error || value.type == null_pointer) continue;
                const auto input = deduction_for(owner).argument(parameter(j), { value.type, value.scalar, {} }, pattern.parameter);
                if (!input) continue;
                const auto [it, added] = known.types.emplace(pattern.parameter, input->type);
                if (!added && (it->second != input->type || known.scalars.contains(pattern.parameter) != input->scalar.has_value() ||
                               (input->scalar && known.scalars.at(pattern.parameter) != *input->scalar))) return {};
                if (input->scalar) known.scalars[pattern.parameter] = *input->scalar;
            }
            if (!known.types.contains(pattern.parameter)) {
                if (auto output = result_argument(owner, fn, desired, pattern.parameter))
                    known.types[pattern.parameter] = output->type;
            }
        }
        auto resolve = [&](source_span span) {
            bool ambiguous = false;
            const auto type = known.resolve(owner, path_name(span.text(owner.source)), ambiguous);
            return ambiguous ? error : type;
        };
        const auto* signature = deduction_for(owner).function_pattern(spelling);
        if (!signature) {
            bool ambiguous = false;
            const auto type = known.resolve(owner, spelling, ambiguous);
            if (!ambiguous) hint.type = type;
            if (!ambiguous && is_function_pointer(optional_base(type))) hint.callback = context.declarations.signature(optional_base(type));
            return hint;
        }
        function_signature result{ signature->abi, {}, resolve(signature->result), signature->receiver };
        for (const auto part : signature->parameters) result.parameters.push_back(resolve(part));
        hint.callback = std::move(result);
        return hint;
    }

    std::optional<template_registry::arguments> template_registry::deduce(file_semantics& caller, const call_expression& call, const candidate& primary, const substitutions* bindings, type_symbol desired, type_symbol reflected_owner, const substitutions* enclosing) {
        using deduction = binding_diagnostic::template_deduction;
        const auto id = primary.declaration.id;
        const auto& fn = context.function_syntax(id);
        const auto callee = call.name.text(caller.source);
        const auto& language = caller.file.syntax.language;
        auto argument_label = [&](std::size_t index) -> std::string {
            if (call.method && !index) return language(msg::template_receiver_label);
            if (!call.labels.empty() && index < fn.parameters.size()) {
                const auto label = fn.parameters[index].name.text(primary.declaration.owner->semantics.source);
                if (!label.empty()) return std::string(label);
            }
            return language(msg::template_argument_label, std::to_string(index + 1 - call.method));
        };
        const bool pack = !primary.patterns.empty() && primary.patterns.back().pack;
        const bool runtime_pack = !fn.parameters.empty() && fn.parameters.back().pack;
        const auto fixed = primary.patterns.size() - pack;
        const auto ordinary = fn.parameters.size() - runtime_pack;
        if (call.arguments.size() < ordinary || (!runtime_pack && call.arguments.size() != ordinary)) return {};
        std::span<const template_argument> receiver_args;
        // A descriptor already selected its declaring type. Keep those
        // arguments for static methods and for calls on derived receivers.
        if (reflected_owner != error || (call.method && fn.has_receiver() && !fn.interface_default && (!fn.extension || primary.declaration.receiver_arguments))) {
            const auto receiver = reflected_owner != error ? reflected_owner :
                context.declaring_receiver(caller.file.expression_for(call.arguments.front())->type, id);
            if (is_distinct_type(receiver)) receiver_args = context.declarations.distinct_definition(receiver).type_arguments;
            else if (is_native_type(receiver)) receiver_args = context.declarations.native_definition(receiver).type_arguments;
        } else if (fn.is_static && fn.owner.length && fn.overloaded_operator == token_kind::bad_token && callee.contains('.')) {
            // Derived.f() fixes the arguments of its base specialization.
            // A bare template name (Base.f<T>()) still supplies them explicitly.
            const auto qualifier = path_name(callee.substr(0, callee.rfind('.')));
            bool ambiguous = false;
            const auto type = bindings ? bindings->resolve(caller, qualifier, ambiguous) :
                context.declarations.resolve(caller.file.scope, qualifier, ambiguous);
            if (!ambiguous && is_native_type(type)) {
                const auto owner = context.declaring_receiver(type, id);
                receiver_args = context.declarations.native_definition(owner).type_arguments;
            }
        } else if (fn.overloaded_operator != token_kind::bad_token && fn.owner.length) {
            // Static operators spell out both operands. Either can supply
            // the owner's full specialization, including value arguments.
            auto match_owner = [&](type_symbol type) {
                if (!is_native_type(type)) return false;
                const auto& record = context.declarations.native_definition(type);
                if (record.file_index != id.file_index || record.object) return false;
                const auto& file = context.files[id.file_index];
                const auto* decl = std::get_if<native_type_declaration>(&file.syntax.tree[node_id{ record.node_index }].value);
                if (!decl || decl->name.offset != fn.owner.offset) return false;
                if (const auto it = file.record_arguments.find(type); it != file.record_arguments.end()) receiver_args = it->second;
                return true;
            };
            for (auto input : call.arguments) {
                const auto* expression = caller.file.expression_for(input);
                if (expression && match_owner(expression->type)) break;
            }
            if (receiver_args.empty() && fn.overloaded_operator == token_kind::conversion_operator) match_owner(desired);
        }
        // An ordinary static call has no receiver and supplies or deduces
        // the owner arguments along with the member's own arguments.
        if (primary.declaration.receiver_defaults) {
            if (receiver_args.size() < primary.declaration.receiver_defaults) return {};
            receiver_args = receiver_args.first(receiver_args.size() - primary.declaration.receiver_defaults);
        }
        const auto inherited = primary.declaration.extension ? primary.declaration.receiver_arguments : fn.extension ? 0 : receiver_args.size();
        const auto supplied = inherited + call.template_arguments.size();
        const auto length = runtime_pack ? call.arguments.size() - ordinary :
            pack && supplied > fixed ? supplied - fixed : 0;
        if (supplied > fixed + length || receiver_args.size() > fixed + length + primary.declaration.fixed_receiver_types.size()) {
            const auto maximum = fixed + length - std::min(inherited, fixed + length);
            const auto span = maximum < call.template_arguments.size()
                ? caller.file.syntax.tree[call.template_arguments[maximum]].span : call.name;
            diagnose(caller.file, span, msg::template_max_count, callee, std::to_string(maximum),
                     std::to_string(call.template_arguments.size()));
            if (maximum < call.template_arguments.size())
                caller.file.binding_diagnostics.back().detail = deduction{deduction::excess, call.name, maximum};
            return {};
        }
        arguments result(fixed + length);
        // Keep only substitutions the caller has not written. A later slot
        // cannot be supplied in isolation when earlier ones were inferred.
        auto describe_failure = [&](deduction::kind reason, std::size_t i) {
            const auto& param = primary.patterns[std::min(i, fixed)];
            deduction detail{reason, call.name, i - inherited, param.type};
            detail.record_arity = param.record_template.arity;
            for (auto k = supplied; k < i; ++k) {
                const auto& prior = result[k];
                detail.prefix.push_back({prior.type, prior.scalar, prior.value, prior.read_only, prior.record_template.name});
            }
            if (reason == deduction::type_conflict || reason == deduction::width_conflict || reason == deduction::null_argument) {
                const auto source = primary.declaration.owner->semantics.source;
                const auto bits = "bitint(" + param.parameter + ")";
                for (std::size_t j = 0; j < ordinary; ++j) {
                    if (call.uses_default(j)) continue;
                    const auto spelling = parameter_type_name(fn.parameters[j], source);
                    if (reason == deduction::width_conflict ? spelling != bits && spelling != "u" + bits : spelling != param.parameter) continue;
                    if (fn.parameters[j].borrow != borrow_kind::none || (call.method && !j)) return;
                    detail.inputs.push_back(call.arguments[j]);
                }
            }
            caller.file.binding_diagnostics.back().detail = std::move(detail);
        };
        if (!bind_receiver(result, primary.declaration, receiver_args)) {
            const auto& receiver = caller.file.syntax.tree[call.arguments.front()];
            const auto expected = fn.owner.text(primary.declaration.owner->semantics.source);
            const auto actual = caller.file.expression_for(call.arguments.front())->type;
            diagnose(caller.file, receiver.span, msg::type_mismatch, language(msg::template_receiver_label), expected, context.declarations.spelling(actual));
            return {};
        }
        for (std::size_t i = 0; i < result.size(); ++i) {
            const auto& param = primary.patterns[std::min(i, fixed)];
            auto& arg = result[i];
            if (arg.type != error) {
                if (fn.extension && !primary.declaration.extension && i < call.template_arguments.size()) {
                    pattern explicit_arg;
                    if (!explicit_argument(explicit_arg, param, caller, call.template_arguments[i], bindings)) return {};
                    if (!(arg == explicit_arg)) {
                        diagnose(caller.file, caller.file.syntax.tree[call.template_arguments[i]].span, msg::template_receiver, param.parameter);
                        if (arg.type != error && !arg.scalar && !arg.read_only && std::holds_alternative<std::monostate>(arg.value))
                            caller.file.binding_diagnostics.back().detail = deduction{deduction::receiver, call.name, i, arg.type};
                        return {};
                    }
                }
                continue;
            }
            // A defer parameter specializes on the producer's record. A ready
            // argument still uses the written type and its ordinary conversions.
            if (param.deferred_parameter) {
                const auto position = *param.deferred_parameter;
                if (position >= ordinary || call.uses_default(position)) return {};
                const auto* actual = caller.file.expression_for(call.arguments[position]);
                if (!actual || actual->type == error) return {};
                const auto input_type = actual->type;
                substitutions known;
                for (std::size_t k = 0; k < i; ++k) {
                    known.types.emplace(primary.patterns[k].parameter, result[k].type);
                    if (result[k].scalar) known.scalars.emplace(primary.patterns[k].parameter, *result[k].scalar);
                }
                const auto& owner = primary.declaration.owner->semantics;
                const auto name = path_name(fn.parameters[position].type.text(owner.source));
                bool ambiguous = false;
                const auto required = known.resolve(owner, name, ambiguous);
                const auto produced = context.declarations.deferred_result(input_type);
                if (ambiguous || required == error || (produced != error && produced != required)) {
                    diagnose(caller.file, call.name, msg::constraint_failure, callee, "defer " + name);
                    return {};
                }
                arg.type = produced == error ? required : input_type;
                if (produced == error) arg.scalar = known.scalar(owner, name);
                continue;
            }
            if (i >= inherited && i < supplied) {
                const auto argument = call.template_arguments[i - inherited];
                const auto before = caller.file.binding_diagnostics.size();
                if (!explicit_argument(arg, param, caller, argument, bindings)) {
                    if (caller.file.binding_diagnostics.size() == before + 1 && !param.pack) {
                        const auto& issue = caller.file.binding_diagnostics.back();
                        const auto span = caller.file.syntax.tree[argument].span;
                        if (issue.span.offset == span.offset && issue.span.length == span.length && !issue.has_context() &&
                            std::holds_alternative<std::monostate>(issue.detail))
                            describe_failure(param.record_template.arity ? deduction::record :
                                param.type == error ? deduction::expected_type : deduction::expected_constant, i);
                    }
                    return {};
                }
                continue;
            }
            if (param.record_template.arity) {
                diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
                if (i >= inherited) describe_failure(deduction::record, i);
                return {};
            }
            if (param.type == integer && !param.pack) {
                const auto signed_type = "bitint(" + param.parameter + ")";
                const auto unsigned_type = "u" + signed_type;
                const auto source = primary.declaration.owner->semantics.source;
                std::optional<std::size_t> first;
                for (std::size_t j = 0; j < ordinary; ++j) {
                    if (call.uses_default(j)) continue;
                    const auto expected = parameter_type_name(fn.parameters[j], source);
                    const bool floating = expected.starts_with("bitfloat$<") && expected.ends_with('>');
                    if (!floating && expected != signed_type && expected != unsigned_type) continue;
                    const auto input = call.arguments[j];
                    const auto* value = caller.file.expression_for(input);
                    if (!value || value->type == error) return {};
                    const auto span = caller.file.syntax.tree[input].span;
                    const auto type = value->type;
                    std::int32_t width;
                    if (floating) {
                        const auto& owner = primary.declaration.owner->semantics;
                        const auto dimension = deduction_for(owner).argument(expected, {type, value->scalar, {}}, param.parameter);
                        if (!dimension) continue;
                        const auto* n = std::get_if<std::int32_t>(&dimension->value);
                        if (!n) {
                            diagnose(caller.file, span, msg::template_no_type, argument_label(j), param.parameter,
                                     fn.parameters[j].type.text(source), type_name(context.declarations, { type, value->scalar }));
                            return {};
                        }
                        width = *n;
                    } else {
                        if (!is_integer(type) || is_character(type) || type == byte_type || is_unsigned_integer(type) != (expected == unsigned_type)) {
                            diagnose(caller.file, span, msg::template_no_type, argument_label(j), param.parameter, expected, type_name(context.declarations, { type, value->scalar }));
                            return {};
                        }
                        width = static_cast<std::int32_t>(integer_width(type));
                    }
                    if (first && std::get<std::int32_t>(arg.value) != width) {
                        diagnose(caller.file, span, msg::template_width_conflict, callee, param.parameter, argument_label(*first), decimal(arg.value), argument_label(j), std::to_string(width));
                        if (i >= inherited) describe_failure(deduction::width_conflict, i);
                        return {};
                    }
                    if (!first) first = j;
                    arg.type = integer;
                    arg.value = width;
                }
                if (first) continue;
            }
            if (param.type != error && !param.pack) {
                const auto& owner = primary.declaration.owner->semantics;
                for (std::size_t j = 0; j < ordinary; ++j) {
                    if (call.uses_default(j)) continue;
                    const auto name = parameter_type_name(fn.parameters[j], owner.source);
                    if (!name.contains('<')) continue;
                    const auto* expr = caller.file.expression_for(call.arguments[j]);
                    if (!expr || expr->type == error) return {};
                    const auto value = deduction_for(owner).argument(name, {expr->type, expr->scalar, {}}, param.parameter);
                    if (!value || std::holds_alternative<std::monostate>(value->value)) continue;
                    if (constant_argument(arg, param, {value->type, value_category::prvalue, value->value})) break;
                }
                if (arg.type != error) continue;
            }
            if (param.type != error) {
                if (param.inferred) diagnose(caller.file, call.name, msg::template_missing_constant, param.parameter, callee);
                else diagnose(caller.file, call.name, msg::template_missing_value, param.parameter,
                              context.declarations.spelling(param.type), callee);
                if (i >= inherited && !param.pack) describe_failure(deduction::missing_constant, i);
                return {};
            }
            if (param.pack) {
                if (!runtime_pack) {
                    diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
                    return {};
                }
                const auto* value = caller.file.expression_for(call.arguments[ordinary + i - fixed]);
                if (!value || value->type == error || value->type == void_type || value->type == null_pointer) {
                    diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
                    return {};
                }
                const auto& owner = primary.declaration.owner->semantics;
                const auto spelling = parameter_type_name(fn.parameters.back(), owner.source);
                if (spelling == param.parameter) {
                    arg.type = fn.parameters.back().view_pack ? text_view(value->type) : value->type;
                    arg.scalar = value->scalar;
                } else {
                    // Box<T>... deduces one T per argument. Keep the type pack
                    // distinct from the function parameters of type Box<T>.
                    const auto part = deduction_for(owner).argument(spelling, {value->type, value->scalar, {}}, param.parameter);
                    if (!part || part->type == error || !std::holds_alternative<std::monostate>(part->value)) {
                        diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
                        return {};
                    }
                    arg.type = part->type;
                    arg.scalar = part->scalar;
                }
                continue;
            }
            std::optional<std::size_t> first_match;
            for (std::size_t j = 0; j < ordinary; ++j) {
                if (call.uses_default(j)) continue;
                auto name = parameter_type_name(fn.parameters[j], primary.declaration.owner->semantics.source);
                // F itself denotes the concrete argument. Its signature can
                // independently deduce other parameters, e.g. U in F: (T) -> U.
                if (name != param.parameter) {
                    if (auto bound = primary.callable_bounds.find(name); bound != primary.callable_bounds.end())
                        name = bound->second;
                }
                const auto* expr = caller.file.expression_for(call.arguments[j]);
                if (!expr || expr->type == error) return {};
                auto input_type = expr->type;
                if (fn.parameters[j].deferred) {
                    name = path_name(fn.parameters[j].type.text(primary.declaration.owner->semantics.source));
                    const auto produced = context.declarations.deferred_result(input_type);
                    if (produced != error) input_type = produced;
                }
                const auto deduced = deduction_for(primary.declaration.owner->semantics).argument(name, {input_type, expr->scalar, {}}, param.parameter);
                if (!deduced || !std::holds_alternative<std::monostate>(deduced->value)) continue;
                const auto type = deduced->type;
                const auto span = caller.file.syntax.tree[call.arguments[j]].span;
                if (type == error || type == null_pointer || (type == void_type && !name.contains('<') && context.declarations.callable_type(expr->type) == error)) {
                    const auto& parameter = fn.parameters[j];
                    const auto source = primary.declaration.owner->semantics.source;
                    const auto input = parameter.inferred_type ? parameter.name.text(source) : std::string_view(param.parameter);
                    const auto expected = parameter.inferred_type ? "auto" : parameter.type.text(source);
                    diagnose(caller.file, span.length ? span : call.name, msg::template_no_type, argument_label(j), input, expected, type_name(context.declarations, { expr->type, expr->scalar }));
                    if (type == null_pointer && name == param.parameter && i >= inherited)
                        describe_failure(deduction::null_argument, i);
                    return {};
                }
                if (first_match && (arg.type != type || arg.scalar != deduced->scalar || arg.read_only != deduced->read_only)) {
                    diagnose(caller.file, span, msg::template_argument_conflict, callee, param.parameter,
                             argument_label(*first_match), type_name(context.declarations, { arg.type, arg.scalar }),
                             argument_label(j), type_name(context.declarations, { type, deduced->scalar }));
                    if (name == param.parameter && parameter_type_name(fn.parameters[*first_match], primary.declaration.owner->semantics.source) == name &&
                        fn.parameters[j].borrow == borrow_kind::none && fn.parameters[*first_match].borrow == borrow_kind::none &&
                        !arg.scalar && !deduced->scalar && i >= inherited)
                        describe_failure(deduction::type_conflict, i);
                    return {};
                }
                if (!first_match) first_match = j;
                arg.type = type;
                arg.scalar = deduced->scalar;
                arg.read_only = deduced->read_only;
            }
            if (!first_match) {
                if (auto result_type = result_argument(primary.declaration.owner->semantics, fn, desired, param.parameter)) {
                    arg.type = result_type->type;
                    arg.scalar = result_type->scalar;
                    arg.read_only = result_type->read_only;
                }
            }
            if (arg.type == error) {
                diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
                if (i >= inherited && !param.pack && !param.record_template.arity)
                    describe_failure(deduction::missing_type, i);
                return {};
            }
        }
        if (!primary.callable_bounds.empty()) {
            auto known = enclosing ? *enclosing : substitutions{};
            for (std::size_t i = 0; i < fixed; ++i)
                known.types.emplace(primary.patterns[i].parameter, result[i].type);
            for (const auto& [name, bound] : primary.callable_bounds) {
                bool ambiguous = false;
                const auto required = known.resolve(primary.declaration.owner->semantics, bound, ambiguous);
                if (ambiguous || required == error || context.declarations.callable_type(known.types.at(name)) != required) {
                    diagnose(caller.file, call.name, msg::constraint_failure, callee, name + ": " + bound);
                    caller.file.binding_diagnostics.back().detail = deduction{deduction::constraint_failure, call.name, 0};
                    return {};
                }
            }
        }
        return result;
    }

    std::optional<symbol_id> template_registry::instantiate(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, type_symbol desired, type_symbol reflected_owner) {
        const auto key = context.template_key(primary);
        auto& group = families.at(key);
        const auto first_diagnostic = caller.file.binding_diagnostics.size();
        auto actual = deduce(caller, call, *group.primary, bindings, desired, reflected_owner);
        if (!actual) {
            for (auto i = first_diagnostic; i < caller.file.binding_diagnostics.size(); ++i)
                caller.file.binding_diagnostics[i].candidates.push_back({ primary.file_index, group.primary->declaration.range.root.index });
            return {};
        }
        return instantiate_selected(caller, call, primary, bindings, std::move(*actual));
    }

    bool template_registry::bind_receiver(arguments& result, const definition& origin, std::span<const template_argument> inputs) {
        // A fixed type constrains the receiver without consuming a function parameter.
        if (!origin.fixed_receiver_types.empty() && inputs.size() != origin.receiver_arguments + origin.fixed_receiver_types.size()) return false;
        std::size_t slot = 0;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto& input = inputs[i];
            if (const auto fixed = origin.fixed_receiver_types.find(i); fixed != origin.fixed_receiver_types.end()) {
                if (!(fixed->second == input)) return false;
                continue;
            }
            if (slot == result.size()) return false;
            auto& arg = result[slot++];
            arg.type = input.type;
            arg.scalar = input.scalar;
            arg.value = input.value;
            arg.read_only = input.read_only;
        }
        return true;
    }

    template_registry::arguments template_registry::receiver_arguments(type_symbol receiver) const {
        const auto& record = context.declarations.native_definition(receiver);
        const auto& instances = context.files[record.file_index].record_arguments;
        const auto pos = instances.find(receiver);
        if (pos == instances.end()) return {};
        arguments args;
        for (const auto& input : pos->second) {
            auto& arg = args.emplace_back();
            arg.type = input.type;
            arg.scalar = input.scalar;
            arg.value = input.value;
            arg.read_only = input.read_only;
        }
        return args;
    }

    // Rank the declared inputs without instantiating any losing body. A
    // different constructor may require operations unavailable on this T.
    std::optional<std::vector<type_argument>> template_registry::method_parameters(type_symbol receiver, symbol_id method) {
        const auto it = families.find(context.template_key(method));
        if (it == families.end() || !it->second.primary) return {};
        const auto& primary = *it->second.primary;
        substitutions captured;
        if (!matches(primary.patterns, receiver_arguments(receiver), &captured)) return {};
        const auto& owner = primary.declaration.owner->semantics;
        const auto parameters = context.function_syntax(method).parameters;
        std::vector<type_argument> result;
        for (const auto& parameter : parameters) {
            const auto name = parameter_type_name(parameter, owner.source);
            bool ambiguous = false;
            const auto type = captured.resolve(owner, name, ambiguous);
            if (type == error || ambiguous) return {};
            result.push_back({type, captured.scalar(owner, name)});
        }
        return result;
    }

    // The owner supplies every template argument to a constructor or a
    // virtual method, even for a call with no explicit type arguments.
    std::optional<symbol_id> template_registry::concrete_method(file_semantics& caller, source_span site, type_symbol receiver, symbol_id method) {
        if (context.function_syntax(method).patterns.empty()) return method;
        auto args = receiver_arguments(receiver);
        const auto& group = families.at(context.template_key(method));
        if (!group.primary || !matches(group.primary->patterns, args)) return {};
        return instantiate_selected(caller, call_expression{ site, {} }, method, nullptr, std::move(args));
    }

    bool template_registry::prepare_destructor(file_semantics& caller, source_span site, type_symbol type) {
        const auto base = context.declarations.native_definition(type).base;
        if (base != error && !prepare_destructor(caller, site, base)) return false;
        const auto name = context.declarations.native_definition(type).name;
        auto prepare = [&](auto& methods, std::string_view key) {
            if (methods.contains(type)) return true;
            const auto method = context.find_function(method_key(name, key));
            if (!method) return true;
            if (key == "$copy" && !context.function_syntax(*method).patterns.empty()) {
                deferred_copies.try_emplace(type, &owners.at(caller.file.scope.file_index)->semantics, site, *method);
                return true;
            }
            const auto id = concrete_method(caller, site, type, *method);
            if (!id) return false;
            methods.emplace(type, *id);
            return true;
        };
        if (is_struct_type(type) && (!prepare(context.copy_constructors, "$copy") || !prepare(context.move_constructors, "$move"))) return false;
        if (context.class_destructors.contains(type)) return true;
        const auto method = context.find_function(method_key(name, destructor_name));
        if (!method) return true;
        const auto id = concrete_method(caller, site, type, *method);
        if (!id) return false;
        const auto& fn = std::get<function_symbol>(context[*id].value);
        if (fn.parameters.size() != 1 || fn.return_type != void_type) return false;
        const auto& self = std::get<parameter_symbol>(context[fn.parameters.front()].value);
        if (self.type != type || !(is_struct_type(type) ? self.by_address() : self.borrowed_handle())) return false;
        context.class_destructors.emplace(type, *id);
        return true;
    }

    const pack_argument* substitutions::argument_source(const compilation_unit_result& file, node_id node) const {
        const auto element = elements.find(node.index);
        if (element != elements.end() && element->second < pack_sources.size()) return &pack_sources[element->second];
        const auto id = file.symbol_for(node);
        if (!id || id->file_index != file.scope.file_index) return nullptr;
        const auto it = parameter_sources.find(id->index);
        return it == parameter_sources.end() ? nullptr : &it->second;
    }

    std::optional<symbol_id> template_registry::instantiate_selected(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, arguments actual, bool* rejected, const substitutions* enclosing) {
        auto key = context.template_key(primary);
        auto& group = families.at(key);
        // Interface arguments are fixed by the static receiver. A method's
        // explicit or inferred arguments alone do not identify the body.
        if (enclosing) key += "$" + std::to_string(static_cast<std::size_t>(enclosing->types.at("Self")));
        auto& instances = enclosing ? default_instances[key] : group.instances;
        const auto name = call.name.text(caller.source);
        // Constrained overloads may choose different passing modes. Compare
        // argument origins only in the slots forwarded by the selected body.
        auto origins_for = [&](symbol_id source) {
            const auto& fn = std::get<function_symbol>(context[source].value);
            std::vector<argument_origin> origins;
            for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                if (call.uses_default(i) || (i >= fn.parameters.size() && !fn.variadic)) continue;
                const auto position = std::min(i, fn.parameters.size() - 1);
                const auto slot = std::get<parameter_symbol>(context[fn.parameters[position]].value).forwarding_pattern;
                if (!slot) continue;
                const auto index = *slot + (i - position);
                const auto* arg = caller.file.expression_for(call.arguments[i]);
                // A conversion constructs a value and cannot lend the original slot.
                if (!arg || index >= actual.size() || arg->type != actual[index].type || arg->scalar != actual[index].scalar) continue;
                auto origin = forwarding_origin(context, caller.file, call.arguments[i]);
                if (origin == argument_origin::ordinary) continue;
                if (actual[index].read_only && (origin == argument_origin::writable || origin == argument_origin::adapter))
                    origin = argument_origin::read_only;
                if (origins.empty()) origins.resize(call.arguments.size(), argument_origin::ordinary);
                origins[i] = origin;
            }
            return origins;
        };
        for (const auto& instance : instances) {
            if (instance.types != actual || instance.origins != origins_for(instance.source)) continue;
            // Reuse by a second request makes this predicate shared.
            if (selections) selections->owners.erase({instance.id.file_index, instance.id.index});
            return instance.id;
        }
        if (specialization_limits.reached(count, instances.size())) {
            const bool total = count >= specialization_limits.total;
            diagnose(caller.file, call.name, msg::specialization_budget, name,
                total ? "--max-template-instances" : "--max-instances-per-template",
                std::to_string(total ? specialization_limits.total : specialization_limits.per_template));
            return {};
        }

        constraint_check failure;
        std::vector<template_source> candidates;
        // A Boolean constraint can call the very template being selected.
        // Share the recursion guard with unevaluated requirement probes.
        if (probing_calls.size() >= 64 || std::ranges::contains(probing_calls, primary)) {
            diagnose(caller.file, call.name, msg::template_limit, name);
            return {};
        }
        const bool root = selections && !active_instance && probing_calls.empty();
        if (root) selections->created.clear();
        probing_calls.push_back(primary);
        const auto* selected = select(group, actual, &failure, &candidates, enclosing);
        probing_calls.pop_back();
        std::vector<symbol_id> predicates;
        if (root) predicates.swap(selections->created);
        if (!selected) {
            // Only an actual constraint failure is conclusive for completion.
            // Unresolved names and the recursion limits above remain unknown.
            if (rejected) *rejected = !failure.invalid && !failure.failed.empty();
            if (!failure.failed.empty()) {
                diagnose(caller.file, call.name, msg::constraint_failure, name, failure.failed);
                if (!failure.invalid && !candidates.empty()) {
                    using deduction = binding_diagnostic::template_deduction;
                    caller.file.binding_diagnostics.back().detail = deduction{deduction::constraint_failure, call.name, 0};
                }
                if (failure.note) caller.file.binding_diagnostics.back().requirements.push_back(std::move(*failure.note));
            }
            else diagnose(caller.file, call.name, group.overloads.empty() ? msg::template_ambiguous : msg::constraint_ambiguous, name);
            caller.file.binding_diagnostics.back().candidates = std::move(candidates);
            return {};
        }
        auto captured = enclosing ? *enclosing : substitutions{};
        matches(selected->patterns, actual, &captured);
        const auto& origin = selected->declaration;
        if (origin.id != primary && std::ranges::none_of(group.overloads, [&](const auto& c) { return &c == selected; })) {
            auto original = enclosing ? *enclosing : substitutions{};
            matches(group.primary->patterns, actual, &original);
            const auto& base = context.function_syntax(primary);
            const auto& spec = context.function_syntax(origin.id);
            auto result_type = [](const substitutions& values, const file_semantics& owner, std::optional<source_span> span) {
                if (!span) return type_argument{ void_type, {} };
                bool ambiguous = false;
                const auto name = path_name(span->text(owner.source));
                return type_argument{ values.resolve(owner, name, ambiguous), values.scalar(owner, name) };
            };
            auto signature = [](const function_declaration& function, const substitutions& bindings, const file_semantics& owner) {
                std::vector<std::tuple<type_argument, borrow_kind, bool>> parameters;
                for (const auto& p : function.parameters) {
                    if (p.pack) {
                        for (const auto& element : bindings.pack)
                            parameters.emplace_back(type_argument{ element.type, element.scalar }, p.borrow, p.requires_constant);
                    } else {
                        bool ambiguous = false;
                        const auto type = parameter_type_name(p, owner.source);
                        parameters.emplace_back(type_argument{ bindings.resolve(owner, type, ambiguous), bindings.scalar(owner, type) },
                                                p.borrow, p.requires_constant);
                    }
                }
                return parameters;
            };
            const auto& language = caller.file.syntax.language;
            auto describe_parameter = [&](const auto& parameter) {
                const auto& [type, borrow, constant] = parameter;
                std::string text = constant ? "constexpr " : "";
                if (borrow != borrow_kind::none) text += borrow == borrow_kind::mut ? "mut " : "view ";
                return text + type_name(context.declarations, type);
            };
            const auto required = result_type(original, group.primary->declaration.owner->semantics, base.return_type);
            const auto provided = result_type(captured, origin.owner->semantics, spec.return_type);
            std::string reason;
            if (base.unsafe_call != spec.unsafe_call) reason = language(msg::template_unsafe_mismatch, name);
            else if (base.contracts.constant_time != spec.contracts.constant_time)
                reason = language(msg::template_constant_time_mismatch, name);
            else if (required.type == error || required != provided)
                reason = language(msg::template_result_mismatch, name, type_name(context.declarations, required),
                                  type_name(context.declarations, provided));
            else {
                const auto expected = signature(base, original, group.primary->declaration.owner->semantics);
                const auto found = signature(spec, captured, origin.owner->semantics);
                if (expected.size() != found.size()) {
                    reason = language(msg::template_arity_mismatch, name, std::to_string(expected.size()), std::to_string(found.size()));
                } else if (const auto mismatch = std::ranges::mismatch(expected, found); mismatch.in1 != expected.end()) {
                    const auto index = static_cast<std::size_t>(mismatch.in1 - expected.begin());
                    const auto label = base.has_receiver() && !index ? std::string(language(msg::template_receiver_label))
                        : language(msg::template_parameter_label, std::to_string(index + 1 - base.has_receiver()));
                    reason = language(msg::template_parameter_mismatch, name, label,
                                      describe_parameter(*mismatch.in1), describe_parameter(*mismatch.in2));
                }
            }
            if (!reason.empty()) {
                caller.file.binding_diagnostics.push_back({ call.name, std::move(reason) });
                auto& diagnostic = caller.file.binding_diagnostics.back();
                diagnostic.selected = template_source{ origin.id.file_index, origin.range.root.index };
                diagnostic.candidates.push_back({ primary.file_index, group.primary->declaration.range.root.index });
                return {};
            }
        }

        captured.origins = origins_for(origin.id);
        const bool selection = !group.specializations.empty() || !group.overloads.empty() || selected->constrained();
        const auto id = create_instance(caller, call, bindings, origin, std::move(actual), std::move(captured), key, instances, selection);
        if (selections && !active_instance) {
            if (probing_calls.size() == 1) selections->created.push_back(id);
            for (const auto child : predicates) selections->owners.emplace(std::pair{child.file_index, child.index}, id);
        }
        return id;
    }

    symbol_id template_registry::create_instance(file_semantics& caller, const call_expression& call, const substitutions* bindings, const definition& origin, arguments actual, substitutions captured, const std::string& key, instance_list& instances, bool record_selection) {
        // '$' cannot occur in a source identifier. Keep value specialization
        // suffixes distinct from the existing constexpr parameter numbering.
        auto linkage = key + "$T" + std::to_string(instances.size());
        auto& file = origin.owner->semantics.file;
        const auto first_error = file.binding_diagnostics.size();
        const auto id = origin.owner->declare_instance(origin.id, linkage, captured);
        instantiation_site site{ caller.file.scope.file_index, call.name, active_instance };
        const auto& syntax = context.function_syntax(origin.id);
        if (record_selection || syntax.extension)
            site.selection = template_source{ origin.id.file_index, origin.range.root.index };
        file.instantiation_sites.emplace(id.index, std::move(site));
        for (auto i = first_error; i < file.binding_diagnostics.size(); ++i) file.binding_diagnostics[i].instance = id;
        const bool runtime_pack = !syntax.parameters.empty() && syntax.parameters.back().pack;
        const auto& params = std::get<function_symbol>(context[id].value).parameters;
        auto argument_source = [&](node_id node, std::size_t position, bool type, type_symbol fallback, std::optional<std::size_t> scalar) -> pack_argument {
            if (bindings) {
                if (const auto* original = bindings->argument_source(caller.file, node)) return *original;
            }
            const auto* expression = type ? nullptr : caller.file.expression_for(node);
            return { caller.file.scope.file_index, call.name, caller.file.syntax.tree[node].span, position, type,
                     expression ? expression->type : fallback, expression ? expression->scalar : scalar };
        };
        const auto fixed = std::min({ syntax.parameters.size() - runtime_pack, call.arguments.size(), params.size() });
        const auto receiver = call.method && syntax.has_receiver();
        for (std::size_t i = receiver; i < fixed; ++i) {
            if (call.uses_default(i)) continue;
            const auto& param = context[params[i]];
            captured.parameter_sources.emplace(params[i].index, argument_source(call.arguments[i], i + 1 - receiver, false, std::get<parameter_symbol>(param.value).type, param.scalar));
        }
        const auto& inputs = runtime_pack ? call.arguments : call.template_arguments;
        if (inputs.size() >= captured.pack.size()) {
            const auto first = inputs.size() - captured.pack.size();
            for (std::size_t i = first; i < inputs.size(); ++i) {
                const auto& value = captured.pack[i - first];
                captured.pack_sources.push_back(argument_source(inputs[i], i + 1 - (runtime_pack && receiver), !runtime_pack, value.type, value.scalar));
            }
        }
        if (runtime_pack) {
            captured.parameter_pack = syntax.parameters.back().name.text(origin.owner->semantics.source);
            captured.parameters.assign(params.end() - captured.pack.size(), params.end());
        }
        context.functions.emplace(std::move(linkage), id);
        auto& arguments = context.files[id.file_index].function_arguments[id.index];
        for (const auto& arg : actual) arguments.push_back({ arg.type, arg.scalar, arg.value, arg.read_only, arg.record_template.name });
        instances.push_back({ std::move(actual), id, origin.id, std::move(captured.origins) });
        ++count;
        pending.push_back({ origin, id, std::move(captured) });
        return id;
    }
}
