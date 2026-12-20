#include <analysis.h>
#include <messages.h>

#include <algorithm>
#include <iterator>

namespace jvav {
    using namespace mamba;

    namespace {
        std::string number(decimal_bound n) {
            return (n.negative ? "-" : "") + std::to_string(n.magnitude);
        }

        std::string builtin_description(type_symbol type) {
            if (is_text(type)) {
                const auto encoding = "UTF-" + std::to_string(integer_width(text_unit(type)));
                if (is_string_view(type)) return "A read-only " + encoding + " slice. The source must stay alive and unchanged while the view is in use.";
                return "Immutable " + encoding + " text. Indexing reads one code unit. Equality compares the exact encoded contents.";
            }
            if (is_character(type)) {
                auto result = "One unsigned UTF-" + std::to_string(integer_width(type)) + " code unit.";
                if (type == type_symbol::char8) result += " The names `char` and `char8` denote the same type.";
                return result;
            }
            if (is_integer(type)) {
                const auto width = integer_width(type);
                const bool unsigned_value = is_unsigned_integer(type);
                std::string result = unsigned_value ? "An unsigned " : "A signed ";
                result += std::to_string(width) + "-bit integer";
                result += unsigned_value ? "." : " in two's complement representation.";
                if (const auto bounds = integer_type_bounds(type); bounds.lower && bounds.upper) {
                    result += "\n\nValues range from `" + number(*bounds.lower) + "` through `" + number(*bounds.upper) + "`, inclusive.";
                } else {
                    result += unsigned_value ? "\n\nAll bits contribute to the value." : "\n\nThe width includes the sign bit.";
                }
                if (type == type_symbol::integer) result += " The names `int` and `int32` denote the same type.";
                return result;
            }
            switch (type) {
                case type_symbol::real:
                    return "A double-precision floating-point number in the IEEE 754 binary64 format.\n\n"
                           "An integer with a width of up to 32 bits converts implicitly to `double` without losing precision.";
                case type_symbol::boolean:
                    return "A Boolean value, either `true` or `false`.\n\n"
                           "Conditions require a Boolean expression. For an integer count, write `count != 0` to test whether it is nonzero.";
                case type_symbol::void_type:
                    return "A function that omits its result type has type `void` as its result and returns no value.\n\n"
                           "Such a function may reach the end of its body or use `return` without an expression. Variables and parameters cannot have type `void`.";
                case type_symbol::machine_operand:
                    return "A compile-time description of a value used to select instructions. Passing it to a register parameter requests a register from the matching array. Its physical encoding becomes available after allocation.";
                default: return {};
            }
        }

        std::string format_comment(std::string_view body) {
            std::string result;
            bool paragraph = false;
            while (!body.empty()) {
                const auto end = body.find_first_of("\r\n");
                auto line = body.substr(0, end);
                body.remove_prefix(line.size());
                if (body.starts_with('\r')) body.remove_prefix(1);
                if (body.starts_with('\n')) body.remove_prefix(1);

                line.remove_prefix(std::min(line.size(), line.find_first_not_of(" \t")));
                if (line == "*" || line.starts_with("* ") || line.starts_with("*\t")) line.remove_prefix(1);
                line.remove_prefix(std::min(line.size(), line.find_first_not_of(" \t")));
                line = line.substr(0, line.find_last_not_of(" \t") + 1);
                if (line.empty()) {
                    paragraph = true;
                    continue;
                }
                if (!result.empty()) result += paragraph ? "\n\n" : "\n";
                paragraph = false;
                // Keep inline code and emphasis. Source comments must not
                // introduce links, remote images or HTML into the tooltip.
                for (const char c : line) {
                    if (c == '\\' || c == '[' || c == ']' || c == '<' || c == '>') result += '\\';
                    result += c;
                }
            }
            return result;
        }

