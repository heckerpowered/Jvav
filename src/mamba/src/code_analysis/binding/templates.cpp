#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/operators.h>
#include <messages.h>

#include <algorithm>
#include <bit>
#include <boost/charconv/from_chars.hpp>
#include <cmath>
#include <cctype>
#include <initializer_list>
#include <set>
#include <tuple>
#include <utility>

namespace mamba::detail {
    using enum type_symbol;

    namespace {
        const function_type_syntax* function_pattern(const file_semantics& owner, std::string_view spelling) {
            if (!function_type_spelling(spelling)) return nullptr;
            for (const auto& pattern : owner.file.syntax.tree.function_types)
                if (path_name(pattern.span.text(owner.source)) == spelling) return &pattern;
            return nullptr;
        }

        // Deduction follows the parsed signature, including the result of a
        // higher-order function. Repeated occurrences must agree.
        std::optional<type_symbol> deduce_component(const file_semantics& owner, std::string_view name, type_symbol actual, std::string_view parameter) {
            if (const auto* fn = function_pattern(owner, name)) {
                if (!is_function_pointer(actual)) return {};
                const auto& signature = owner.context.declarations.signature(actual);
                if (signature.parameters.size() != fn->parameters.size()) return {};
                auto result = deduce_component(owner, path_name(fn->result.text(owner.source)), signature.result, parameter);
                for (std::size_t i = 0; i < fn->parameters.size(); ++i) {
                    const auto part = deduce_component(owner, path_name(fn->parameters[i].text(owner.source)), signature.parameters[i], parameter);
                    if (!part) continue;
                    if (result && result != part) return error;
                    result = part;
                }
                return result;
            }
            if (name == parameter) return actual;
            if (!pointer_spelling(name)) return {};
            // Deduce the base, then apply the written qualifiers at each depth.
            // Only the outer pointer permits an implicit qualification conversion.
            const auto first = name.find('*', name.rfind('>') + 1);
            if (first == name.npos) return {};
            auto base = actual;
            for (const auto ch : name.substr(first)) {
                if (ch == '*') base = is_pointer(base) ? pointee(base) : error;
            }
            bool matched = false;
            const auto expected = storage_type(name, [&](std::string_view part) {
                matched = part == parameter;
                return matched ? base : error;
            });
            if (!matched) return {};
            return expected != error && conversion_to(actual, expected) ? base : error;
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

        // Substitute numeric dimensions here. Resolve the base type by identity
        // so a pointer to an instantiated record never depends on its spelling.
        std::string specialize_dimension(const substitutions& bindings, std::string_view name) {
            std::string result(name);
            const auto open = name.find_first_of("([");
            if (open != name.npos) {
                const auto close = name.find_first_of(")]", open);
                if (close != name.npos) {
                    const auto value = bindings.values.find(name.substr(open + 1, close - open - 1));
                    if (value != bindings.values.end()) result.replace(open + 1, close - open - 1, decimal(value->second.constant));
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

        bool equal_constants(const constant_value& a, const constant_value& b) {
            if (a.index() != b.index()) return false;
            if (auto number = std::get_if<double>(&a))
                return std::bit_cast<std::uint64_t>(*number) == std::bit_cast<std::uint64_t>(std::get<double>(b));
            if (auto text = std::get_if<constant_string>(&a)) return **text == *std::get<constant_string>(b);
            if (auto fields = std::get_if<constant_array>(&a))
                return std::ranges::equal((*fields)->elements, std::get<constant_array>(b)->elements, equal_constants);
            return a == b;
        }

        bool value_type(type_symbol type) {
            return is_integer(type) || type == boolean || type == real || is_enum_type(type) ||
                   (is_text(type) && !is_string_view(type)) || is_struct_type(type) || is_pointer(type);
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
               scalar == other.scalar && pack == other.pack && inferred == other.inferred && equal_constants(value, other.value);
    }

    bool template_registry::constant_argument(pattern& result, const pattern& parameter, const bound_expression& input) {
        const auto inferred = input.type == null_pointer ? pointer_to(void_type) : input.type;
        const auto type = parameter.inferred ? inferred : parameter.type;
        if (!value_type(type) || std::holds_alternative<std::monostate>(input.constant)) return false;
        if (input.scalar && context.declarations.scalars[*input.scalar].distinct() && !parameter.inferred) return false;
        result.type = type;
        if (parameter.inferred) result.scalar = input.scalar;
        if (type == input.type || (is_pointer(type) && input.type == null_pointer)) result.value = input.constant;
        else if (is_integer(type) && is_integer(input.type)) result.value = resize_integer(input.constant, type);
        else if (type == real && is_integer(input.type)) {
            auto value = input;
            value.conversion = implicit_conversion::integer_to_double;
            result.value = value.converted_constant();
        } else return false;
        if (const auto* number = std::get_if<double>(&result.value)) return std::isfinite(*number);
        return !std::holds_alternative<std::monostate>(result.value);
    }

    type_symbol substitutions::resolve(const file_semantics& owner, std::string_view name, bool& ambiguous) const {
        if (const auto found = types.find(name); found != types.end()) return found->second;
        if (const auto* fn = function_pattern(owner, name)) {
            if (fn->abi == external_abi::invalid) return error;
            auto component = [&](source_span part) {
                const auto spelling = path_name(part.text(owner.source));
                const auto type = resolve(owner, spelling, ambiguous);
                if (ambiguous || scalar(owner, spelling)) return error;
                if (type == void_type || function_value_type(type)) return type;
                return error;
            };
            function_signature signature{ fn->abi, {}, component(fn->result) };
            if (signature.result == error) return error;
            for (const auto parameter : fn->parameters) {
                const auto type = component(parameter);
                if (type == error || type == void_type) return error;
                signature.parameters.push_back(type);
            }
            return owner.context.declarations.intern_signature(std::move(signature));
        }
        if (owner.templates && name.contains('<')) return owner.templates->record_type(owner, name, this, ambiguous);
        if (name.ends_with('?')) return optional_of(resolve(owner, name.substr(0, name.size() - 1), ambiguous));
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

    std::optional<std::size_t> substitutions::scalar(const file_semantics& owner, std::string_view name) const {
        if (const auto found = scalars.find(name); found != scalars.end()) return found->second;
        return owner.context.declarations.scalar(owner.file.scope, name);
    }

    type_argument template_type(const file_semantics& caller, node_id argument, const substitutions* bindings) {
        const auto& node = caller.file.syntax.tree[argument];
        const auto spelling = path_name(node.span.text(caller.source));
        std::string_view name = spelling;
        const bool read_only = type_access(name, bindings) || caller.context.declarations.read_only_alias(caller.file.scope, name);
        bool ambiguous = false;
        const auto* ref = std::get_if<name_expression>(&node.value);
        auto type = error;
        if (ref && ref->template_argument) {
            if (bindings && bindings->elements.contains(argument.index)) {
                const auto& element = bindings->pack.at(bindings->elements.at(argument.index));
                if (name == bindings->pack_name && std::holds_alternative<std::monostate>(element.constant)) {
                    caller.file.substituted_types[argument.index] = element.type;
                    return { element.type, element.scalar, read_only || bindings->view_elements.contains(bindings->elements.at(argument.index)) };
                }
            }
            type = caller.templates && name.contains('<') ? caller.templates->record_type(caller, name, bindings, ambiguous)
                 : bindings ? bindings->resolve(caller, name, ambiguous)
                            : caller.context.declarations.resolve(caller.file.scope, name, ambiguous);
        }
        if (type != error) caller.file.substituted_types[argument.index] = type;
        else if (auto message = invalid_integer_width(caller.file.syntax.language, name, bindings))
            caller.file.binding_diagnostics.push_back({ node.span, *message });
        else diagnose(caller.file, node.span, ambiguous ? msg::ambiguous_name : msg::unknown_type, name);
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
            const auto* record = std::get_if<native_type_declaration>(&value);
            if (!record || !record->name.length) continue;
            definition origin{ { index, node.index }, &binding, { node.index, node }, record->name, true, record->is_class };
            if (!record->patterns.empty()) add_definition(origin, record->patterns, {});
            else if (record->fields && (record->is_class || std::ranges::any_of(*record->fields, [&](const auto& field) {
                return field.type.text(owner.source).contains('<');
            }))) records_with_deferred_fields.push_back(origin);
        }
    }

    bool template_registry::has_record(const namespace_scope& scope, std::string_view name, bool* ambiguous) const {
        bool conflict = false;
        const bool found = scope.lookup(records, name, conflict) != records.end();
        if (ambiguous) *ambiguous = conflict;
        // Keep ambiguous constructors on the template path for a precise diagnostic.
        return found || conflict;
    }

    type_symbol template_registry::construct(file_semantics& caller, const call_expression& call, const substitutions* bindings) {
        const auto name = path_name(call.name.text(caller.source));
        bool ambiguous = false;
        auto it = caller.file.scope.lookup(records, name, ambiguous);
        if (ambiguous) {
            diagnose(caller.file, call.name, msg::ambiguous_name, name);
            return error;
        }
        if (it == records.end() || !it->second.primary) return error;
        const auto& primary = it->second.primary->declaration;
        const template_source definition_site{ primary.id.file_index, primary.range.root.index };
        const auto& params = it->second.primary->patterns;
        const auto size = call.template_arguments.size();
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
        const auto type = instantiate_record(records.at(it->first), it->first, std::move(actual));
        if (type == error) {
            diagnose(caller.file, call.name, it->first.starts_with("cpp.") ? msg::cpp_element : msg::record_template, name);
            const auto& origin = selected->declaration;
            caller.file.binding_diagnostics.back().candidates.push_back({ origin.id.file_index, origin.range.root.index });
        }
        return type;
    }

    type_symbol template_registry::record_type(const file_semantics& caller, std::string_view name,
                                              const substitutions* bindings, bool& ambiguous) {
        if (pointer_spelling(name) || name.ends_with(']')) {
            return storage_type(name, [&](std::string_view base) {
                return record_type(caller, base, bindings, ambiguous);
            });
        }
        const auto open = name.find('<');
        if (open == name.npos || !name.ends_with('>') || record_depth >= 128) return error;
        auto it = caller.file.scope.lookup(records, name.substr(0, open), ambiguous);
        if (it == records.end() || !it->second.primary) return error;
        const auto& params = it->second.primary->patterns;
        auto list = name.substr(open + 1, name.size() - open - 2);
        arguments actual;
        // Split only at the outer commas of a type annotation. Constructor
        // expressions carry normal syntax nodes and go through construct().
        while (!list.empty()) {
            std::size_t end = 0, depth = 0;
            bool quoted = false;
            for (; end < list.size(); ++end) {
                const char c = list[end];
                if (quoted && c == '\\' && end + 1 < list.size()) { ++end; continue; }
                if (c == '"') quoted = !quoted;
                if (quoted) continue;
                if (c == ',' && !depth) break;
                if (c == '<' || c == '(') ++depth;
                if (c == '>' || c == ')') {
                    if (!depth) return error;
                    --depth;
                }
            }
            auto part = list.substr(0, end);
            if (part.empty() || depth || quoted || (actual.size() >= params.size() && !params.back().pack)) return error;
            const auto& param = params[std::min(actual.size(), params.size() - 1)];
            auto& arg = actual.emplace_back();
            if (param.type == error) {
                arg.read_only = type_access(part, bindings) || context.declarations.read_only_alias(caller.file.scope, part);
                if (part.contains('<')) {
                    ++record_depth;
                    arg.type = record_type(caller, part, bindings, ambiguous);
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
                else if (part == "nullptr") value = { null_pointer, value_category::prvalue, static_address{} };
                else if (part.starts_with('"') && part.ends_with('"') && part.size() >= 2) {
                    token literal{ token_kind::string_literal, 0, part.size() };
                    literal.has_escapes = part.contains('\\');
                    std::string scratch;
                    value = { string, value_category::prvalue, std::make_shared<const std::string>(literal.string_value(part, scratch)) };
                } else if (part.find_first_of(".eE") != part.npos && (part.front() == '-' || (part.front() >= '0' && part.front() <= '9'))) {
                    double number;
                    const auto last = part.data() + part.size();
                    const auto parsed = boost::charconv::from_chars(part.data(), last, number);
                    if (parsed.ec != std::errc{} || parsed.ptr != last) return error;
                    value = { real, value_category::prvalue, number };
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
            if (end == list.size()) break;
            list.remove_prefix(end + 1);
            if (list.empty()) return error;
        }
        if (!complete_record_arguments(*it->second.primary, actual)) return error;
        const auto type = instantiate_record(records.at(it->first), it->first, std::move(actual));
        if (type != error && (!bindings || (bindings->values.empty() && bindings->types.empty() && bindings->pack_name.empty())))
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

    type_symbol template_registry::instantiate_record(family& group, const std::string& name, arguments actual) {
        for (const auto& [key, type] : group.records) if (actual == key) return type;
        if (group.records.size() >= 256 || count >= 4096 || record_depth >= 128) return error;
        const auto* selected = select(group, actual);
        if (!selected) return error;
        substitutions captured;
        if (!matches(selected->patterns, actual, &captured)) return error;
        const auto& origin = selected->declaration;
        const auto& owner = origin.owner->semantics;
        const auto& decl = std::get<native_type_declaration>(owner.file.syntax.tree[origin.range.root].value);
        const auto slot = group.records.size();
        ++count;
        ++record_depth;
        native_type record{ name + "<", origin.id.file_index, origin.range.root.index, {} };
        record.implicit_copy = decl.implicit_copy;
        for (std::size_t i = 0; i < actual.size(); ++i) {
            const auto& arg = actual[i];
            if (i) record.name += ", ";
            if (arg.read_only && !is_pointer(arg.type)) record.name += "view ";
            if (std::holds_alternative<std::monostate>(arg.value))
                record.name += arg.scalar ? context.declarations.scalars[*arg.scalar].name : context.declarations.spelling(arg.type);
            else if (auto flag = std::get_if<bool>(&arg.value)) record.name += *flag ? "true" : "false";
            else if (auto real_value = std::get_if<double>(&arg.value)) record.name += std::to_string(*real_value);
            else if (auto text = std::get_if<constant_string>(&arg.value)) record.name += "\"" + **text + "\"";
            else if (is_integer(arg.type)) record.name += decimal(arg.value);
            else record.name += context.declarations.spelling(arg.type) + "#" + std::to_string(slot);
            if (arg.read_only && is_pointer(arg.type)) record.name += " view";
        }
        record.name += ">";
        // Publish identity before resolving fields. A pointer can name this
        // incomplete instance, but embedding it by value would require its size.
        const auto index = context.declarations.native_types.size();
        const auto base = decl.is_class ? first_class_type : first_struct_type;
        const auto instance = static_cast<type_symbol>(base + index);
        group.records.emplace_back(actual, instance);
        context.declarations.native_types.push_back(record);
        bool valid = true;
        std::set<std::string_view> names;
        for (const auto& field : *decl.fields) {
            bool ambiguous = false;
            const auto spelling = path_name(field.type.text(owner.source));
            const auto type = captured.resolve(owner, spelling, ambiguous);
            const auto element = is_fixed_array(type) ? fixed_element(type) : type;
            const auto local = field.name.text(owner.source);
            if (!names.insert(local).second || captured.scalar(owner, spelling) ||
                !field_type(type, decl.is_class) ||
                (is_struct_type(element) && context.declarations.native_definition(element).fields.empty())) {
                valid = false;
                break;
            }
            record.fields.emplace_back(local, type);
            record.access.push_back(captured.view_types.contains(spelling) || context.declarations.read_only_alias(owner.file.scope, spelling) ? field_access::val : field.access);
        }
        --record_depth;
        if (record.cpp_object()) {
            // The C++ bridge copies scalars and UTF-8 strings. Proxies, views
            // and nonstandard integer widths have no adapter ABI.
            for (const auto& arg : actual) {
                const auto width = integer_width(arg.type);
                valid &= !arg.read_only && !arg.scalar && (arg.type == real || arg.type == char8 || arg.type == string ||
                    (is_integer(arg.type) && !is_character(arg.type) &&
                        (width == 8 || width == 16 || width == 32 || width == 64)));
            }
        }
        if (name == "std.collections.vector" && decl.is_class) {
            valid &= actual.size() == 2 && record.fields.empty() && !actual[0].read_only && !actual[0].scalar &&
                !actual[1].read_only && is_struct_type(actual[1].type) && pointer_to(actual[0].type) != error &&
                context.declarations.layout_of(actual[0].type).size != 0;
            if (valid) {
                record.vector_element = actual[0].type;
                record.vector_allocator = actual[1].type;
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
        context.declarations.native_types[index] = std::move(record);
        auto& arguments = owner.file.record_arguments[instance];
        for (const auto& arg : actual) arguments.push_back({ arg.type, arg.scalar, arg.value, arg.read_only });
        if (published) validate_implementations(instance);
        return instance;
    }

    std::string template_registry::extension_name(definition& origin, const function_declaration& fn) {
        auto& owner = origin.owner->semantics;
        auto& file = owner.file;
        const auto member = fn.name.text(owner.source);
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
            auto base = file.scope.lookup(records, receiver.substr(0, open), ambiguous);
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
        for (const auto range : binding.template_members) {
            const auto& fn = std::get<function_declaration>(file.syntax.tree[range.root].value);
            const auto local = fn.name.text(semantics.source);
            auto name = qualify(file.scope.name, local);
            const symbol_id id{ index, file.symbols.size() };
            definition origin{ id, &binding, range, fn.name };
            if (fn.interface_default) {
                name = method_key(qualify(file.scope.name, fn.owner.text(semantics.source)), local);
                defaults.try_emplace(name, origin);
                template_definition info{ { index, range.root.index }, {} };
                for (const auto& pattern : std::span(fn.patterns).subspan(1))
                    info.parameters.push_back(pattern.spelling);
                file.template_definitions.emplace(range.root.index, std::move(info));
            } else if (fn.extension) {
                auto key = extension_name(origin, fn);
                if (key.empty()) continue;
                name = qualify(file.scope.name, key);
            } else if (fn.owner.length) {
                name = method_key(qualify(file.scope.name, fn.owner.text(semantics.source)), local);
            }
            if (fn.contracts.file_private) name = private_name(name, index);
            file.bindings.emplace(range.root.index, id);
            file.symbols.push_back({ name, fn.name, function_symbol{ range.root, error, {} } });
            function_symbol signature{ range.root, error, {} };
            for (const auto& p : fn.parameters) {
                signature.parameters.push_back({ index, file.symbols.size() });
                file.symbols.push_back({ fn.has_receiver() && !p.name.length ? "this" : std::string(p.name.text(semantics.source)), p.name,
                                         parameter_symbol{ id, error, p.requires_constant, p.borrow } });
            }
            signature.variadic = !fn.parameters.empty() && fn.parameters.back().pack;
            file.symbols[id.index].value = std::move(signature);
            semantics.bind_defaults(id);

            if (!fn.interface_default) add_definition(origin, fn.patterns, fn.parameters);
        }
    }

    void template_registry::add_definition(definition origin, std::span<const template_pattern> patterns,
                                           std::span<const parameter> params) {
        auto& binding = *origin.owner;
        auto& semantics = binding.semantics;
        auto& file = semantics.file;
        const auto local = origin.name.text(semantics.source);
        const auto name = origin.record ? qualify(file.scope.name, local) : context[origin.id].name;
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
            } else if (text == "nullptr") {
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
        auto& group = (origin.record ? records : families)[name];
        if (!primary) group.specializations.push_back(std::move(entry));
        else if (!group.primary) group.primary = std::move(entry);
        else if (origin.record || (!entry.constrained() && !group.primary->constrained()))
            diagnose(file, origin.name, msg::duplicate_declaration, local);
        else {
            // A single deduction signature is shared by all constrained forms.
            const auto& base = *group.primary;
            const auto& other = context.function_syntax(base.declaration.id);
            auto normalize = [](const candidate& candidate, const parameter& p) {
                auto text = parameter_type_name(p, candidate.declaration.owner->semantics.source);
                for (std::size_t i = 0; i < candidate.patterns.size(); ++i) {
                    const auto& name = candidate.patterns[i].parameter;
                    if (name.empty()) continue;
                    auto part = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
                    for (std::size_t pos = 0; (pos = text.find(name, pos)) != text.npos; ) {
                        const auto end = pos + name.size();
                        if ((!pos || !part(text[pos - 1])) && (end == text.size() || !part(text[end])))
                            text.replace(pos, name.size(), "$" + std::to_string(i));
                        ++pos;
                    }
                }
                return text;
            };
            if (!std::ranges::equal(base.patterns, entry.patterns, [](const pattern& a, const pattern& b) {
                    return a.type == b.type && a.pack == b.pack && a.inferred == b.inferred;
                }) || !std::ranges::equal(other.parameters, params, [&](const parameter& a, const parameter& b) {
                    return a.borrow == b.borrow && a.pack == b.pack && a.requires_constant == b.requires_constant &&
                           normalize(base, a) == normalize(entry, b);
                })) {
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
        publish(families);
        published = true;
        std::vector<type_symbol> concrete;
        for (const auto& [name, type] : context.declarations.types)
            if (is_struct_type(type) || is_class_type(type)) concrete.push_back(type);
        for (const auto& [name, group] : records)
            for (const auto& [args, type] : group.records) if (type != error) concrete.push_back(type);
        for (auto type : concrete) validate_implementations(type);
    }

    void template_registry::publish_records(pending_types& pending) {
        validate_concepts();
        publish(records);
        // Specializations can depend on other aliases and supply types for later signatures.
        while (!pending.aliases.empty()) {
            const auto added = std::erase_if(pending.aliases, [&](const auto& alias) {
                const auto& ref = alias.second;
                if (!ref.target.contains('<') || !owners.contains(ref.file_index)) return false;
                auto& owner = owners.at(ref.file_index)->semantics;
                bool ambiguous = false;
                const auto type = record_type(owner, ref.target, nullptr, ambiguous);
                if (type == error || ambiguous) return false;
                auto& entry = context.declarations.scalars[alias.first];
                entry.base = type;
                entry.read_only = read_only_pointer(ref.target);
                context.declarations.types.at(entry.name) = type;
                return true;
            });
            if (!added) break;
            context.declarations.resolve_types(pending);
        }
        // A non-template record can have a field whose type is a specialization
        // declared in another file. Resolve it after all families are visible.
        const substitutions empty;
        bool deferred_layouts = false;
        for (const auto& origin : records_with_deferred_fields) {
            const auto& owner = origin.owner->semantics;
            auto& file = owner.file;
            const auto name = qualify(file.scope.name, origin.name.text(owner.source));
            const auto type = context.declarations.types.at(name);
            if (!is_class_type(type) && !is_struct_type(type)) continue;
            const auto index = static_cast<std::size_t>(type) - (is_class_type(type) ? first_class_type : first_struct_type);
            const auto& decl = std::get<native_type_declaration>(file.syntax.tree[origin.range.root].value);
            const auto& current = context.declarations.native_types[index];
            if (current.file_index != origin.id.file_index || current.node_index != origin.range.root.index) continue;
            for (std::size_t i = 0; i < decl.fields->size(); ++i) {
                const auto span = (*decl.fields)[i].type;
                const auto spelling = path_name(span.text(owner.source));
                if (!decl.is_class && !spelling.contains('<')) continue;
                bool ambiguous = false;
                const auto field = empty.resolve(owner, spelling, ambiguous);
                if (context.declarations.incomplete(field)) {
                    diagnose(file, span, msg::incomplete_structure, spelling);
                    continue;
                }
                if (!decl.is_class && !native_field_type(field)) {
                    file.binding_diagnostics.push_back({ span, file.syntax.language(msg::native_fields) });
                    continue;
                }
                if (empty.scalar(owner, spelling) || !field_type(field, true)) {
                    diagnose(file, span, msg::class_field_type, spelling);
                    continue;
                }
                // Nested instantiation may have reallocated native_types.
                context.declarations.native_types[index].fields[i].second = field;
                deferred_layouts |= !decl.is_class;
            }
        }
        if (deferred_layouts) context.declarations.resolve_record_layouts();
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
            if (!primary.declaration.record) publish_functions(context, { &id, 1 }, primary.declaration.owner->semantics.source);
            if ((primary.declaration.record && context.declarations.types.contains(name)) ||
                (!primary.declaration.record && records.contains(name)))
                diagnose(primary.declaration.owner->semantics.file, primary.declaration.name, msg::duplicate_declaration, name);
            std::vector<candidate> valid;
            for (auto& spec : group.specializations) {
                auto& file = spec.declaration.owner->semantics.file;
                const auto span = spec.declaration.name;
                file.template_definitions.at(spec.declaration.range.root.index).primary =
                    { id.file_index, primary.declaration.range.root.index };
                const auto fixed = primary.patterns.size() - primary.patterns.back().pack;
                const auto local = span.text(spec.declaration.owner->semantics.source);
                const auto& node = file.syntax.tree[spec.declaration.range.root];
                const auto& patterns = spec.declaration.record ? std::get<native_type_declaration>(node.value).patterns
                                                             : std::get<function_declaration>(node.value).patterns;
                const auto before = file.binding_diagnostics.size();
                if (primary.declaration.is_class != spec.declaration.is_class) {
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
        const bool variadic = patterns.back().pack;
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
                if (std::holds_alternative<std::monostate>(arg.value)) result->types.emplace(name, arg.type);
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
        if (text == "nullptr" && constant_argument(arg, param, { null_pointer, value_category::prvalue, static_address{} }))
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
    std::optional<function_signature> template_registry::closure_signature(file_semantics& caller, const call_expression& call, symbol_id id, std::size_t argument, const substitutions* bindings) {
        const auto family = families.find(context[id].name);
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
        const auto spelling = parameter(argument);
        const auto* signature = function_pattern(owner, spelling);
        substitutions known;
        for (std::size_t i = 0; i < primary.patterns.size(); ++i) {
            const auto& pattern = primary.patterns[i];
            if (pattern.pack || pattern.type != error) continue;
            if (i < call.template_arguments.size()) {
                known.types[pattern.parameter] = template_type(caller, call.template_arguments[i], bindings).type;
                continue;
            }
            for (std::size_t j = 0; j < call.arguments.size(); ++j) {
                if (j == argument) continue;
                const auto* value = caller.file.expression_for(call.arguments[j]);
                if (!value || value->type == error || value->type == null_pointer) continue;
                if (auto type = deduce_component(owner, parameter(j), value->type, pattern.parameter)) {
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
            const auto type = known.resolve(owner, spelling, ambiguous);
            if (!ambiguous && is_function_pointer(type)) return context.declarations.signature(type);
            return {};
        }
        function_signature result{ signature->abi, {}, resolve(signature->result) };
        for (const auto part : signature->parameters) result.parameters.push_back(resolve(part));
        return result;
    }

    std::optional<template_registry::arguments> template_registry::deduce(
        file_semantics& caller, const call_expression& call, const candidate& primary, const substitutions* bindings) {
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
        const bool pack = primary.patterns.back().pack;
        const bool runtime_pack = !fn.parameters.empty() && fn.parameters.back().pack;
        const auto fixed = primary.patterns.size() - pack;
        const auto ordinary = fn.parameters.size() - runtime_pack;
        if (call.arguments.size() < ordinary || (!runtime_pack && call.arguments.size() != ordinary)) return {};
        std::span<const template_argument> receiver_args;
        if (call.method && fn.has_receiver() && (!fn.extension || primary.declaration.receiver_arguments)) {
            const auto receiver = caller.file.expression_for(call.arguments.front())->type;
            const auto& record = context.declarations.native_definition(receiver);
            const auto& instances = context.files[record.file_index].record_arguments;
            if (const auto it = instances.find(receiver); it != instances.end()) receiver_args = it->second;
        }
        // Instance calls inherit the owner's arguments from the receiver.
        // Static calls supply or deduce them with the member's own arguments.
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
                    if (!is_integer(type) || is_character(type) || is_unsigned_integer(type) != (expected == unsigned_type) ||
                        (value->scalar && context.declarations.scalars[*value->scalar].distinct())) {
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
                const auto* expr = caller.file.expression_for(call.arguments[j]);
                if (!expr || expr->type == error) return {};
                const auto deduced = deduce_component(primary.declaration.owner->semantics, name, expr->type, param.parameter);
                if (!deduced) continue;
                const auto type = *deduced;
                const auto span = caller.file.syntax.tree[call.arguments[j]].span;
                if (type == error || type == null_pointer || (type == void_type && !is_function_pointer(expr->type))) {
                    const auto& parameter = fn.parameters[j];
                    const auto source = primary.declaration.owner->semantics.source;
                    const auto input = parameter.inferred_type ? parameter.name.text(source) : std::string_view(param.parameter);
                    const auto expected = parameter.inferred_type ? "auto" : parameter.type.text(source);
                    diagnose(caller.file, span.length ? span : call.name, msg::template_no_type, argument_label(j), input, expected, type_name(context.declarations, { expr->type, expr->scalar }));
                    return {};
                }
                if (first_match && (arg.type != type || arg.scalar != expr->scalar)) {
                    diagnose(caller.file, span, msg::template_argument_conflict, callee, param.parameter,
                             argument_label(*first_match), type_name(context.declarations, { arg.type, arg.scalar }),
                             argument_label(j), type_name(context.declarations, { type, expr->scalar }));
                    return {};
                }
                if (!first_match) first_match = j;
                arg.type = type;
                arg.scalar = expr->scalar;
            }
            if (arg.type == error) {
                diagnose(caller.file, call.name, msg::template_deduction, param.parameter, callee);
                return {};
            }
        }
        return result;
    }

    std::optional<symbol_id> template_registry::instantiate(file_semantics& caller, const call_expression& call,
                                                             symbol_id primary, const substitutions* bindings) {
        const auto key = context[primary].name;
        auto& group = families.at(key);
        const auto first_diagnostic = caller.file.binding_diagnostics.size();
        auto actual = deduce(caller, call, *group.primary, bindings);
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

    bool template_registry::prepare_vector(file_semantics& caller, source_span site, type_symbol type) {
        if (context.vector_providers.contains(type)) return true;
        const auto& vector = context.declarations.native_definition(type);
        const auto allocator = vector.vector_allocator;
        const auto element = vector.vector_element;
        if (!is_struct_type(allocator)) return false;
        const auto& state = context.declarations.native_definition(allocator);
        if (!state.fields.empty() && !context.declarations.layout_of(allocator).size) return false;
        // The runtime holds one allocator value and calls its concrete methods
        // through their native receiver ABI, including during final release.
        auto resolve = [&](std::string_view member, type_symbol result, std::initializer_list<type_symbol> params)
                -> std::optional<symbol_id> {
            const auto& record = context.declarations.native_definition(allocator);
            auto id = context.find_function(method_key(record.name, member));
            if (!id) return {};
            if (!context.function_syntax(*id).patterns.empty()) {
                const auto& instances = context.files[record.file_index].record_arguments;
                const auto pos = instances.find(allocator);
                if (pos == instances.end()) return {};
                arguments args;
                for (const auto& input : pos->second) {
                    auto& arg = args.emplace_back();
                    arg.type = input.type;
                    arg.scalar = input.scalar;
                    arg.value = input.value;
                    arg.read_only = input.read_only;
                }
                const auto& group = families.at(context[*id].name);
                if (!matches(group.primary->patterns, args)) return {};
                id = instantiate_selected(caller, call_expression{ site, {} }, *id, nullptr, std::move(args));
                if (!id) return {};
            }
            const auto& decl = context.function_syntax(*id);
            const auto& fn = std::get<function_symbol>(context[*id].value);
            if (!decl.has_receiver() || !decl.declared_noexcept || decl.has_constant_parameters() ||
                decl.evaluation != evaluation_policy::ordinary || decl.contracts.noreturn || fn.variadic ||
                fn.return_type != result || fn.parameters.size() != params.size() + 1 || context[*id].scalar) return {};
            const auto& self = std::get<parameter_symbol>(context[fn.parameters.front()].value);
            if (self.type != allocator || self.borrow == borrow_kind::none) return {};
            std::size_t i = 1;
            for (const auto expected : params) {
                const auto& symbol = context[fn.parameters[i++]];
                const auto& p = std::get<parameter_symbol>(symbol.value);
                if (p.type != expected || p.borrow != borrow_kind::none || symbol.scalar) return {};
            }
            return id;
        };
        const auto allocate = resolve("allocate", pointer_to(element), { usize_type });
        const auto release = resolve("deallocate", void_type, { pointer_to(element), usize_type });
        if (!allocate || !release) return false;
        context.vector_providers.emplace(type, compilation_context::vector_provider{ *allocate, *release });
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

    std::optional<symbol_id> template_registry::instantiate_selected(file_semantics& caller, const call_expression& call,
                                                                    symbol_id primary, const substitutions* bindings, arguments actual) {
        const auto key = context[primary].name;
        auto& group = families.at(key);
        const auto name = call.name.text(caller.source);
        for (const auto& [args, id] : group.instances) {
            if (args == actual) return id;
        }
        if (group.instances.size() >= 256 || count >= 4096) {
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
        const auto* selected = select(group, actual, &failure, &candidates);
        probing_calls.pop_back();
        if (!selected) {
            if (!failure.failed.empty()) {
                diagnose(caller.file, call.name, msg::constraint_failure, name, failure.failed);
                if (failure.note) caller.file.binding_diagnostics.back().requirements.push_back(std::move(*failure.note));
            }
            else diagnose(caller.file, call.name, group.overloads.empty() ? msg::template_ambiguous : msg::constraint_ambiguous, name);
            caller.file.binding_diagnostics.back().candidates = std::move(candidates);
            return {};
        }
        substitutions captured;
        matches(selected->patterns, actual, &captured);
        const auto& origin = selected->declaration;
        if (origin.id != primary && std::ranges::none_of(group.overloads, [&](const auto& c) { return &c == selected; })) {
            substitutions original;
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

        // '$' cannot occur in a source identifier. Keep value specialization
        // suffixes distinct from the existing constexpr parameter numbering.
        auto linkage = key + "$T" + std::to_string(group.instances.size());
        auto& file = origin.owner->semantics.file;
        const auto first_error = file.binding_diagnostics.size();
        const auto id = origin.owner->declare_instance(origin.id, linkage, captured);
        instantiation_site site{ caller.file.scope.file_index, call.name, active_instance };
        const auto& syntax = context.function_syntax(origin.id);
        if (!group.specializations.empty() || !group.overloads.empty() || selected->constrained() || syntax.extension)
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
        for (std::size_t i = call.method; i < fixed; ++i) {
            const auto& param = context[params[i]];
            captured.parameter_sources.emplace(params[i].index, argument_source(call.arguments[i], i + 1 - call.method, false, std::get<parameter_symbol>(param.value).type, param.scalar));
        }
        const auto& inputs = runtime_pack ? call.arguments : call.template_arguments;
        if (inputs.size() >= captured.pack.size()) {
            const auto first = inputs.size() - captured.pack.size();
            for (std::size_t i = first; i < inputs.size(); ++i) {
                const auto& value = captured.pack[i - first];
                captured.pack_sources.push_back(argument_source(inputs[i], i + 1 - (runtime_pack && call.method), !runtime_pack, value.type, value.scalar));
            }
        }
        if (runtime_pack) {
            captured.parameter_pack = syntax.parameters.back().name.text(origin.owner->semantics.source);
            captured.parameters.assign(params.end() - captured.pack.size(), params.end());
        }
        context.functions.emplace(std::move(linkage), id);
        auto& arguments = context.files[id.file_index].function_arguments[id.index];
        for (const auto& arg : actual) arguments.push_back({ arg.type, arg.scalar, arg.value, arg.read_only });
        group.instances.emplace_back(std::move(actual), id);
        ++count;
        pending.push_back({ origin, id, std::move(captured) });
        return id;
    }
}
