#include <code_analysis/binding/templates.h>
#include <code_analysis/standard_library.h>
#include <code_analysis/binding/access.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>
#include "pattern_names.h"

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
            bool quoted = false;
            for (; end < list.size(); ++end) {
                const char c = list[end];
                if (quoted && c == '\\' && end + 1 < list.size()) { ++end; continue; }
                if (c == '"') quoted = !quoted;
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
                const auto target = path_name(alias.base.text(scope.source));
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
            file.binding_diagnostics.push_back({ span, file.syntax.language(message, values...) });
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

        type_symbol initializer_type(const file_semantics& owner, type_symbol type, const substitutions& values, node_id root, constant_value* constant = nullptr) {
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
                if (std::holds_alternative<lambda_expression>(syntax)) return error;
                visit_children(syntax, [&](node_id& child) { if (child.index < id.index) pending.push_back(child); });
            }
            compilation_unit_result scratch{};
            scratch.scope = owner.file.scope;
            scratch.syntax.language = owner.file.syntax.language;
            auto& nodes = scratch.syntax.tree.nodes;
            nodes.assign(tree.nodes.begin() + first, tree.nodes.begin() + root.index + 1);
            const auto& context = owner.context;
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                auto& syntax = nodes[i].value;
                visit_children(syntax, [&](node_id& child) { child.index -= first; });
                if (auto* call = std::get_if<call_expression>(&syntax)) {
                    if ((call->method && !call->implicit_receiver) || call->instruction != instruction_kind::none) continue;
                    const auto name = path_name(call->name.text(owner.source));
                    bool ambiguous = false;
                    const auto fn = context.lookup_call(scratch.scope, name, ambiguous);
                    if (fn != context.functions.end() && !ambiguous) scratch.bindings.emplace(i, fn->second);
                    if (call->implicit_receiver && call->method &&
                        (fn != context.functions.end() || owner.templates->has_record(scratch.scope, name) ||
                         context.declarations.resolve(scratch.scope, name, ambiguous) != error)) {
                        call->arguments.erase(call->arguments.begin());
                        call->method = false;
                    }
                } else if (std::holds_alternative<name_expression>(syntax)) {
                    const auto name = nodes[i].span.text(owner.source);
                    if (values.values.contains(name)) continue;
                    bool ambiguous = false;
                    auto constant = scratch.scope.lookup(context.constants, name, ambiguous);
                    if (!ambiguous && constant != context.constants.end()) scratch.constant_references.emplace(i, constant->second);
                }
            }
            file_semantics trial{ owner.context, scratch, owner.source };
            trial.templates = owner.templates;
            const auto result = trial.bind_field_initializer(type, values);
            if (constant && result != error) {
                if (const auto* value = scratch.expression_for(node_id{ root.index - first })) *constant = value->constant;
            }
            return result;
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
                constant_value value;
                if (is_integer(initializer_type(owner, type, values, node, &value))) {
                    const auto number = resize_integer(value, integer);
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
                if (record.is_union || record.erased() || record.cpp_object() || record.properties.contains(name.text(owner.source))) return false;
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

    std::optional<std::string> invalid_integer_width(const language_pack& language, std::string_view name, const substitutions* bindings) {
        while (name.starts_with("view ") || name.starts_with("volatile ")) name.remove_prefix(name.find(' ') + 1);
        if (!name.starts_with("bitint(") && !name.starts_with("ubitint(")) return {};
        name = name.substr(0, name.find(')') + 1);
        const auto spelling = bindings ? specialize_dimension(*bindings, name) : std::string(name);
        if (lookup_type(spelling) != type_symbol::error) return {};
        return language(msg::integer_width_limit, spelling, std::to_string(max_integer_width));
    }

    bool template_registry::pattern::operator==(const pattern& other) const {
        return type == other.type && read_only == other.read_only && parameter == other.parameter && pointers == other.pointers &&
               scalar == other.scalar && pack == other.pack && inferred == other.inferred &&
               record_template == other.record_template && equal_constants(value, other.value);
    }

    bool template_registry::constant_argument(pattern& result, const pattern& parameter, const bound_expression& input) {
        const auto inferred = input.type == null_pointer ? pointer_to(void_type) : input.type;
        const auto type = parameter.inferred ? inferred : parameter.type;
        if (!value_type(type) || std::holds_alternative<std::monostate>(input.constant)) return false;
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

    type_symbol substitutions::resolve(const file_semantics& owner, std::string_view name, bool& ambiguous, bool concrete_signature) const {
        if (const auto found = types.find(name); found != types.end()) return found->second;
        if (const auto* fn = deduction_for(owner).function_pattern(name)) {
            if (fn->abi == external_abi::invalid) return error;
            auto component = [&](source_span part) {
                const auto spelling = path_name(part.text(owner.source));
                const auto type = resolve(owner, spelling, ambiguous);
                if (ambiguous || scalar(owner, spelling)) return error;
                if (type == void_type || detail::closure_value_type(owner.context.declarations, type, concrete_signature)) return type;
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
            type = caller.templates && name.contains('<') ? caller.templates->record_type(caller, name, bindings, ambiguous, &applied)
                 : bindings ? bindings->resolve(caller, name, ambiguous)
                            : caller.context.declarations.resolve(caller.file.scope, name, ambiguous);
        }
        if (type != error) caller.file.substituted_types[argument.index] = type;
        else if (auto message = invalid_integer_width(caller.file.syntax.language, name, bindings))
            caller.file.binding_diagnostics.push_back({ node.span, *message });
        else diagnose(caller.file, node.span, ambiguous ? msg::ambiguous_name : msg::unknown_type, name);
        if (applied.type != error) return { type, applied.scalar, read_only || applied.read_only };
        return { type, bindings ? bindings->scalar(caller, name) : caller.context.declarations.scalar(caller.file.scope, name), read_only };
    }

    void template_registry::collect_records(std::size_t index, file_binding& binding) {
        auto& owner = binding.semantics;
        owner.templates = this;
        auto& file = owner.file;
        const auto& tree = file.syntax.tree;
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
                return !field.type.length || field.type.text(owner.source).contains('<');
            }))) records_with_deferred_fields.push_back(origin);
        }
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

    type_symbol template_registry::construct(file_semantics& caller, const call_expression& call, const substitutions* bindings, type_argument& applied) {
        const auto name = path_name(call.name.text(caller.source));
        bool ambiguous = false;
        const auto* bound = bindings ? bindings->record_template(name) : nullptr;
        if (bound && bound->arity != call.template_arguments.size()) {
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
        const auto& owner = primary.owner->semantics;
        if (const auto* variant = std::get_if<native_type_declaration>(&owner.file.syntax.tree[primary.range.root].value);
            variant && variant->enum_owner.length && !size && variant->fields->size() == call.arguments.size()) {
            const auto& decl = *variant;
            arguments inferred(params.size());
            for (std::size_t i = 0; i < params.size(); ++i) {
                for (std::size_t j = 0; j < call.arguments.size(); ++j) {
                    const auto* value = caller.file.expression_for(call.arguments[j]);
                    if (!value || value->type == error) return error;
                    const auto& field = (*decl.fields)[j];
                    const auto name = path_name(field.type.text(owner.source));
                    const auto type = deduction_for(owner).argument(name, {value->type, value->scalar, {}}, params[i].parameter);
                    if (!type || type->type == error || type->type == null_pointer || type->type == void_type) continue;
                    inferred[i].type = type->type;
                    inferred[i].scalar = type->scalar;
                    inferred[i].read_only = type->read_only;
                    inferred[i].value = type->value;
                    break;
                }
            }
            if (std::ranges::none_of(inferred, [](const pattern& arg) { return arg.type == error; })) {
                const auto type = instantiate_record(records.at(it->first), it->first, std::move(inferred));
                if (type == error) diagnose(caller.file, call.name, msg::record_template, name);
                return type;
            }
        }
        auto required = params.size() - params.back().pack;
        while (required && !params[required - 1].default_type.empty()) --required;
        if (size < required || (!params.back().pack && size > params.size())) {
            const auto span = size > params.size() ? caller.file.syntax.tree[call.template_arguments[params.size()]].span : call.name;
            diagnose(caller.file, span, params.back().pack ? msg::template_min_count : msg::template_count,
                     name, std::to_string(size < required ? required : params.size()), std::to_string(size));
            caller.file.binding_diagnostics.back().candidates.push_back(definition_site);
            return error;
        }
        arguments actual(size);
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
                else if (part == "true" || part == "false") value = { boolean, value_category::prvalue, part == "true" };
                else if (part == "null") value = { null_pointer, value_category::prvalue, static_address{} };
                else if (part.starts_with('"') && part.ends_with('"') && part.size() >= 2) {
                    token literal{ token_kind::string_literal, 0, part.size() };
                    literal.has_escapes = part.contains('\\');
                    std::string scratch;
                    value = { string, value_category::prvalue, std::make_shared<const std::string>(literal.string_value(part, scratch)) };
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
                    if (!digits.empty() && digits.find_first_not_of("0123456789") == digits.npos) {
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
                record.hierarchy() || record.erased() || record.abstract || record.cpp_object() || !record.variants.empty() ||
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
        }
        result += ">";
        return result;
    }

    type_argument template_registry::apply_type(family& group, const std::string& name, arguments actual) {
        if (!group.primary->declaration.scalar) return { instantiate_record(group, name, std::move(actual)), {} };
        for (const auto& [key, result] : group.aliases) if (key == actual) return result;
        const type_argument invalid{ error, {} };
        if (group.aliases.size() >= 256 || count >= 4096 || record_depth >= 128) return invalid;
        const auto* selected = select(group, actual);
        substitutions captured;
        if (!selected || !matches(selected->patterns, actual, &captured)) return invalid;

        const auto& origin = selected->declaration;
        const auto& owner = origin.owner->semantics;
        const auto& decl = std::get<scalar_declaration>(owner.file.syntax.tree[origin.range.root].value);
        const auto target = path_name(decl.base.text(owner.source));
        // Resolve the RHS in its declaring namespace. An unfinished entry
        // breaks recursive aliases without manufacturing a new record type.
        const auto slot = group.aliases.size();
        group.aliases.emplace_back(actual, invalid);
        ++record_depth;
        bool ambiguous = false;
        auto result = resolve_annotation(owner, target, captured, ambiguous);
        --record_depth;
        if (result.type == error || ambiguous || (decl.kind != scalar_kind::alias && result.scalar)) {
            group.aliases.erase(group.aliases.begin() + slot);
            return invalid;
        }
        if (decl.kind != scalar_kind::alias) {
            auto& scalars = context.declarations.scalars;
            const auto index = scalars.size();
            scalars.push_back({ applied_name(name, actual, slot), result.type, decl.kind, decl.lower, decl.upper, origin.id.file_index, origin.range.root.index });
            for (const auto& arg : actual) scalars.back().type_arguments.push_back({ arg.type, arg.scalar, arg.value, arg.read_only });
            if (decl.kind == scalar_kind::distinct) result.type = distinct_type(index);
            else result.scalar = index;
        }
        ++count;
        group.aliases[slot].second = result;
        return result;
    }

    type_symbol template_registry::instantiate_record(family& group, const std::string& name, arguments actual) {
        for (const auto& [key, type] : group.records) if (actual == key) return type;
        if (group.records.size() >= 256 || count >= 4096 || record_depth >= 128) return error;
        const auto* selected = select(group, actual);
        if (!selected) return error;
        substitutions captured;
        if (!matches(selected->patterns, actual, &captured)) return error;
        const auto& origin = selected->declaration;
        const auto& owner = origin.owner->semantics;
        // The native await operation reads a runtime-owned completion. A
        // same-named user class must never be interpreted as that storage.
        if (name == "std.concurrency.coroutine.coroutine" || name == "std.concurrency.coroutine.generator" || name == "std.concurrency.coroutine.generator_iterator") {
            static const auto library = [] {
                for (const auto& item : all_library_sources())
                    if (std::string_view(item.path) == "stdlib/concurrency/coroutine.jvav") return item.text;
                return std::string_view{};
            }();
            if (library.empty() || owner.source != library) return error;
        }
        if (name == "std.concurrency.async.awaitable") {
            static const auto library = [] {
                for (const auto& item : all_library_sources())
                    if (std::string_view(item.path) == "stdlib/concurrency/async.jvav") return item.text;
                return std::string_view{};
            }();
            if (owner.source != library) return error;
        }
        const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[origin.range.root].value);
        const auto slot = group.records.size();
        ++count;
        ++record_depth;
        native_type record{ applied_name(name, actual, slot), origin.id.file_index, origin.range.root.index, {} };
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
        --record_depth;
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
        if (record.cpp_object()) {
            // The C++ bridge copies scalars and UTF-8 strings. Proxies, views
            // and nonstandard integer widths have no adapter ABI.
            for (const auto& arg : actual) {
                const auto width = integer_width(arg.type);
                valid &= !arg.read_only && !arg.scalar && (is_floating(arg.type) || arg.type == char8 || arg.type == string ||
                    (is_integer(arg.type) && !is_character(arg.type) &&
                        (width == 8 || width == 16 || width == 32 || width == 64)));
            }
        }
        if (name == "std.memory.span" && !decl.is_class) {
            valid &= actual.size() == 1 && actual.front().type != void_type &&
                record.fields.size() == 2 && record.fields[0].first == "data" && record.fields[1].first == "length" &&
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
            validate_implementations(instance);
        }
        return instance;
    }

    std::string template_registry::extension_name(definition& origin, const function_declaration& fn) {
        auto& owner = origin.owner->semantics;
        auto& file = owner.file;
        const auto member = method_name(fn, owner.source);
        const auto receiver = path_name(fn.owner.text(owner.source));
        const auto open = receiver.find('<');
        bool ambiguous = false;
        if (open == receiver.npos) {
            const auto type = context.declarations.resolve(file.scope, receiver, ambiguous);
            if (type != error) return extension_key(member, type, context.declarations.scalar(file.scope, receiver));
            for (const auto& pattern : fn.patterns) {
                if (!ambiguous && !pattern.pack && !pattern.value_type && pattern.spelling.text(owner.source) == receiver)
                    return extension_key(member);
            }
        } else {
            auto base = file.scope.lookup_type_path(records, receiver.substr(0, open), ambiguous);
            if (base != records.end() && base->second.primary) {
                const auto count = base->second.primary->patterns.size();
                if (count <= fn.patterns.size()) {
                    std::string expected = receiver.substr(0, open + 1);
                    for (std::size_t i = 0; i < count; ++i) {
                        if (i) expected += ',';
                        expected += path_name(fn.patterns[i].spelling.text(owner.source));
                    }
                    if (receiver == expected + ">") {
                        origin.receiver_arguments = count;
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
        auto& semantics = binding.semantics;
        semantics.templates = this;
        auto& file = semantics.file;
        if (binding.template_members.empty()) return;
        auto count = binding.template_members.size();
        for (const auto range : binding.template_members)
            count += std::get<function_declaration>(file.syntax.tree[range.root].value).parameters.size();
        file.symbols.reserve(file.symbols.size() + count);
        for (const auto range : binding.template_members) {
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
        if (!specialization && !is_operator) {
            for (const auto& parameter : form.patterns) {
                signature += "$t" + std::to_string(static_cast<std::size_t>(parameter.type)) + (parameter.pack ? "..." : "");
                if (parameter.record_template.arity) signature += "$c" + std::to_string(parameter.record_template.arity);
            }
        }
        for (const auto& input : fn.parameters) {
            if (is_operator && input.reference) signature += input.borrow == borrow_kind::mut ? "$mutref" : "$ref";
            if (input.pack) signature += "$pack";
            append(parameter_type_name(input, source));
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
        const auto& form = *families.at(context.template_key(method)).primary;
        const auto& fn = context.function_syntax(method);
        const auto& owner = form.declaration.owner->semantics;
        const auto instance = context.declaring_receiver(receiver, method);
        const auto& args = context.declarations.native_definition(instance).type_arguments;
        std::string signature;
        // Alpha-rename method parameters, but substitute the arguments fixed
        // by the base specialization before comparing explicit inputs.
        for (const auto& p : std::span(form.patterns).subspan(std::min(args.size(), form.patterns.size()))) {
            signature += "$" + std::to_string(static_cast<std::size_t>(p.type)) + (p.pack ? "..." : "");
            if (p.record_template.arity) signature += "$c" + std::to_string(p.record_template.arity);
        }
        for (const auto& p : std::span(fn.parameters).subspan(1)) {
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
            return x.borrow == y.borrow && x.reference == y.reference && x.pack == y.pack && x.requires_constant == y.requires_constant &&
                   normalize(a, x) == normalize(b, y);
        });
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
            const auto annotation = syntax.value_type ? path_name(syntax.value_type->text(semantics.source)) : std::string{};
            const auto open = annotation.find('<');
            if (syntax.implicit) {
                item.parameter = implicit_parameter_key(syntax.spelling);
                parameters.insert(item.parameter);
            } else if (syntax.record_template_arity) {
                item.parameter = text.substr(0, text.find('<'));
                item.record_template.arity = syntax.record_template_arity;
                valid &= !item.parameter.empty() && !item.pack && item.parameter.find_first_of(".*[?(") == text.npos &&
                         parameters.insert(item.parameter).second;
            } else if (!origin.record && syntax.value_type && deduction_for(semantics).function_pattern(annotation)) {
                valid &= !text.empty() && !item.pack && parameters.insert(text).second;
                item.parameter = text;
                entry.callable_bounds.emplace(text, annotation);
            } else if (syntax.value_type && file.scope.lookup(interfaces, annotation.substr(0, open), ambiguous) != interfaces.end()) {
                valid &= !ambiguous && !text.empty() && !item.pack && parameters.insert(text).second;
                item.parameter = text;
                entry.interfaces.emplace_back(text, *syntax.value_type);
            } else if (open != annotation.npos && file.scope.lookup(concepts, annotation.substr(0, open), ambiguous) != concepts.end()) {
                valid &= !ambiguous && !text.empty() && !item.pack && parameters.insert(text).second;
                item.parameter = text;
                entry.bounds.push_back(*syntax.value_type);
            } else if (syntax.value_type) {
                item.parameter = text;
                value_parameters.insert(text);
                const auto& spelling = annotation;
                item.inferred = spelling == "auto";
                item.type = item.inferred ? void_type :
                    spelling.contains('<') && !origin.record ? record_type(semantics, spelling, nullptr, ambiguous) :
                    context.declarations.resolve(file.scope, spelling, ambiguous);
                if (!item.inferred && !value_type(item.type)) {
                    diagnose(file, *syntax.value_type, ambiguous ? msg::ambiguous_name :
                             item.type == error ? msg::unknown_type : msg::template_value_type, spelling);
                    return;
                }
                valid &= parameters.insert(text).second &&
                    context.declarations.resolve(file.scope, text, ambiguous) == error && !ambiguous && !text.empty() &&
                    text.find_first_of(".*[(") == text.npos;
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
            if (p.pack && (entry.patterns.empty() || !entry.patterns.back().pack || entry.patterns.back().type != error ||
                           p.type.text(semantics.source) != entry.patterns.back().parameter || &p != &params.back())) {
                diagnose(file, p.type, msg::template_pack_type);
                return;
            }
        }
        if (!valid) {
            diagnose(file, origin.name, msg::template_pattern, local);
            return;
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
        if (!origin.record && (context.function_syntax(origin.id).overloaded_operator != token_kind::bad_token ||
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
        for (const auto& [name, group] : records) {
            if (!group.primary || !context.functions.contains(name)) continue;
            const auto& origin = group.primary->declaration;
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
        for (auto type : concrete) validate_implementations(type);
    }

    void template_registry::publish_records(pending_types& pending) {
        validate_concepts();
        publish(records);
        // Specializations can depend on other aliases and supply types for later signatures.
        const substitutions empty;
        while (!pending.aliases.empty() || !pending.function_types.empty()) {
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
                if (!ref.target.contains('<') || function_type_spelling(ref.target) || !owners.contains(ref.file_index)) return false;
                auto& owner = owners.at(ref.file_index)->semantics;
                bool ambiguous = false;
                type_argument applied{ error, {} };
                const auto type = record_type(owner, ref.target, nullptr, ambiguous, &applied);
                if (type == error || ambiguous) return false;
                auto& entry = context.declarations.scalars[alias.first];
                entry.base = type;
                entry.alias_of = applied.scalar;
                entry.read_only = applied.read_only || read_only_pointer(ref.target);
                context.declarations.types.at(entry.name) = type;
                return true;
            });
            if (!added && !signatures) break;
            context.declarations.resolve_types(pending);
        }
        // Resolve each parent only after every template family is visible.
        for (const auto& [name, type] : context.declarations.types) {
            if (!is_native_type(type)) continue;
            const auto& record = context.declarations.native_definition(type);
            if (!owners.contains(record.file_index) || record.object || record.name != name) continue;
            auto& owner = owners.at(record.file_index)->semantics;
            const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[node_id{ record.node_index }].value);
            if (!decl.interfaces.empty()) resolve_bases(owner, {}, decl, type);
        }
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
                if (field.initializer) result = initializer_type(owner, type, values, *field.initializer);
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
            if (!ref || !ref->template_argument) {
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

    // Use the arguments already known at a call to type a closure. Leave
    // unknown results for its body. Only the subsequent full deduction may
    // select a definition, report conflicts or instantiate a function.
    std::optional<function_signature> template_registry::closure_signature(file_semantics& caller, const call_expression& call, symbol_id id,
        std::size_t argument, const substitutions* bindings, bool& concrete) {
        const auto family = families.find(context.template_key(id));
        if (family == families.end() || !family->second.primary) return {};
        const auto& primary = *family->second.primary;
        const auto& owner = primary.declaration.owner->semantics;
        const auto& fn = context.function_syntax(primary.declaration.id);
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
        const auto* signature = deduction_for(owner).function_pattern(spelling);
        substitutions known;
        const auto inherited = call.method && !fn.extension ? primary.declaration.receiver_arguments : 0;
        for (std::size_t i = 0; i < primary.patterns.size(); ++i) {
            const auto& pattern = primary.patterns[i];
            if (pattern.pack || pattern.type != error || pattern.record_template.arity) continue;
            if (i >= inherited && i - inherited < call.template_arguments.size()) {
                known.types[pattern.parameter] = template_type(caller, call.template_arguments[i - inherited], bindings).type;
                continue;
            }
            if (pattern.parameter == parameter_name && i >= inherited) concrete = true;
            for (std::size_t j = 0; j < call.arguments.size(); ++j) {
                if (j == argument) continue;
                const auto* value = caller.file.expression_for(call.arguments[j]);
                if (!value || value->type == error || value->type == null_pointer) continue;
                if (auto type = deduction_for(owner).component(parameter(j), value->type, pattern.parameter)) {
                    known.types[pattern.parameter] = *type;
                    break;
                }
            }
        }
        auto resolve = [&](source_span span) {
            bool ambiguous = false;
            const auto type = known.resolve(owner, path_name(span.text(owner.source)), ambiguous);
            return ambiguous ? error : type;
        };
        if (!signature) {
            bool ambiguous = false;
            const auto type = optional_base(known.resolve(owner, spelling, ambiguous));
            if (!ambiguous && is_function_pointer(type)) return context.declarations.signature(type);
            return {};
        }
        function_signature result{ signature->abi, {}, resolve(signature->result), signature->receiver };
        for (const auto part : signature->parameters) result.parameters.push_back(resolve(part));
        return result;
    }

    std::optional<template_registry::arguments> template_registry::deduce(file_semantics& caller, const call_expression& call, const candidate& primary, const substitutions* bindings, type_symbol desired, type_symbol reflected_owner) {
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
        const auto inherited = fn.extension ? 0 : receiver_args.size();
        const auto supplied = inherited + call.template_arguments.size();
        const auto length = runtime_pack ? call.arguments.size() - ordinary :
            pack && supplied > fixed ? supplied - fixed : 0;
        if (supplied > fixed + length || receiver_args.size() > fixed + length) {
            const auto maximum = fixed + length - std::min(inherited, fixed + length);
            const auto span = maximum < call.template_arguments.size()
                ? caller.file.syntax.tree[call.template_arguments[maximum]].span : call.name;
            diagnose(caller.file, span, msg::template_max_count, callee, std::to_string(maximum),
                     std::to_string(call.template_arguments.size()));
            return {};
        }
        arguments result(fixed + length);
        for (std::size_t i = 0; i < receiver_args.size(); ++i) {
            const auto& element = receiver_args[i];
            result[i].type = element.type;
            result[i].scalar = element.scalar;
            result[i].value = element.value;
            result[i].read_only = element.read_only;
        }
        for (std::size_t i = 0; i < result.size(); ++i) {
            const auto& param = primary.patterns[std::min(i, fixed)];
            auto& arg = result[i];
            if (arg.type != error) {
                if (fn.extension && i < call.template_arguments.size()) {
                    pattern explicit_arg;
                    if (!explicit_argument(explicit_arg, param, caller, call.template_arguments[i], bindings)) return {};
                    if (!(arg == explicit_arg)) {
                        diagnose(caller.file, caller.file.syntax.tree[call.template_arguments[i]].span, msg::template_receiver, param.parameter);
                        return {};
                    }
                }
                continue;
            }
            if (i >= inherited && i < supplied) {
                if (!explicit_argument(arg, param, caller, call.template_arguments[i - inherited], bindings)) return {};
                continue;
            }
            if (param.record_template.arity) {
                diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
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
                    if (expected != signed_type && expected != unsigned_type) continue;
                    const auto input = call.arguments[j];
                    const auto* value = caller.file.expression_for(input);
                    if (!value || value->type == error) return {};
                    const auto span = caller.file.syntax.tree[input].span;
                    const auto type = value->type;
                    if (!is_integer(type) || is_character(type) || is_unsigned_integer(type) != (expected == unsigned_type)) {
                        diagnose(caller.file, span, msg::template_no_type, argument_label(j), param.parameter, expected, type_name(context.declarations, { type, value->scalar }));
                        return {};
                    }
                    const auto width = static_cast<std::int32_t>(integer_width(type));
                    if (first && std::get<std::int32_t>(arg.value) != width) {
                        diagnose(caller.file, span, msg::template_width_conflict, callee, param.parameter, argument_label(*first), decimal(arg.value), argument_label(j), std::to_string(width));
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
                arg.type = fn.parameters.back().view_pack ? text_view(value->type) : value->type;
                arg.scalar = value->scalar;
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
                const auto deduced = deduction_for(primary.declaration.owner->semantics).argument(name, {expr->type, expr->scalar, {}}, param.parameter);
                if (!deduced || !std::holds_alternative<std::monostate>(deduced->value)) continue;
                const auto type = deduced->type;
                const auto span = caller.file.syntax.tree[call.arguments[j]].span;
                if (type == error || type == null_pointer || (type == void_type && context.declarations.callable_type(expr->type) == error)) {
                    const auto& parameter = fn.parameters[j];
                    const auto source = primary.declaration.owner->semantics.source;
                    const auto input = parameter.inferred_type ? parameter.name.text(source) : std::string_view(param.parameter);
                    const auto expected = parameter.inferred_type ? "auto" : parameter.type.text(source);
                    diagnose(caller.file, span.length ? span : call.name, msg::template_no_type, argument_label(j), input, expected, type_name(context.declarations, { expr->type, expr->scalar }));
                    return {};
                }
                if (first_match && (arg.type != type || arg.scalar != deduced->scalar || arg.read_only != deduced->read_only)) {
                    diagnose(caller.file, span, msg::template_argument_conflict, callee, param.parameter,
                             argument_label(*first_match), type_name(context.declarations, { arg.type, arg.scalar }),
                             argument_label(j), type_name(context.declarations, { type, deduced->scalar }));
                    return {};
                }
                if (!first_match) first_match = j;
                arg.type = type;
                arg.scalar = deduced->scalar;
                arg.read_only = deduced->read_only;
            }
            if (arg.type == error) {
                diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
                return {};
            }
        }
        if (!primary.callable_bounds.empty()) {
            substitutions known;
            for (std::size_t i = 0; i < fixed; ++i)
                known.types.emplace(primary.patterns[i].parameter, result[i].type);
            for (const auto& [name, bound] : primary.callable_bounds) {
                bool ambiguous = false;
                const auto required = known.resolve(primary.declaration.owner->semantics, bound, ambiguous, is_struct_type(known.types.at(name)));
                if (ambiguous || required == error || context.declarations.callable_type(known.types.at(name)) != required) {
                    diagnose(caller.file, call.name, msg::constraint_failure, callee, name + ": " + bound);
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

    type_symbol template_registry::indexed_iterator(type_symbol receiver) {
        const auto element = context.declarations.indexed_element(receiver);
        if (element == error) return error;
        const bool array = is_array_type(receiver);
        auto it = records.find(array ? "std.collections.array_iterator" : "std.collections.span_iterator");
        if (it == records.end() || !it->second.primary) return error;
        arguments args(array ? 2 : 1);
        args.back().type = element;
        if (array) args.front().type = receiver;
        if (it->second.primary->patterns.size() != args.size()) return error;
        const auto type = instantiate_record(it->second, it->first, std::move(args));
        if (array ? !is_class_type(type) : !is_struct_type(type)) return error;
        const auto& fields = context.declarations.native_definition(type).fields;
        if (fields.size() != 2 || fields[1].second != (array ? integer : usize_type)) return error;
        if (array ? fields[0].second != receiver :
            context.declarations.span_pointer(fields[0].second) != pointer_to(element, true)) return error;
        return type;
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
        for (const auto& [args, id] : instances) {
            if (args == actual) return id;
        }
        if (instances.size() >= 256 || count >= 4096) {
            diagnose(caller.file, call.name, msg::template_limit, name);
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
        probing_calls.push_back(primary);
        const auto* selected = select(group, actual, &failure, &candidates, enclosing);
        probing_calls.pop_back();
        if (!selected) {
            // Only an actual constraint failure is conclusive for completion.
            // Unresolved names and the recursion limits above remain unknown.
            if (rejected) *rejected = !failure.invalid && !failure.failed.empty();
            if (!failure.failed.empty()) {
                diagnose(caller.file, call.name, msg::constraint_failure, name, failure.failed);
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

        const bool selection = !group.specializations.empty() || !group.overloads.empty() || selected->constrained();
        return create_instance(caller, call, bindings, origin, std::move(actual), std::move(captured), key, instances, selection);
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
        instances.emplace_back(std::move(actual), id);
        ++count;
        pending.push_back({ origin, id, std::move(captured) });
        return id;
    }
}