        void append_integer_flow(std::string& code, const symbol& item, const integer_flow& flow) {
            if (const auto* value = std::get_if<decimal_bound>(&flow.values)) {
                // Keep a known parameter value distinct from a declared default.
                code += std::holds_alternative<variable_symbol>(item.value) ? " = " : "\n    " + item.name + " == ";
                code += number(*value);
                return;
            }
            const auto* choices = std::get_if<std::vector<decimal_bound>>(&flow.values);
            std::string_view separator = "\n    ";
            auto append = [&](std::string_view op, std::string_view value) {
                code += separator;
                code += item.name;
                code += op;
                code += value;
                separator = choices ? " || " : " && ";
            };
            if (choices) {
                for (auto n : *choices) append(" == ", number(n));
                return;
            }
            const auto& bounds = std::get<integer_flow::bounds>(flow.values);
            auto range_type = bounds.widened_from;
            // A pair of guards can establish a full-width range without a cast.
            if (bounds.lower && bounds.upper && range_type == type_symbol::error) {
                for (const auto width : { 8u, 16u, 32u }) {
                    const auto candidate = integer_type(width, !bounds.lower->negative);
                    const auto limits = integer_type_bounds(candidate);
                    if (bounds.lower == limits.lower && bounds.upper == limits.upper) {
                        range_type = candidate;
                        break;
                    }
                }
            }
            // Only a type name can qualify a limit in an expression.
            const auto builtin = std::ranges::find(builtin_types, range_type, &builtin_type::type);
            auto endpoint = [&](decimal_bound value, std::string_view member) {
                if (builtin == std::end(builtin_types) || integer_limit(range_type, member) != value) return number(value);
                // Spell out the width even when the source used the alias int.
                const auto type = range_type == type_symbol::integer ? "int32" : builtin->name;
                return std::string(type) + "." + std::string(member);
            };
            if (bounds.lower) append(" >= ", endpoint(*bounds.lower, "min_value"));
            if (bounds.upper) append(" <= ", endpoint(*bounds.upper, "max_value"));
            if (bounds.excluded) append(" != ", number(*bounds.excluded));
        }

        std::string source_label(std::string_view uri, std::size_t line) {
            const auto name = uri.substr(uri.rfind('/') + 1);
            auto label = "`" + std::string(name) + ":" + std::to_string(line) + "`";
            if (!uri.starts_with("file:///") || uri.find_first_of("<>\\`\r\n#?") != uri.npos) return label;
            return "[" + label + "](<" + std::string(uri) + "#L" + std::to_string(line) + ">)";
        }
    } // namespace

    std::string analysis::integer_member_signature(type_symbol type, std::string_view name) const {
        const auto value = integer_limit(type, name);
        if (!value) return {};
        const auto spelling = context.declarations.spelling(type);
        return "constexpr val " + spelling + "." + std::string(name) + ": " + spelling + " = " + number(*value);
    }

    std::string analysis::documentation(std::size_t index, source_span declaration) const {
        const auto& comments = context.files[index].syntax.lexical.comments;
        const auto next = std::ranges::lower_bound(comments, declaration.offset, {}, &comment_span::offset);
        if (next == comments.begin()) return {};

        const auto& previous = *std::prev(next);
        const std::string_view source = *files[index].text;
        const auto comment = source.substr(previous.offset, previous.length);
        if (comment.size() < 5 || !comment.starts_with("/**") || !comment.ends_with("*/")) return {};
        const auto end = previous.offset + previous.length;
        if (source.substr(end, declaration.offset - end).find_first_not_of(" \t\r\n") != source.npos) return {};
        return format_comment(comment.substr(3, comment.size() - 5));
    }

    json::value analysis::hover(std::size_t index, const occurrence& name) const {
        const auto& declarations = context.declarations;
        std::string code;
        std::string description;
        std::string origin;
        std::string message;
        auto add_detail = [&](std::string detail) {
            if (!description.empty()) description += "\n\n";
            description += detail;
        };
        auto append_signature = [&] {
            if (!message.empty()) message += "\n\n---\n\n";
            message += "```jvav\n" + code + "\n```";
            if (!description.empty()) message += "\n\n---\n\n" + description;
            if (!origin.empty()) message += "\n\n---\n\n" + origin;
            code.clear();
            description.clear();
            origin.clear();
        };
        auto describe = [&](std::size_t file, source_span declaration, source_span id, std::string_view owner = {}) {
            const auto& unit = context.files[file];
            description = documentation(file, declaration);
            if (owner.empty()) owner = unit.scope.name;
            if (!owner.empty()) origin = "`" + std::string(owner) + "` · ";
            const auto& starts = unit.syntax.lexical.line_starts;
            const auto line = std::ranges::upper_bound(starts, id.offset) - starts.begin();
            origin += source_label(files[file].uri, line);
        };

        if (!name.selections.empty()) {
            for (const auto& selection : name.selections) {
                auto entry = hover(index, { name.span, selection, false });
                if (entry.is_null()) continue;
                if (!message.empty()) message += "\n\n---\n\n";
                message += std::string_view(entry.at("contents").at("value").as_string());
            }
            return json::object{
                { "contents", json::object{ { "kind", "markdown" }, { "value", std::move(message) } } },
                { "range", range(index, name.span) }
            };
        }
        if (const auto* id = std::get_if<symbol_id>(&name.target)) {
            const auto selected = template_origin(name.target);
            const bool instantiated = selected && context.files[id->file_index].function_arguments.contains(id->index);
            if (selected) {
                const auto& defs = context.files[selected->file_index].template_definitions;
                if (const auto it = defs.find(selected->node_index); it != defs.end()) {
                    const auto primary = it->second.primary;
                    const bool specialized = primary != *selected;
                    if (specialized) {
                        code = template_header(primary);
                        describe(primary.file_index, definition(primary).span, definition(primary).span);
                        origin = "Primary template · " + origin;
                        append_signature();
                    }
                    if (instantiated) {
                        code = template_header(*selected);
                        describe(selected->file_index, definition(*selected).span, context[*id].name_span);
                        origin = (specialized ? "Selected specialization · " :
                            it->second.constrained ? "Selected constrained overload · " : "Primary template · ") + origin;
                        append_signature();
                    }
                }
            }
            code = signature(*id, signature_format::hover);
            const auto& item = context[*id];
            const auto& tree = context.files[id->file_index].syntax.tree;
            auto declaration = item.name_span;
            if (const auto* fun = std::get_if<function_symbol>(&item.value)) declaration = tree[fun->declaration].span;
            if (const auto* var = std::get_if<variable_symbol>(&item.value)) declaration = tree[var->declaration].span;
            if (instantiated) origin = "Instantiated signature";
            else describe(id->file_index, declaration, item.name_span);
            const auto& values = context.files[index].integer_values;
            if (const auto it = values.find(name.span.offset); it != values.end() && it->second.symbol == *id) {
                append_integer_flow(code, item, it->second);
                if (it->second.unreachable) add_detail(context.files[index].syntax.language(msg::unreachable_value));
            }
            // Keep advisory conditions out of callable signatures. At a use
            // of a parameter, show only the suggestion for that operation.
            auto suggest = [&](symbol_id owner, const comparison_contract& condition) {
                const auto contract = "`" + describe_contract(context, owner, condition) + "`";
                add_detail(context.files[index].syntax.language(msg::suggested_precondition, contract));
            };
            if (const auto* fn = std::get_if<function_symbol>(&item.value)) {
                for (const auto& condition : fn->inferred.missing) suggest(*id, condition);
            } else if (const auto* param = std::get_if<parameter_symbol>(&item.value); param && param->function.file_index == index) {
                const auto& owner = std::get<function_symbol>(context[param->function].value);
                for (const auto& condition : owner.inferred.missing) {
                    if (name.span.offset >= condition.span.offset && name.span.offset < condition.span.offset + condition.span.length)
                        suggest(param->function, condition);
                }
            }
            const auto type = binding_type(*id);
            if (is_function_pointer(type) && !code.contains("->")) add_detail("`" + declarations.spelling(type) + "`");
        } else if (const auto* closure = std::get_if<closure_site>(&name.target)) {
            code = closure_signature(index, closure->node);
            origin = "Jvav · Closure";
        } else if (const auto* query = std::get_if<layout_site>(&name.target)) {
            code = query->operation->signature;
            description = query->operation->description;
            origin = "Jvav · Native layout";
            if (query->node) {
                const auto& unit = context.files[index];
                const auto* value = unit.expression_for({ *query->node });
                if (value && value->type != type_symbol::error && !std::holds_alternative<std::monostate>(value->constant)) {
                    code = unit.syntax.tree.nodes[*query->node].span.text(*files[index].text);
                    code += "  // " + constant_text(value->type, value->constant);
                }
            }
        } else if (const auto* local = std::get_if<binding_name>(&name.target)) {
            const auto& binding = files[local->file_index].locals.at(local->offset);
            code = binding.detail;
            describe(local->file_index, binding.name, binding.name);
            switch (binding.kind) {
                case binding_kind::type: description = binding.pack ? "Template type parameter pack" : "Template type parameter"; break;
                case binding_kind::value: description = binding.pack ? "Compile-time value pack" : "Compile-time value parameter"; break;
                case binding_kind::pack_item: description = "Each iteration preserves the static type of the current pack element."; break;
                case binding_kind::concept_name: description = "Concept · compile-time constraint"; break;
                case binding_kind::closure_parameter: description = "Closure parameter"; break;
                case binding_kind::local: break;
            }
        } else if (const auto* source = std::get_if<template_source>(&name.target)) {
            const auto& node = definition(*source);
            code = template_header(*source);
            describe(source->file_index, node.span, std::get<native_type_declaration>(node.value).name);
        } else if (const auto* field = std::get_if<field_name>(&name.target)) {
            const auto& node = definition(field->owner);
            const auto& record = std::get<native_type_declaration>(node.value);
            const auto& decl = record.fields->at(field->ordinal);
            const auto owner = field->owner.file_index;
            const std::string_view text = *files[owner].text;
            code = field_specifier(decl.access);
            code += " ";
            code += std::string(decl.name.text(text)) + ": ";
            if (field->receiver == type_symbol::error) {
                code += decl.type.text(text);
                describe(owner, decl.name, decl.name, record.name.text(text));
            } else {
                const auto& entry = declarations.native_definition(field->receiver);
                const auto type = entry.fields.at(field->ordinal).second;
                const auto written = decl.type.text(text);
                if (type == type_symbol::error) code += written;
                else if (is_function_pointer(type)) {
                    code += written;
                    if (!written.contains("->")) code += "\n// " + declarations.spelling(type);
                } else code += declarations.spelling(type);
                describe(owner, decl.name, decl.name, entry.name);
                const auto layout = declarations.layout_of(field->receiver);
                if (field->ordinal < layout.offsets.size()) add_detail("Byte offset " + std::to_string(layout.offsets[field->ordinal]) + " in `" + entry.name + "`.");
            }
        } else if (const auto* access = std::get_if<member_access>(&name.target)) {
            const auto* member = access->member;
            if (!member) return nullptr;
            description = member->description;
            if (is_integer(access->receiver)) {
                code = integer_member_signature(access->receiver, member->name);
                origin = "Jvav · Built-in type";
            } else {
                code = (member->method() ? "fun " : "val ") + member->signature();
                if (access->receiver == type_symbol::error) origin = "Jvav · Parameter pack";
                else if (is_array_type(access->receiver)) origin = "Jvav · Array";
                else if (access->receiver == type_symbol::register_value) origin = "Jvav · Register";
                else origin = "Jvav · Operand";
            }
        } else if (const auto* part = std::get_if<target_access>(&name.target)) {
            if (*part == target_access::incomplete) return nullptr;
            if (*part == target_access::receiver) {
                code = "target";
                description = "The compilation target for this architecture member or instruction. Use `target.supports(feature)` to query its enabled CPU features.";
            } else {
                code = "consteval fun " + std::string(supports_signature);
                description = supports_description;
            }
            origin = "Jvav · Compilation target";
        } else if (const auto* parameter = std::get_if<contract_parameter>(&name.target)) {
            code = std::string(name.span.text(*files[index].text)) + ": " + parameter->type;
            origin = parameter->callback_type_offset ? "Jvav · Function type" : "Jvav · Architecture contract";
        } else if (const auto* command = std::get_if<const instruction_command*>(&name.target)) {
            code = std::string((*command)->name) + std::string((*command)->parameters);
            description = (*command)->description;
            origin = "Jvav · Instruction";
        } else if (const auto* site = std::get_if<instruction_site>(&name.target)) {
            const auto& call = context.files[index].instruction_calls.at(site->node);
            const auto& ins = context.instruction_syntax(call.form);
            code = instruction_call_signature(index, site->node);
            describe(call.form.function.file_index, ins.span, ins.id.span);
        } else if (const auto candidates = name.machine_targets(); !candidates.empty()) {
            for (const auto& candidate : candidates) {
                const auto definition = resolve(candidate);
                if (!definition) continue;
                code = definition->signature;
                describe(definition->file_index, definition->declaration, definition->id);
                if (candidate.kind == machine_kind::address_space) {
                    code.insert(0, "address_space ");
                    description = address_space_description(candidate.signature);
                }
                append_signature();
            }
        } else if (const auto* scalar = std::get_if<scalar_name>(&name.target)) {
            const auto& entry = declarations.scalars.at(scalar->index);
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            describe(entry.file_index, node.span, std::get<scalar_declaration>(node.value).name);
            code = node.span.text(*files[entry.file_index].text);
        } else if (const auto* type = std::get_if<type_symbol>(&name.target)) {
            if (*type == type_symbol::error) return nullptr;
            if (is_machine_record(*type)) {
                const auto& record = context.record(*type);
                code = machine_signature(record.syntax.span.text(*files[record.file_index].text));
                describe(record.file_index, record.syntax.span, record.syntax.id.span, record.target);
            } else if (is_native_type(*type)) {
                const auto& entry = declarations.native_definition(*type);
                const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                const auto& record = std::get<native_type_declaration>(node.value);
                const std::string_view text = *files[entry.file_index].text;
                describe(entry.file_index, node.span, record.name);
                const auto& instances = context.files[entry.file_index].record_arguments;
                if (const auto it = instances.find(*type); it != instances.end()) {
                    code = record.is_class ? "class " : record.is_union ? "union " : "struct ";
                    code += instance_name(record.name.text(text), it->second);
                } else code = machine_signature(node.span.text(text));
                const auto layout = declarations.layout_of(*type);
                if (layout.size) add_detail("Size " + std::to_string(layout.size) + " bytes · Alignment " + std::to_string(layout.alignment) + " bytes");
            } else if (is_enum_type(*type)) {
                const auto& entry = declarations.definition(*type);
                const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                describe(entry.file_index, node.span, std::get<enum_declaration>(node.value).name);
                code = "enum " + std::string(short_name(entry.name));
                const auto summary_end = description.find("\n\n");
                if (summary_end != description.npos) description.resize(summary_end);
            } else {
                code = declarations.spelling(*type);
                if (name.span.text(*files[index].text) == "int32") code = "int32";
                description = builtin_description(*type);
                origin = "Jvav · Built-in type";
            }
        } else if (const auto* member = std::get_if<record_member>(&name.target)) {
            if (!member->index) return nullptr;
            const auto& record = context.record(member->type);
            const auto& field = record.syntax.fields.at(*member->index);
            code = field.span.text(*files[record.file_index].text);
            describe(record.file_index, field.span, field.id.span, record.syntax.id.text);
        } else if (const auto* member = std::get_if<enum_member>(&name.target)) {
            const auto& entry = declarations.definition(member->type);
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            const auto id = std::get<enum_declaration>(node.value).members.at(member->ordinal);
            code = std::string(short_name(entry.name)) + "." + entry.members.at(member->ordinal);
            code += "\n// Enum constant ordinal: " + std::to_string(member->ordinal);
            describe(entry.file_index, id, id, entry.name);
        } else if (const auto* opcode = std::get_if<const assembly_opcode*>(&name.target)) {
            code = assembly_signature(**opcode);
            description = assembly_documentation(**opcode);
            if (const auto reason = (*opcode)->restriction) {
                description += "\n\n" + std::string(context.files[index].syntax.language(*reason));
            }
        } else if (const auto* reg = std::get_if<const assembly_register*>(&name.target)) {
            code = "register " + std::string((*reg)->name);
            description = (*reg)->role;
        } else {
            const auto& use = std::get<instruction_use>(name.target);
            const auto& entry = *use.entry;
            if (entry.callable) {
                code = entry.name;
                if (entry.label == "__fence" && is_enum_type(use.operand)) {
                    code = "__fence(order: " + declarations.spelling(use.operand) + "): void";
                } else if (entry.label == "__assume_bounds" && is_pointer(use.operand)) {
                    const auto ptr = declarations.spelling(use.operand);
                    code = "fun __assume_bounds(ptr: " + ptr + ", count: usize): " + ptr;
                }
                description = entry.documentation;
            } else {
                code = entry.label;
                description = std::string(entry.name) + " (reference only)\n\n```text\n" + std::string(entry.documentation) + "\n```";
            }
        }

        std::optional<std::size_t> parameter;
        if (const auto* local = std::get_if<binding_name>(&name.target)) parameter = local->offset;
        if (const auto* id = std::get_if<symbol_id>(&name.target); id && id->file_index == index &&
            std::holds_alternative<parameter_symbol>(context[*id].value)) parameter = context[*id].name_span.offset;
        if (parameter && files[index].parameter_types.contains(*parameter)) {
            const auto& types = files[index].parameter_types.at(*parameter);
            const auto* local = std::get_if<binding_name>(&name.target);
            if (local && local->file_index == index && files[index].locals.at(*parameter).kind == binding_kind::closure_parameter && types.size() == 1 && !code.contains(':')) {
                code += ": " + declarations.spelling(*types.begin());
            } else {
                if (!description.empty()) description += "\n\n";
                description += "Types in current instances";
                for (const auto type : types) description += " `" + declarations.spelling(type) + "`";
            }
        }
        if (!code.empty()) append_signature();
        if (message.empty()) return nullptr;
        return json::object{
            { "contents", json::object{ { "kind", "markdown" }, { "value", std::move(message) } } },
            { "range", range(index, name.span) }
        };
    }
} // namespace jvav
